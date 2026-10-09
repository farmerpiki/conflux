// CSRF protection via the double-submit cookie pattern.
// On the first request (or when the token cookie is absent), generate a token,
// set it as a cookie, and also expose it in X-CSRF-Token response header for
// JavaScript to read.
// On mutating requests (POST/PUT/PATCH/DELETE), compare the cookie value with
// the token submitted in the request header or form field.
export module conflux.net.csrf;
import std;
import conflux.types;
import conflux.crypto;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;
export namespace conflux::http {

namespace csrf_detail {

std::string generate_token() {
	std::array<unsigned char, 24> bytes{};
	conflux::utils::crypto_random_bytes(bytes);
	return conflux::crypto::base64url_encode(bytes);
}

} // namespace csrf_detail
struct CsrfOptions {
	// Name of the cookie that stores the CSRF token.
	std::string cookie_name{"__Host-csrf_token"};
	// conflux::http::OwnedRequest header the client must echo the token in.
	std::string header_name{"X-CSRF-Token"};
	// Form field the client may echo the token in (checked if header absent).
	std::string form_field{"csrf_token"};
	std::string cookie_attrs{"Path=/; Secure; SameSite=Strict"};
	// HTTP methods that require a valid CSRF token.
	std::vector<std::string> protected_methods{"POST", "PUT", "PATCH", "DELETE"};
};
// Middleware factory implementing the double-submit cookie pattern.
// Safe methods (GET, HEAD, OPTIONS) are passed through; the CSRF cookie is
// set/refreshed on every response.  Protected methods are rejected with 403
// when the submitted token does not match the cookie.
Router::Middleware csrf_middleware(
	CsrfOptions opts = {}) {
	std::string lower_header = ascii_lower(opts.header_name);

	return [opts = std::move(opts), lower_header = std::move(lower_header)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		auto is_protected =
			std::ranges::any_of(opts.protected_methods, [&](std::string const &m) { return m == req.method; });
		auto const cookie_token = req.cookies[opts.cookie_name];
		bool const cookie_token_valid = !cookie_token.empty() && is_valid_cookie_value(cookie_token);

		if (is_protected) {
			if (cookie_token.empty() || req.cookies.count(opts.cookie_name) != 1) {
				return conflux::http::Response::text("CSRF token missing", kHttpForbidden);
			}
			if (!cookie_token_valid) {
				return conflux::http::Response::text("CSRF token invalid", kHttpForbidden);
			}
			// Read submitted token (header takes precedence over form field).
			if (req.headers.header_count(lower_header) > 1) {
				return conflux::http::Response::text("CSRF token ambiguous", kHttpForbidden);
			}
			std::string submitted{req.headers.header_value(lower_header)};
			if (submitted.empty()) {
				if (req.form.count(opts.form_field) > 1) {
					return conflux::http::Response::text("CSRF token ambiguous", kHttpForbidden);
				}
				submitted = std::string{req.form[opts.form_field]};
			}
			if (!conflux::crypto::constant_time_eq(cookie_token, submitted)) {
				return conflux::http::Response::text("CSRF token invalid", kHttpForbidden);
			}
		}

		auto resp = next(req);

		// Refresh/set the CSRF cookie on every response.
		std::string token = cookie_token_valid ? std::string{cookie_token} : csrf_detail::generate_token();
		resp.set_cookie(opts.cookie_name, token, opts.cookie_attrs);
		// Expose the token in a response header for SPA JavaScript.
		resp.headers[opts.header_name] = token;
		return resp;
	};
}

} // namespace conflux::http
