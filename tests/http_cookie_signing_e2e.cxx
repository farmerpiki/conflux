#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.cookie_signing;
import conflux.net.router;
import conflux.tests.support;

using namespace conflux::tests;
using conflux::http::single_secret_rotation;

namespace {

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

constexpr std::string_view kCookieMiddlewareSecret = "srv-secret-16-bytes";
constexpr std::string_view kOtherCookieSecret = "other-secret-16-bytes";

} // namespace

TEST_CASE(
	"cookie_signing: sign then verify returns original value") {
	auto signed_val = conflux::http::sign_cookie_unchecked("session", "hello", "my-secret");
	REQUIRE(signed_val.starts_with("hello."));
	auto result = conflux::http::verify_cookie_unchecked("session", signed_val, "my-secret");
	REQUIRE(result.has_value());
	REQUIRE(*result == "hello");
}

TEST_CASE(
	"cookie_signing: verify with wrong secret returns std::nullopt") {
	auto signed_val = conflux::http::sign_cookie_unchecked("session", "hello", "my-secret");
	auto result = conflux::http::verify_cookie_unchecked("session", signed_val, "wrong-secret");
	REQUIRE(!result.has_value());
}

TEST_CASE(
	"cookie_signing: tampered signature returns std::nullopt") {
	auto signed_val = conflux::http::sign_cookie_unchecked("session", "hello", "my-secret");
	signed_val.back() = (signed_val.back() == 'A') ? 'B' : 'A';
	auto result = conflux::http::verify_cookie_unchecked("session", signed_val, "my-secret");
	REQUIRE(!result.has_value());
}

TEST_CASE(
	"cookie_signing: value without dot returns std::nullopt") {
	auto result = conflux::http::verify_cookie_unchecked("session", "nodot", "any-secret");
	REQUIRE(!result.has_value());
}

TEST_CASE(
	"cookie_signing: value with dots round-trips correctly") {
	auto signed_val = conflux::http::sign_cookie_unchecked("session", "user.name@host.example", "my-secret");
	auto result = conflux::http::verify_cookie_unchecked("session", signed_val, "my-secret");
	REQUIRE(result.has_value());
	REQUIRE(*result == "user.name@host.example");
}

TEST_CASE(
	"cookie_signing_middleware: short secret throws std::invalid_argument") {
	REQUIRE_THROWS_AS(
		conflux::http::cookie_signing_middleware({.secrets = single_secret_rotation("tooshort")}),
		std::invalid_argument);
}

TEST_CASE(
	"cookie_signing: weak previous rotation secret fails closed") {
	auto secrets = conflux::http::ResolvedSecretRotation{
		.active = std::string{kCookieMiddlewareSecret},
		.previous = {std::string{}},
		.min_secret_bytes = 16};
	auto forged_with_empty_previous = conflux::http::sign_cookie_unchecked("session", "role=admin", "");

	CHECK_FALSE(conflux::http::verify_cookie("session", forged_with_empty_previous, secrets).has_value());

	auto signed_result = conflux::http::sign_cookie("session", "user42", secrets);
	REQUIRE_FALSE(signed_result.has_value());
	CHECK(signed_result.error() == "auth secret 'cookie.previous[0]': resolved secret is empty");

	REQUIRE_THROWS_AS(conflux::http::cookie_signing_middleware({.secrets = std::move(secrets)}), std::invalid_argument);
}

TEST_CASE(
	"cookie_signing_middleware: valid signed cookie is unwrapped") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::cookie_signing_middleware(
				{.secrets = single_secret_rotation(std::string{kCookieMiddlewareSecret})}));
		router.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.cookies["session"]});
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto signed_val = conflux::http::sign_cookie_unchecked("session", "user42", kCookieMiddlewareSecret);
	auto resp = http_get_on(port, "/echo", std::format("Cookie: session={}\r\n", signed_val));
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "user42");
}

TEST_CASE(
	"cookie_signing_middleware: invalid signature strips cookie value") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::cookie_signing_middleware(
				{.secrets = single_secret_rotation(std::string{kCookieMiddlewareSecret}), .strip_invalid = true}));
		router.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.cookies["session"]});
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto bad_val = conflux::http::sign_cookie_unchecked("session", "attacker", kOtherCookieSecret);
	auto resp = http_get_on(port, "/echo", std::format("Cookie: session={}\r\n", bad_val));
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp).empty());
}

