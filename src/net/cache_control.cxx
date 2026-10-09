export module conflux.net.cache_control;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.parse_helpers;
import conflux.net.router;
import conflux.net.http.response;
export namespace conflux::http {

struct CacheRule {
	// MIME prefix to match (e.g. "image/", "text/css", "application/json").
	// Empty std::string matches everything — useful as a fallback rule.
	std::string mime_prefix;

	// Value for the Cache-Control header (e.g. "max-age=3600, public").
	// Set to "no-store" to explicitly disable caching.
	std::string directive;
};
struct CacheControlOptions {
	// Rules are evaluated in order; first match wins.
	std::vector<CacheRule> rules;

	// Default directive when no rule matches.
	// Empty std::string → no Cache-Control header added.
	std::string default_directive;
};

namespace cache_control_detail {

[[nodiscard]] Response apply_policy(
	Response resp,
	CacheControlOptions const &opts) {
	if (!resp.headers.header_value("Cache-Control").empty()) {
		return resp;
	}

	auto const explicit_type = resp.headers.header_value("Content-Type");
	auto const mime = conflux::http::content_type_media_type(
		explicit_type.empty() ? std::string_view{resp.content_type} : explicit_type);

	for (auto const &rule: opts.rules) {
		if (mime.size() >= rule.mime_prefix.size()
			&& ascii_iequals(mime.substr(0, rule.mime_prefix.size()), rule.mime_prefix)) {
			if (!rule.directive.empty()) {
				resp.headers["Cache-Control"] = rule.directive;
			}
			return resp;
		}
	}

	if (!opts.default_directive.empty()) {
		resp.headers["Cache-Control"] = opts.default_directive;
	}
	return resp;
}

}
// Middleware factory: set Cache-Control header on responses.
// Rules are matched against the response Content-Type (MIME prefix).
// First matching rule wins; falls back to default_directive if set.
Router::Middleware cache_control_middleware(
	CacheControlOptions opts = {}) {
	return [opts = std::move(opts)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		auto response = next(req);
		if (!response.is_deferred()) {
			return cache_control_detail::apply_policy(std::move(response), opts);
		}
		return DeferredResponse::transform(std::move(response), [opts](Response ready) {
			return cache_control_detail::apply_policy(std::move(ready), opts);
		});
	};
}

} // namespace conflux::http
