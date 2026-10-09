#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.etag;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.security;
import conflux.tests.support;

using namespace conflux::tests;

namespace {

std::uint16_t g_security_port = 0;

void ensure_security_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::SecurityOptions sopts{};
		sopts.hsts_only_on_tls = false;
		conflux::http::Router router;
		router.use(conflux::http::security_headers_middleware(sopts));
		router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		g_security_port = start_mw_server(mw_config(), std::move(router));
	});
}

constexpr auto kSecurityFields = std::array<std::string_view, 7>{
	"Strict-Transport-Security",
	"X-Frame-Options",
	"X-Content-Type-Options",
	"X-XSS-Protection",
	"Referrer-Policy",
	"Permissions-Policy",
	"Content-Security-Policy"};

conflux::http::HttpFields response_fields(
	std::string_view response) {
	conflux::http::HttpFields fields{true};
	auto remaining = response.substr(0, response.find("\r\n\r\n"));
	while (!remaining.empty()) {
		auto const end = remaining.find("\r\n");
		auto const line = remaining.substr(0, end);
		auto const colon = line.find(':');
		if (colon != std::string_view::npos) {
			fields.append(std::string{line.substr(0, colon)}, std::string{line.substr(colon + 2)});
		}
		if (end == std::string_view::npos) {
			break;
		}
		remaining.remove_prefix(end + 2);
	}
	return fields;
}

conflux::http::Response conflicting_security_response(
	conflux::http::OwnedRequest const &req) {
	auto response = conflux::http::Response::text("ok");
	response.headers = {
		{"X-Unrelated", "first"}
    };
	for (auto const name: kSecurityFields) {
		auto lower = conflux::http::ascii_lower(name);
		auto mixed = lower;
		mixed.front() = name.front();
		auto const value = name == "Strict-Transport-Security" ? "max-age=0" : "handler-value";
		if (req.params["mode"] == "mixed") {
			response.headers.append(std::move(mixed), value);
		} else {
			response.headers.append(std::string{name}, value);
			if (req.params["mode"] == "duplicates") {
				response.headers.append(std::string{name}, value);
				response.headers.append(std::move(lower), value);
				response.headers.append(std::move(mixed), value);
			}
		}
	}
	response.headers.append("x-unrelated", "second");
	response.headers.append("Set-Cookie", "header=two; Path=/");
	response.headers.append("X-End", "tail");
	response.set_cookie("first", "one", "Path=/");
	if (req.params["delivery"] != "deferred") {
		return response;
	}
	auto pending = std::make_shared<conflux::http::DeferredResponse>();
	pending->complete(std::move(response));
	auto outer = conflux::http::Response::deferred(std::move(pending));
	outer.headers.append("X-Outer", "metadata");
	outer.set_cookie("outer", "three", "Path=/");
	return outer;
}

} // namespace

TEST_CASE(
	"security: default options inject HSTS header") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("Strict-Transport-Security:") != std::string::npos);
	REQUIRE(resp.find("max-age=") != std::string::npos);
}

TEST_CASE(
	"security: default options inject X-Frame-Options DENY") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("X-Frame-Options: DENY") != std::string::npos);
}

TEST_CASE(
	"security: default options inject X-Content-Type-Options nosniff") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("X-Content-Type-Options: nosniff") != std::string::npos);
}

TEST_CASE(
	"security: default options inject Referrer-Policy") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("Referrer-Policy:") != std::string::npos);
}

TEST_CASE(
	"security: default X-XSS-Protection is 0 (OWASP-recommended)") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("X-XSS-Protection: 0") != std::string::npos);
}

TEST_CASE(
	"security: default options inject Permissions-Policy") {
	ensure_security_server();
	auto resp = http_get_on(g_security_port, "/");
	REQUIRE(resp.find("Permissions-Policy:") != std::string::npos);
}

TEST_CASE(
	"security: custom CSP is injected") {
	auto cfg = mw_config();

	conflux::http::SecurityOptions sopts{};
	sopts.csp = "default-src 'self'";

	conflux::http::Router router;
	router.use(conflux::http::security_headers_middleware(sopts));
	router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });

	ScopedTestServer srv{cfg, std::move(router)};
	auto resp = http_get_on(srv.port(), "/");
	REQUIRE(resp.find("Content-Security-Policy: default-src 'self'") != std::string::npos);
}

TEST_CASE(
	"security: hsts with no subdomains omits includeSubDomains") {
	auto cfg = mw_config();

	conflux::http::SecurityOptions sopts{};
	sopts.hsts_include_subdomains = false;
	sopts.hsts_only_on_tls = false;

	conflux::http::Router router;
	router.use(conflux::http::security_headers_middleware(sopts));
	router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });

	ScopedTestServer srv{cfg, std::move(router)};
	auto resp = http_get_on(srv.port(), "/");
	REQUIRE(resp.find("Strict-Transport-Security:") != std::string::npos);
	REQUIRE(resp.find("includeSubDomains") == std::string::npos);
}