TEST_CASE(
	"cookie_signing_middleware: required cookie rejects unsigned downgrade without affecting ordinary cookies") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::cookie_signing_middleware({
				.secrets = single_secret_rotation(std::string{kCookieMiddlewareSecret}),
				.required_signed_cookies = {"session"},
			}));
		router.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::format("{}|{}", req.cookies["session"], req.cookies["plain"]));
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/echo", "Cookie: session=attacker; plain=nodot\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "|nodot");
}

TEST_CASE(
	"cookie_signing_middleware: strip_invalid=false keeps invalid cookie as-is") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::cookie_signing_middleware(
				{.secrets = single_secret_rotation("srv-secret-key-1234"), .strip_invalid = false}));
		router.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.cookies["session"]});
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto bad_val = conflux::http::sign_cookie_unchecked("session", "user", "wrong-secret-key-1234");
	auto resp = http_get_on(port, "/echo", std::format("Cookie: session={}\r\n", bad_val));
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == bad_val);
}

TEST_CASE(
	"cookie_signing_middleware: cookie names remain bound across secret rotation and required-cookie policies") {
	for (bool const strip_invalid: {true, false}) {
		DYNAMIC_SECTION("strip_invalid=" << strip_invalid) {
			auto const secrets = conflux::http::ResolvedSecretRotation{
				.active = std::string{kCookieMiddlewareSecret},
				.previous = {std::string{kOtherCookieSecret}},
				.min_secret_bytes = 16};
			conflux::http::Router router;
			router.use(
				conflux::http::cookie_signing_middleware({
					.secrets = secrets,
					.strip_invalid = strip_invalid,
					.required_signed_cookies = {"session"},
				}));
			router.get("/echo", [](conflux::http::OwnedRequest const &req) {
				return conflux::http::Response::text(
					std::format("{}|{}|{}", req.cookies["session"], req.cookies["preference"], req.cookies["plain"]));
			});
			ScopedTestServer server{mw_config(), std::move(router)};
			for (auto const secret: {kCookieMiddlewareSecret, kOtherCookieSecret}) {
				DYNAMIC_SECTION("secret=" << secret) {
					auto const signing_secrets = single_secret_rotation(std::string{secret});
					auto const preference = conflux::http::sign_cookie("preference", "user42", signing_secrets);
					auto const session = conflux::http::sign_cookie("session", "user42", signing_secrets);
					REQUIRE(preference.has_value());
					REQUIRE(session.has_value());

					auto const valid = http_get_on(
						server.port(),
						"/echo",
						std::format("Cookie: session={}; preference={}; plain=nodot\r\n", *session, *preference));
					REQUIRE(valid.starts_with("HTTP/1.1 200 OK"));
					CHECK(extract_body(valid) == "user42|user42|nodot");

					auto const replay = http_get_on(
						server.port(),
						"/echo",
						std::format("Cookie: session={}; preference={}; plain=nodot\r\n", *preference, *preference));
					REQUIRE(replay.starts_with("HTTP/1.1 200 OK"));
					CHECK(extract_body(replay) == "|user42|nodot");

					auto const case_replay = http_get_on(
						server.port(),
						"/echo",
						std::format(
							"Cookie: session={}; plain=nodot\r\n",
							conflux::http::sign_cookie_unchecked("Session", "user42", secret)));
					REQUIRE(case_replay.starts_with("HTTP/1.1 200 OK"));
					CHECK(extract_body(case_replay) == "||nodot");
				}
			}
		}
	}
}

TEST_CASE(
	"cookie_signing_middleware: authenticated name and value boundaries cannot be shifted") {
	auto const secrets = single_secret_rotation(std::string{kCookieMiddlewareSecret});
	conflux::http::Router router;
	router.use(
		conflux::http::cookie_signing_middleware({
			.secrets = secrets,
			.required_signed_cookies = {"a"},
		}));
	router.get("/echo", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::format("{}|{}", req.cookies["a"], req.cookies["ab"]));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const signed_value = conflux::http::sign_cookie_unchecked("ab", "c", kCookieMiddlewareSecret);
	auto const shifted_value = "b" + signed_value;
	auto const response =
		http_get_on(server.port(), "/echo", std::format("Cookie: a={}; ab={}\r\n", shifted_value, signed_value));
	REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
	CHECK(extract_body(response) == "|c");
}
