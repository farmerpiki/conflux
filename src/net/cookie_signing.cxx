// Cookie signing: HMAC-SHA256 in pure C++ (no OpenSSL dep).
module;
#include <cstdint>

export module conflux.net.cookie_signing;
import std;
import conflux.types;
import conflux.crypto;
import conflux.net.config;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;
export namespace conflux::http {

namespace cookie_signing_detail {

std::string mac_b64(
	std::string_view name,
	std::string_view value,
	std::string_view secret) {
	auto key = conflux::crypto::to_unsigned_span(secret);
	auto authenticated = std::format("conflux-cookie-v1:{}:{}", name.size(), name);
	authenticated += value;
	auto msg = conflux::crypto::to_unsigned_span(authenticated);
	return conflux::crypto::base64url_encode(conflux::crypto::hmac_sha256(key, msg));
}

[[nodiscard]] bool signed_value_matches(
	std::string_view name,
	std::string_view value,
	std::string_view sig,
	std::string_view secret) {
	return conflux::crypto::constant_time_eq(sig, mac_b64(name, value, secret));
}

std::optional<std::string> verify_cookie_with_validated_secrets(
	std::string_view name,
	std::string_view signed_value,
	conflux::http::ResolvedSecretRotation const &secrets) {
	auto dot = signed_value.rfind('.');
	if (dot == std::string_view::npos) {
		return std::nullopt;
	}
	auto value = signed_value.substr(0, dot);
	auto sig = signed_value.substr(dot + 1);
	if (signed_value_matches(name, value, sig, secrets.active)) {
		return std::string{value};
	}
	for (auto const &previous: secrets.previous) {
		if (signed_value_matches(name, value, sig, previous)) {
			return std::string{value};
		}
	}
	return std::nullopt;
}

} // namespace cookie_signing_detail
std::string sign_cookie_unchecked(
	std::string_view name,
	std::string_view value,
	std::string_view secret) {
	auto mac = cookie_signing_detail::mac_b64(name, value, secret);
	std::string out;
	out.reserve(value.size() + 1 + mac.size());
	out.append(value.data(), value.size());
	out.push_back('.');
	out += mac;
	return out;
}
std::expected<std::string, std::string> sign_cookie(
	std::string_view name,
	std::string_view value,
	conflux::http::ResolvedSecretRotation const &secrets) {
	if (auto valid = conflux::http::validate_secret_rotation(secrets, "cookie"); !valid) {
		return std::unexpected{valid.error()};
	}
	return sign_cookie_unchecked(name, value, secrets.active);
}
// Verify a signed cookie. Returns the original value on success, std::nullopt on failure.
std::optional<std::string> verify_cookie_unchecked(
	std::string_view name,
	std::string_view signed_value,
	std::string_view secret) {
	auto dot = signed_value.rfind('.');
	if (dot == std::string_view::npos) {
		return std::nullopt;
	}
	auto value = signed_value.substr(0, dot);
	auto sig = signed_value.substr(dot + 1);
	if (!cookie_signing_detail::signed_value_matches(name, value, sig, secret)) {
		return std::nullopt;
	}
	return std::string{value};
}
std::optional<std::string> verify_cookie(
	std::string_view name,
	std::string_view signed_value,
	conflux::http::ResolvedSecretRotation const &secrets) {
	if (auto valid = conflux::http::validate_secret_rotation(secrets, "cookie"); !valid) {
		return std::nullopt;
	}
	return cookie_signing_detail::verify_cookie_with_validated_secrets(name, signed_value, secrets);
}
struct CookieSigningOptions {
	conflux::http::ResolvedSecretRotation secrets{};
	// When true, cookies arriving with invalid signatures are stripped (set to empty).
	bool strip_invalid{true};
	// These cookies must carry a valid signature; unsigned values are stripped too.
	std::vector<std::string> required_signed_cookies{};
};

[[nodiscard]] std::expected<CookieSigningOptions, std::string> cookie_signing_options_from_config(
	conflux::http::AuthSecretsConfig const &cfg,
	CookieSigningOptions base = {},
	bool required = true) {
	auto secrets = conflux::http::resolve_secret_rotation(cfg.cookie, "cookie", required);
	if (!secrets) {
		return std::unexpected{secrets.error()};
	}
	base.secrets = std::move(*secrets);
	return base;
}

[[nodiscard]] std::expected<CookieSigningOptions, std::string> cookie_signing_options_from_config(
	conflux::http::Config const &cfg,
	CookieSigningOptions base = {},
	bool required = true) {
	return cookie_signing_options_from_config(cfg.auth_secrets, std::move(base), required);
}

// Middleware: for every incoming cookie, attempt to verify its signature.
// Cookies in "value.SIG" std::format are verified; on success the plain value is injected back.
// Cookies without a "." are passed through unchanged unless their name is required.
// On failure, required cookies are always cleared; other cookies follow strip_invalid.
Router::Middleware cookie_signing_middleware(
	CookieSigningOptions opts) {
	if (auto valid = conflux::http::validate_secret_rotation(opts.secrets, "cookie"); !valid) {
		throw std::invalid_argument{valid.error()};
	}
	std::ranges::sort(opts.required_signed_cookies);
	opts.required_signed_cookies.erase(
		std::ranges::unique(opts.required_signed_cookies).begin(),
		opts.required_signed_cookies.end());
	return [opts = std::move(opts)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		std::shared_ptr<HttpFields> cookies;
		std::size_t index{};
		for (auto const &[name, value]: req.cookies) {
			std::optional<std::string> replacement;
			bool const signature_required =
				std::ranges::binary_search(opts.required_signed_cookies, std::string_view{name});
			if (value.find('.') == std::string::npos) {
				if (signature_required && !value.empty()) {
					replacement.emplace();
				}
			} else {
				replacement = cookie_signing_detail::verify_cookie_with_validated_secrets(name, value, opts.secrets);
				if (!replacement && (opts.strip_invalid || signature_required)) {
					replacement.emplace();
				}
			}
			if (replacement && *replacement != value) {
				if (!cookies) {
					cookies = std::make_shared<HttpFields>(req.cookies.to_owned());
				}
				std::next(cookies->begin(), static_cast<std::ptrdiff_t>(index))->second = std::move(*replacement);
			}
			++index;
		}
		if (!cookies) {
			return next(req);
		}
		auto modified = req;
		modified.cookies = HttpFieldsView{*cookies};
		auto response = next(modified);
		if (auto const &deferred = response.deferred_response_ptr()) {
			deferred->keep_alive(cookies);
		}
		return response;
	};
}

} // namespace conflux::http