TEST_CASE(
	"security: hsts_max_age=0 disables HSTS header") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::security_headers_middleware({.hsts_max_age = 0}));
		router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/");
	REQUIRE(resp.find("Strict-Transport-Security") == std::string::npos);
}

TEST_CASE(
	"security: empty frame_options disables X-Frame-Options header") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::security_headers_middleware({.frame_options = ""}));
		router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/");
	REQUIRE(resp.find("X-Frame-Options") == std::string::npos);
}

TEST_CASE(
	"security: authoritative default and custom fields replace case variants and duplicates including deferred "
	"responses") {
	for (bool const custom: {false, true}) {
		DYNAMIC_SECTION("custom=" << custom) {
			conflux::http::SecurityOptions opts{};
			opts.hsts_only_on_tls = false;
			if (custom) {
				opts.hsts_max_age = 123;
				opts.hsts_include_subdomains = false;
				opts.frame_options = "SAMEORIGIN";
				opts.xss_protection = "1; mode=block";
				opts.referrer_policy = "no-referrer";
				opts.permissions_policy = "camera=()";
				opts.csp = "default-src 'self'";
			}
			conflux::http::Router router;
			if (custom) {
				router.use(conflux::http::etag_middleware());
			}
			router.use(conflux::http::security_headers_middleware(opts));
			router.get("/{delivery}/{mode}", conflicting_security_response);
			ScopedTestServer server{mw_config(), std::move(router)};
			auto const expected = std::array<std::string_view, 7>{
				custom ? "max-age=123" : "max-age=31536000; includeSubDomains",
				opts.frame_options,
				"nosniff",
				opts.xss_protection,
				opts.referrer_policy,
				opts.permissions_policy,
				custom ? std::string_view{opts.csp} : "handler-value"};
			for (auto const delivery: {"immediate", "deferred"}) {
				for (auto const mode: {"exact", "mixed", "duplicates"}) {
					CAPTURE(delivery, mode);
					auto const response = http_get_on(server.port(), std::format("/{}/{}", delivery, mode));
					REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
					CHECK(response.ends_with("\r\n\r\nok"));
					auto const fields = response_fields(response);
					for (std::size_t index{}; index < kSecurityFields.size(); ++index) {
						CAPTURE(kSecurityFields[index]);
						auto const count = !custom && index == 6 && std::string_view{mode} == "duplicates" ? 4U : 1U;
						CHECK(fields.header_count(kSecurityFields[index]) == count);
						CHECK(fields.header_value(kSecurityFields[index]) == expected[index]);
					}
					CHECK(fields.header_count("X-Unrelated") == 2);
					CHECK(fields.header_value("X-Unrelated") == "first");
					CHECK(fields.header_value("X-End") == "tail");
					CHECK(response.find("Set-Cookie: first=one; Path=/\r\n") != std::string::npos);
					CHECK(response.find("Set-Cookie: header=two; Path=/\r\n") != std::string::npos);
					if (std::string_view{delivery} == "deferred") {
						CHECK(fields.header_value("X-Outer") == "metadata");
						CHECK(response.find("Set-Cookie: outer=three; Path=/\r\n") != std::string::npos);
					}
				}
			}
		}
	}
}

TEST_CASE(
	"security: disabled options and plain HTTP TLS-only HSTS preserve handler fields") {
	for (bool const tls_only: {false, true}) {
		DYNAMIC_SECTION("tls_only=" << tls_only) {
			conflux::http::SecurityOptions opts{};
			opts.hsts_max_age = tls_only ? 31536000U : 0U;
			opts.frame_options.clear();
			opts.nosniff = false;
			opts.xss_protection.clear();
			opts.referrer_policy.clear();
			opts.permissions_policy.clear();
			conflux::http::Router router;
			router.use(conflux::http::security_headers_middleware(opts));
			router.get("/{delivery}/{mode}", conflicting_security_response);
			ScopedTestServer server{mw_config(), std::move(router)};
			for (auto const delivery: {"immediate", "deferred"}) {
				auto const response = http_get_on(server.port(), std::format("/{}/duplicates", delivery));
				REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
				auto const fields = response_fields(response);
				for (auto const name: kSecurityFields) {
					CAPTURE(name);
					CHECK(fields.header_count(name) == 4);
					CHECK(
						fields.header_value(name)
						== (name == "Strict-Transport-Security" ? "max-age=0" : "handler-value"));
				}
			}
		}
	}
}
