export module conflux.net.forwarded;
import std;
import conflux.types;
import conflux.utils;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
export namespace conflux::http {

struct ForwardedOptions {
	// CIDRs trusted to set forwarding headers.
	// If empty, trust nobody. Forwarding headers are stripped for every request.
	std::vector<std::string> trusted_proxies;

	// Header to read the real client IP from (checked in order).
	bool use_x_forwarded_for{true};
	bool use_x_real_ip{true};
};
namespace forwarded_detail {

[[nodiscard]] std::optional<std::string> xff_nearest_untrusted(
	std::string_view value,
	std::span<conflux::utils::IpCidr const> trusted_proxies) {
	while (!value.empty()) {
		auto const comma = value.rfind(',');
		auto const token = conflux::utils::trim(comma == std::string_view::npos ? value : value.substr(comma + 1));
		auto parsed = conflux::utils::parse_ip(token);
		if (!parsed) {
			return std::nullopt;
		}
		bool const trusted = std::ranges::any_of(trusted_proxies, [&](conflux::utils::IpCidr const &cidr) {
			return conflux::utils::cidr_match(cidr, *parsed);
		});
		if (!trusted) {
			return conflux::utils::ip_to_string(*parsed);
		}
		if (comma == std::string_view::npos) {
			break;
		}
		value = value.substr(0, comma);
	}
	return std::nullopt;
}

} // namespace forwarded_detail
// Middleware factory: rewrite req.remote_addr from trusted proxy headers.
// Headers from untrusted peers are stripped before passing downstream.
Router::Middleware forwarded_middleware(
	ForwardedOptions opts = {}) {
	auto cidrs = conflux::utils::parse_cidr_list(opts.trusted_proxies);

	return [opts = std::move(opts), cidrs = std::move(cidrs)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		if (req.headers.header_count("x-forwarded-for") == 0 && req.headers.header_count("x-real-ip") == 0) {
			return next(req);
		}
		bool const trusted = [&] {
			auto const peer_ip = conflux::utils::parse_ip(req.remote_addr).value_or(conflux::utils::IpAddr{});
			return std::ranges::any_of(cidrs, [&](conflux::utils::IpCidr const &c) {
				return conflux::utils::cidr_match(c, peer_ip);
			});
		}();

		if (!trusted) {
			auto fields = std::make_shared<HttpFields>(req.headers.to_owned());
			for (;;) {
				auto const it = std::ranges::find_if(*fields, [](auto const &field) {
					return ascii_iequals(field.first, "x-forwarded-for") || ascii_iequals(field.first, "x-real-ip");
				});
				if (it == fields->end()) {
					break;
				}
				auto const key = it->first;
				fields->erase(key);
			}
			auto sanitized = req;
			sanitized.headers = HttpFieldsView{*fields};
			auto response = next(sanitized);
			if (auto const &deferred = response.deferred_response_ptr()) {
				deferred->keep_alive(fields);
			}
			return response;
		}

		std::string real_ip;
		bool xff_present = false;
		if (opts.use_x_forwarded_for) {
			std::string combined;
			std::string_view xff;
			for (auto const &[name, value]: req.headers) {
				if (!ascii_iequals(name, "x-forwarded-for")) {
					continue;
				}
				if (!xff_present) {
					xff = value;
					xff_present = true;
				} else {
					if (combined.empty()) {
						combined.assign(xff);
					}
					combined.append(",").append(value);
					xff = combined;
				}
			}
			if (xff_present) {
				if (auto selected = forwarded_detail::xff_nearest_untrusted(xff, cidrs)) {
					real_ip = std::move(*selected);
				}
			}
		}
		if (real_ip.empty() && !xff_present && opts.use_x_real_ip) {
			auto xri =
				req.headers.header_count("x-real-ip") == 1 ? req.headers.header_value("x-real-ip") : std::string_view{};
			if (!xri.empty()) {
				real_ip = std::string{conflux::utils::trim(xri)};
			}
		}

		if (real_ip.empty()) {
			return next(req);
		}

		// Normalize to canonical form so downstream modules (rate limiter,
		// ip_filter) key on the same std::string regardless of proxy notation.
		auto parsed = conflux::utils::parse_ip(real_ip);
		if (!parsed) {
			return next(req);
		}
		real_ip = conflux::utils::ip_to_string(*parsed);

		auto address = std::make_shared<std::string>(std::move(real_ip));
		auto enriched = req;
		enriched.remote_addr = *address;
		auto response = next(enriched);
		if (auto const &deferred = response.deferred_response_ptr()) {
			deferred->keep_alive(address);
		}
		return response;
	};
}

} // namespace conflux::http
