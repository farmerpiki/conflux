#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.csrf;
import conflux.net.router;
import conflux.tests.support;

using namespace conflux::tests;

namespace {

std::uint16_t g_csrf_port = 0;

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

std::string extract_set_cookie(
	std::string_view resp,
	std::string_view name) {
	std::string const needle = std::string{"Set-Cookie: "} + std::string{name} + "=";
	auto pos = resp.find(needle);
	if (pos == std::string_view::npos) {
		return {};
	}
	pos += needle.size();
	auto end = resp.find_first_of(";\r\n", pos);
	return std::string{resp.substr(pos, end - pos)};
}

void ensure_csrf_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::csrf_middleware());
		router.get("/page", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::html("<form>");
		});
		router.post("/submit", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		g_csrf_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"csrf: GET sets __Host-csrf_token cookie and X-CSRF-Token response header") {
	ensure_csrf_server();
	auto resp = http_get_on(g_csrf_port, "/page");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Set-Cookie: __Host-csrf_token=") != std::string::npos);
	REQUIRE(resp.find("X-CSRF-Token: ") != std::string::npos);
}

TEST_CASE(
	"csrf: safe requests regenerate malformed cookie values") {
	ensure_csrf_server();
	for (std::string_view const malformed:
		 {"chosen,token", "chosen\"token", "chosen\\token", "chosen\x80", "chosen\xff"}) {
		CAPTURE(malformed);
		auto const response =
			http_get_on(g_csrf_port, "/page", std::format("Cookie: __Host-csrf_token={}\r\n", malformed));
		REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
		auto const token = extract_set_cookie(response, "__Host-csrf_token");
		REQUIRE(token.size() == 32);
		CHECK(token != malformed);
		CHECK(
			token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
			== std::string::npos);
		CHECK(response.contains(std::format("X-CSRF-Token: {}\r\n", token)));
		auto const submitted = http_post_on(
			g_csrf_port,
			"/submit",
			"application/x-www-form-urlencoded",
			"x=1",
			std::format("Cookie: __Host-csrf_token={}\r\nX-CSRF-Token: {}\r\n", token, token));
		CHECK(submitted.starts_with("HTTP/1.1 200 OK"));
		CHECK(extract_body(submitted) == "ok");
	}
}

TEST_CASE(
	"csrf: protected requests reject malformed cookie values even with matching submitted tokens") {
	ensure_csrf_server();
	for (std::string_view const malformed:
		 {"chosen,token", "chosen\"token", "chosen\\token", "chosen\x80", "chosen\xff"}) {
		CAPTURE(malformed);
		for (bool const use_header: {false, true}) {
			CAPTURE(use_header);
			auto const headers = std::format("Cookie: __Host-csrf_token={}\r\n", malformed)
							   + (use_header ? std::format("X-CSRF-Token: {}\r\n", malformed) : "");
			auto const response = http_post_on(
				g_csrf_port,
				"/submit",
				"application/x-www-form-urlencoded",
				use_header ? "x=1" : std::format("csrf_token={}", malformed),
				headers);
			CHECK(response.starts_with("HTTP/1.1 403 Forbidden"));
			CHECK(extract_body(response) == "CSRF token invalid");
			CHECK(response.find("Set-Cookie:") == std::string::npos);
		}
	}
}

TEST_CASE(
	"csrf: valid cookie values are preserved and accepted with matching tokens") {
	ensure_csrf_server();
	for (std::string_view const token: {"chosen-token_123", "token=with:punctuation!~", R"("quoted-token")"}) {
		CAPTURE(token);
		auto const cookie_header = std::format("Cookie: __Host-csrf_token={}\r\n", token);
		auto const response = http_get_on(g_csrf_port, "/page", cookie_header);
		REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
		CHECK(extract_set_cookie(response, "__Host-csrf_token") == token);
		CHECK(response.contains(std::format("X-CSRF-Token: {}\r\n", token)));
		auto const submitted = http_post_on(
			g_csrf_port,
			"/submit",
			"application/x-www-form-urlencoded",
			"x=1",
			cookie_header + std::format("X-CSRF-Token: {}\r\n", token));
		CHECK(submitted.starts_with("HTTP/1.1 200 OK"));
		CHECK(extract_body(submitted) == "ok");
		CHECK(extract_set_cookie(submitted, "__Host-csrf_token") == token);
	}
}

