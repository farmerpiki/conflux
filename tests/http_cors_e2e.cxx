#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.cors;
import conflux.net.http.client;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using namespace conflux::tests;

namespace {

std::uint16_t g_cors_port = 0;

void ensure_cors_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::cors_middleware({.allowed_origins = {"https://test.example"}}));
		router.get("/api", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"ok":true})");
		});
		router.get("/vary", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("vary");
			r.headers["Vary"] = "Accept-Encoding";
			return r;
		});
		g_cors_port = start_mw_server(mw_config(), std::move(router));
	});
}

std::uint16_t g_cors_cred_port = 0;

void ensure_cors_cred_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::cors_middleware({
				.allowed_origins = {"https://foo.example"},
				.expose_headers = {"X-Custom-Header", "X-Request-Id"},
				.allow_credentials = true,
        }));
		router.get("/api", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"ok":true})");
		});
		g_cors_cred_port = start_mw_server(mw_config(), std::move(router));
	});
}

std::uint16_t g_cors_wildcard_port = 0;

void ensure_cors_wildcard_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::cors_middleware());
		router.get("/api", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"ok":true})");
		});
		g_cors_wildcard_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"cors: preflight with matching origin returns 204 and ACAO") {
	ensure_cors_server();
	auto resp = http_options_on(
		g_cors_port,
		"/api",
		"Origin: https://test.example\r\n"
		"Access-Control-Request-Method: GET\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 204"));
	REQUIRE(resp.find("Access-Control-Allow-Origin: https://test.example") != std::string::npos);
	REQUIRE(resp.find("Access-Control-Allow-Methods:") != std::string::npos);
}

TEST_CASE(
	"cors: preflight with non-matching origin has no ACAO") {
	ensure_cors_server();
	auto resp = http_options_on(
		g_cors_port,
		"/api",
		"Origin: https://evil.com\r\n"
		"Access-Control-Request-Method: GET\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 204"));
	REQUIRE(resp.find("Access-Control-Allow-Origin:") == std::string::npos);
}

TEST_CASE(
	"cors: GET with matching origin receives ACAO header") {
	ensure_cors_server();
	auto resp = http_get_on(g_cors_port, "/api", "Origin: https://test.example\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Access-Control-Allow-Origin: https://test.example") != std::string::npos);
}

TEST_CASE(
	"cors: GET with matching origin appends Origin to existing Vary") {
	ensure_cors_server();
	auto resp = http_get_on(g_cors_port, "/vary", "Origin: https://test.example\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Vary: Accept-Encoding, Origin") != std::string::npos);
}

TEST_CASE(
	"cors: GET without Origin header has no ACAO header") {
	ensure_cors_server();
	auto resp = http_get_on(g_cors_port, "/api");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Access-Control-Allow-Origin:") == std::string::npos);
}

TEST_CASE(
	"cors: explicit origin supports credentials") {
	ensure_cors_cred_server();
	auto resp = http_get_on(g_cors_cred_port, "/api", "Origin: https://foo.example\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Access-Control-Allow-Origin: https://foo.example") != std::string::npos);
	REQUIRE(resp.find("Access-Control-Allow-Credentials: true") != std::string::npos);
}

TEST_CASE(
	"cors: wildcard origin with credentials is rejected") {
	REQUIRE_THROWS_AS(
		conflux::http::cors_middleware({.allowed_origins = {"*"}, .allow_credentials = true}),
		std::invalid_argument);
}

TEST_CASE(
	"cors: expose_headers present in non-preflight response") {
	ensure_cors_cred_server();
	auto resp = http_get_on(g_cors_cred_port, "/api", "Origin: https://foo.example\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Access-Control-Expose-Headers:") != std::string::npos);
	REQUIRE(resp.find("X-Custom-Header") != std::string::npos);
	REQUIRE(resp.find("X-Request-Id") != std::string::npos);
}

TEST_CASE(
	"cors: preflight with explicit origin sets credentials header") {
	ensure_cors_cred_server();
	auto resp = http_options_on(
		g_cors_cred_port,
		"/api",
		"Origin: https://foo.example\r\n"
		"Access-Control-Request-Method: POST\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 204"));
	REQUIRE(resp.find("Access-Control-Allow-Origin: https://foo.example") != std::string::npos);
	REQUIRE(resp.find("Access-Control-Allow-Credentials: true") != std::string::npos);
}

TEST_CASE(
	"cors: wildcard origin without credentials returns ACAO: *") {
	ensure_cors_wildcard_server();
	auto resp = http_get_on(g_cors_wildcard_port, "/api", "Origin: https://any.example\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Access-Control-Allow-Origin: *") != std::string::npos);
	REQUIRE(resp.find("Access-Control-Allow-Credentials:") == std::string::npos);
}

TEST_CASE(
	"cors: OPTIONS without Access-Control-Request-Method is not a preflight") {
	ensure_cors_server();
	auto resp = http_options_on(g_cors_port, "/api", "Origin: https://test.example\r\n");
	REQUIRE(resp.find("Access-Control-Allow-Origin: https://test.example") != std::string::npos);
	REQUIRE(resp.find("Access-Control-Allow-Methods:") == std::string::npos);
}

