export module conflux.net.cors;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;

export namespace conflux::http {

constexpr unsigned kCorsDefaultMaxAge = 86400U; // 24 hours
struct CorsOptions {
	std::vector<std::string> allowed_origins{"*"};
	std::vector<std::string> allowed_methods{"GET", "POST", "PUT", "DELETE", "PATCH", "OPTIONS"};
	std::vector<std::string> allowed_headers{"Content-Type", "Authorization", "Accept"};
	std::vector<std::string> expose_headers{};
	unsigned max_age{kCorsDefaultMaxAge};
	bool allow_credentials{false};
};
namespace cors_detail {

[[nodiscard]] std::string decimal_string(
	unsigned value) {
	std::array<char, 16> buf{};
	auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
	if (ec != std::errc{}) {
		return {};
	}
	return std::string{buf.data(), static_cast<std::size_t>(ptr - buf.data())};
}
struct PreparedCorsOptions {
	CorsOptions opts;
	std::string allowed_methods;
	std::string allowed_headers;
	std::string expose_headers;
	std::string max_age;
	bool wildcard_origin{false};

	explicit PreparedCorsOptions(
		CorsOptions options)
		: opts(std::move(options))
		, allowed_methods(join_header_tokens(opts.allowed_methods))
		, allowed_headers(join_header_tokens(opts.allowed_headers))
		, expose_headers(join_header_tokens(opts.expose_headers))
		, max_age(decimal_string(opts.max_age))
		, wildcard_origin(opts.allowed_origins.size() == 1 && opts.allowed_origins[0] == "*") {
		if (wildcard_origin && opts.allow_credentials) {
			throw std::invalid_argument{"cors: credentialed requests require an explicit origin allowlist"};
		}
	}
};
// Resolve the Access-Control-Allow-Origin value for this request.
// Returns the matching origin, or empty if the request origin is not allowed.
std::string_view resolve_origin(
	PreparedCorsOptions const &policy,
	std::string_view request_origin) {
	if (policy.wildcard_origin) {
		return "*";
	}
	return std::ranges::contains(policy.opts.allowed_origins, request_origin) ? request_origin : std::string_view{};
}
void inject_cors_headers(
	PreparedCorsOptions const &policy,
	std::string_view request_origin,
	conflux::http::Response &resp) {
	resp.append_vary("Origin");
	if (request_origin.empty()) {
		return;
	}
	for (auto const name: std::array<std::string_view, 6>{
			 "Access-Control-Allow-Origin",
			 "Access-Control-Allow-Credentials",
			 "Access-Control-Expose-Headers",
			 "Access-Control-Allow-Methods",
			 "Access-Control-Allow-Headers",
			 "Access-Control-Max-Age"}) {
		auto const _ = resp.headers.erase_header(name);
	}
	auto const origin = resolve_origin(policy, request_origin);
	if (origin.empty()) {
		return;
	}
	resp.headers.append("Access-Control-Allow-Origin", std::string{origin});
	if (policy.opts.allow_credentials) {
		resp.headers.append("Access-Control-Allow-Credentials", "true");
	}
	if (!policy.expose_headers.empty()) {
		resp.headers.append("Access-Control-Expose-Headers", policy.expose_headers);
	}
}

} // namespace cors_detail
// Middleware factory: handle CORS preflight and inject CORS headers.
// Register this before other middleware so OPTIONS preflights short-circuit
// before route matching attempts (first-registered = outermost wrapper).
Router::Middleware cors_middleware(
	CorsOptions opts = {}) {
	auto policy = std::make_shared<cors_detail::PreparedCorsOptions const>(std::move(opts));
	return [policy = std::move(policy)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		auto const request_origin = req.headers.header_value("origin");

		// Preflight: OPTIONS + Origin + Access-Control-Request-Method
		if (req.method == "OPTIONS"
			&& !request_origin.empty()
			&& !req.headers.header_value("access-control-request-method").empty()) {
			auto preflight = conflux::http::Response::no_content();
			preflight.content_type = "text/plain";
			preflight.append_vary("Origin");
			auto origin = cors_detail::resolve_origin(*policy, request_origin);
			if (!origin.empty()) {
				preflight.headers["Access-Control-Allow-Origin"] = origin;
				preflight.headers["Access-Control-Allow-Methods"] = policy->allowed_methods;
				preflight.headers["Access-Control-Allow-Headers"] = policy->allowed_headers;
				preflight.headers["Access-Control-Max-Age"] = policy->max_age;
				if (policy->opts.allow_credentials) {
					preflight.headers["Access-Control-Allow-Credentials"] = "true";
				}
			}
			return preflight;
		}

		auto resp = next(req);
		if (!resp.is_deferred() || request_origin.empty()) {
			cors_detail::inject_cors_headers(*policy, request_origin, resp);
			return resp;
		}
		return DeferredResponse::transform(
			std::move(resp),
			[policy, request_origin = std::string{request_origin}](Response ready) {
				cors_detail::inject_cors_headers(*policy, request_origin, ready);
				return ready;
			});
	};
}

} // namespace conflux::http