TEST_CASE(
	"csrf: configured cookie and form names retain case") {
	conflux::http::Router router;
	router.use(conflux::http::csrf_middleware({.cookie_name = "__Host-CSRF", .form_field = "CSRF"}));
	router.get("/page", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("page"); });
	router.post("/submit", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const page = http_get_on(server.port(), "/page");
	auto const token = extract_set_cookie(page, "__Host-CSRF");
	REQUIRE(!token.empty());
	for (bool const use_header: {false, true}) {
		auto const headers = std::format("Cookie: __Host-CSRF={}\r\n", token)
						   + (use_header ? std::format("X-CSRF-Token: {}\r\n", token) : "");
		auto const response = http_post_on(
			server.port(),
			"/submit",
			"application/x-www-form-urlencoded",
			use_header ? "x=1" : std::format("CSRF={}", token),
			headers);
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_body(response) == "ok");
	}
	auto const wrong_case = http_post_on(
		server.port(),
		"/submit",
		"application/x-www-form-urlencoded",
		std::format("csrf={}", token),
		std::format("Cookie: __Host-CSRF={}\r\n", token));
	CHECK(wrong_case.starts_with("HTTP/1.1 403"));
}

TEST_CASE(
	"csrf: POST without cookie returns 403") {
	ensure_csrf_server();
	auto resp = http_post_on(g_csrf_port, "/submit", "application/x-www-form-urlencoded", "x=1", "");
	REQUIRE(resp.starts_with("HTTP/1.1 403"));
}

TEST_CASE(
	"csrf: POST with mismatched token returns 403") {
	ensure_csrf_server();
	auto resp = http_post_on(
		g_csrf_port,
		"/submit",
		"application/x-www-form-urlencoded",
		"x=1",
		"Cookie: __Host-csrf_token=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\r\n"
		"X-CSRF-Token: BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 403"));
}

TEST_CASE(
	"csrf: POST with matching cookie and header returns 200") {
	ensure_csrf_server();
	auto get_resp = http_get_on(g_csrf_port, "/page");
	auto token = extract_set_cookie(get_resp, "__Host-csrf_token");
	REQUIRE(!token.empty());
	auto post_resp = http_post_on(
		g_csrf_port,
		"/submit",
		"application/x-www-form-urlencoded",
		"x=1",
		std::format("Cookie: __Host-csrf_token={}\r\nX-CSRF-Token: {}\r\n", token, token));
	REQUIRE(post_resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(post_resp) == "ok");
}

TEST_CASE(
	"csrf: POST with token in form field (no header) returns 200") {
	ensure_csrf_server();
	auto get_resp = http_get_on(g_csrf_port, "/page");
	auto token = extract_set_cookie(get_resp, "__Host-csrf_token");
	REQUIRE(!token.empty());
	auto post_resp = http_post_on(
		g_csrf_port,
		"/submit",
		"application/x-www-form-urlencoded",
		std::format("csrf_token={}", token),
		std::format("Cookie: __Host-csrf_token={}\r\n", token));
	REQUIRE(post_resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(post_resp) == "ok");
}

TEST_CASE(
	"csrf: DELETE without token returns 403") {
	ensure_csrf_server();
	auto resp = conflux::tests::http_request_on(g_csrf_port, "DELETE", "/submit", "", "", "");
	REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));
}

TEST_CASE(
	"csrf: custom protected_methods excludes DELETE") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::csrf_middleware({.protected_methods = {"POST"}}));
		router.get("/page", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::html("<form>");
		});
		router.del("/resource", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("deleted");
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = conflux::tests::http_request_on(port, "DELETE", "/resource", "", "", "");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "deleted");
}

TEST_CASE(
	"csrf: unprefixed attacker cookie and duplicate cookies are rejected") {
	ensure_csrf_server();
	for (std::string_view cookies: {"csrf_token=chosen", "__Host-csrf_token=chosen; __Host-csrf_token=other"}) {
		auto response = http_post_on(
			g_csrf_port,
			"/submit",
			"application/x-www-form-urlencoded",
			"csrf_token=chosen",
			std::format("Cookie: {}\r\n", cookies));
		CHECK(response.starts_with("HTTP/1.1 403"));
	}
}

TEST_CASE(
	"csrf: duplicate submitted header and form tokens are rejected") {
	ensure_csrf_server();
	auto const token = extract_set_cookie(http_get_on(g_csrf_port, "/page"), "__Host-csrf_token");
	REQUIRE(!token.empty());
	auto const cookies = std::format("Cookie: __Host-csrf_token={}\r\n", token);
	for (bool const valid_first: {false, true}) {
		auto const first = valid_first ? std::string_view{token} : "invalid";
		auto const second = valid_first ? "invalid" : std::string_view{token};
		auto const headers = cookies + std::format("X-CSRF-Token: {}\r\nx-csrf-token: {}\r\n", first, second);
		CHECK(http_post_on(g_csrf_port, "/submit", "application/x-www-form-urlencoded", "x=1", headers)
				  .starts_with("HTTP/1.1 403"));
		CHECK(http_post_on(
				  g_csrf_port,
				  "/submit",
				  "application/x-www-form-urlencoded",
				  std::format("csrf_token={}&csrf_token={}", first, second),
				  cookies)
				  .starts_with("HTTP/1.1 403"));
	}
}