TEST_CASE(
	"cors: missing and denied origins retain Vary") {
	ensure_cors_server();
	for (std::string_view const headers: {"", "Origin: https://denied.example\r\n"}) {
		auto const response = http_get_on(g_cors_port, "/vary", headers);
		CHECK(response.find("Vary: Accept-Encoding, Origin") != std::string::npos);
		CHECK(response.find("Access-Control-Allow-Origin:") == std::string::npos);
	}
	auto const denied = http_options_on(
		g_cors_port,
		"/api",
		"Origin: https://denied.example\r\nAccess-Control-Request-Method: GET\r\n");
	CHECK(denied.find("Vary: Origin") != std::string::npos);
}

TEST_CASE(
	"cors: configured grants replace immediate and nested deferred fields while absent Origin preserves handler "
	"fields") {
	constexpr auto grant_fields = std::array<std::string_view, 6>{
		"Access-Control-Allow-Origin",
		"Access-Control-Allow-Credentials",
		"Access-Control-Expose-Headers",
		"Access-Control-Allow-Methods",
		"Access-Control-Allow-Headers",
		"Access-Control-Max-Age"};
	for (bool const enabled: {false, true}) {
		CAPTURE(enabled);
		auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
		conflux::http::CorsOptions options{.allowed_origins = {"https://allowed.example"}};
		options.allow_credentials = enabled;
		if (enabled) {
			options.expose_headers = {"X-Visible"};
		}
		conflux::http::Router router;
		router.use(conflux::http::cors_middleware(std::move(options)));
		router.get("/{delivery}", [pool, grant_fields](conflux::http::RequestView const &request) {
			auto response = conflux::http::Response::text("cors-body");
			response.headers = {
				{"X-Unrelated", "first"}
            };
			for (auto const name: grant_fields) {
				auto const value = name == "Access-Control-Allow-Origin" ? "*" : "true";
				response.headers.append(conflux::http::ascii_lower(name), value);
				response.headers.append(std::string{name}, value);
			}
			response.headers.append("x-unrelated", "second");
			response.headers.append("Vary", "Accept-Encoding");
			response.set_cookie("terminal", "retained", "Path=/");
			if (request.params["delivery"] == "immediate") {
				return response;
			}
			auto terminal = std::make_shared<conflux::http::DeferredResponse>();
			auto nested = conflux::http::Response::deferred(terminal);
			nested.headers = {
				{"X-Inner", "retained"}
            };
			nested.set_cookie("inner", "retained", "Path=/");
			auto pending = std::make_shared<conflux::http::DeferredResponse>();
			pending->complete(std::move(nested));
			auto envelope = conflux::http::Response::deferred(std::move(pending));
			envelope.headers = {
				{"X-Outer", "retained"}
            };
			for (auto const name: grant_fields) {
				auto const value = name == "Access-Control-Allow-Origin" ? "*" : "true";
				envelope.headers.append(conflux::http::ascii_lower(name), value);
				envelope.headers.append(std::string{name}, value);
			}
			envelope.headers.append("Vary", "X-Envelope");
			envelope.set_cookie("outer", "retained", "Path=/");
			if (!pool->enqueue([terminal, response = std::move(response)]() mutable {
					terminal->complete(std::move(response));
				})) {
				return conflux::http::Response::internal_error();
			}
			return envelope;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		conflux::http::HttpClient client;
		for (std::string_view const delivery: {"immediate", "deferred"}) {
			for (std::string_view const origin: {"https://allowed.example", "https://denied.example", ""}) {
				CAPTURE(delivery, origin);
				auto request =
					conflux::http::ClientRequest::get(std::format("http://127.0.0.1:{}/{}", server.port(), delivery));
				if (!origin.empty()) {
					request.header("Origin", origin);
				}
				auto const response = client.blocking_send(std::move(request).build());
				REQUIRE(response);
				REQUIRE(response->head.status == 200);
				CHECK(response->body == "cors-body");
				CHECK(response->head.headers.header_count("x-unrelated") == 2);
				CHECK(response->head.headers.header_value("vary").contains("Accept-Encoding"));
				CHECK(response->head.headers.header_value("vary").contains("Origin"));
				CHECK(response->head.set_cookies.size() == (delivery == "deferred" ? 3 : 1));
				if (delivery == "deferred") {
					CHECK(response->head.headers.header_value("x-inner") == "retained");
					CHECK(response->head.headers.header_value("x-outer") == "retained");
					CHECK(response->head.headers.header_value("vary").contains("X-Envelope"));
				}
				if (origin.empty()) {
					for (auto const name: grant_fields) {
						CHECK(response->head.headers.header_count(name) == 2);
					}
				} else if (origin == "https://denied.example") {
					for (auto const name: grant_fields) {
						CHECK(response->head.headers.header_count(name) == 0);
					}
				} else {
					CHECK(response->head.headers.header_count("access-control-allow-origin") == 1);
					CHECK(response->head.headers.header_value("access-control-allow-origin") == origin);
					CHECK(response->head.headers.header_count("access-control-allow-credentials") == (enabled ? 1 : 0));
					CHECK(response->head.headers.header_count("access-control-expose-headers") == (enabled ? 1 : 0));
					if (enabled) {
						CHECK(response->head.headers.header_value("access-control-allow-credentials") == "true");
						CHECK(response->head.headers.header_value("access-control-expose-headers") == "X-Visible");
					}
					CHECK(response->head.headers.header_count("access-control-allow-methods") == 0);
					CHECK(response->head.headers.header_count("access-control-allow-headers") == 0);
					CHECK(response->head.headers.header_count("access-control-max-age") == 0);
				}
			}
		}
	}
}
