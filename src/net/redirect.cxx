export module conflux.net.redirect;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
export namespace conflux::http {

[[nodiscard]] constexpr bool is_safe_redirect_suffix(
	std::string_view s) noexcept {
	if (s.starts_with("//") || s.starts_with("/\\")) {
		return false;
	}
	for (char const c: s) {
		if (c == '@' || c == '\\' || c == '\r' || c == '\n') {
			return false;
		}
	}
	return true;
}
struct RedirectRule {
	// Path to match. When prefix_match is false, exact match only.
	std::string from;
	// Target URL or path. For prefix matches the unmatched suffix is appended.
	std::string to;
	// HTTP redirect status code (301, 302, 307, 308).
	int status{302};
	// When true, match any request path starting with `from`.
	bool prefix_match{false};
};
struct RedirectOptions {
	std::vector<RedirectRule> rules;
};
// Middleware factory: redirect requests matching configured rules.
// Rules are evaluated in order; first match wins.
Router::Middleware redirect_middleware(
	RedirectOptions opts = {}) {
	return [opts = std::move(opts)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		for (auto const &rule: opts.rules) {
			bool matched = false;
			std::string target = rule.to;
			if (rule.prefix_match) {
				if (req.path.starts_with(rule.from)) {
					auto suffix = req.path.substr(rule.from.size());
					if (!is_safe_redirect_suffix(suffix)) {
						return conflux::http::Response::not_found(req.path);
					}
					auto const scheme_marker = target.find("://");
					auto const scheme_end = scheme_marker < target.find('/') ? scheme_marker : std::string::npos;
					auto const authority_start = scheme_end != std::string::npos ? scheme_end + 3 :
												 target.starts_with("//")        ? std::size_t{2} :
																				   std::string::npos;
					if (authority_start != std::string::npos) {
						auto const authority_end = target.find_first_of("/?#", authority_start);
						if (authority_end == std::string::npos) {
							target += '/';
						} else if (target[authority_end] != '/') {
							target.insert(authority_end, 1, '/');
						}
					}
					if (target.empty()) {
						target = "/";
					}
					auto const tail = target.find_first_of("?#");
					auto const path_end = tail == std::string::npos ? target.size() : tail;
					if (path_end > 0 && target[path_end - 1] == '/' && suffix.starts_with('/')) {
						suffix.remove_prefix(1);
					}
					target.insert(path_end, suffix);
					auto const completed_colon = target.find(':');
					auto const configured_colon = rule.to.find(':');
					bool const introduced_scheme = completed_colon < target.find_first_of("/?#")
												&& !(configured_colon < rule.to.find_first_of("/?#"));
					if ((target.starts_with("//") && !rule.to.starts_with("//")) || introduced_scheme) {
						return conflux::http::Response::not_found(req.path);
					}
					matched = true;
				}
			} else {
				matched = (req.path == rule.from);
			}
			if (matched) {
				return conflux::http::Response::redirect(std::move(target), rule.status);
			}
		}
		return next(req);
	};
}

} // namespace conflux::http
