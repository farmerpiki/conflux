#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.etag;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using namespace conflux::tests;

namespace {

std::uint16_t g_etag_port = 0;

std::string extract_header(
	std::string_view resp,
	std::string_view name) {
	auto needle = std::string{"\r\n"} + std::string{name} + ": ";
	auto pos = resp.find(needle);
	if (pos == std::string_view::npos) {
		return {};
	}
	pos += needle.size();
	auto end = resp.find("\r\n", pos);
	if (end == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos, end - pos)};
}

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

void ensure_etag_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::etag_middleware());
		router.get("/content", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("hello world");
		});
		router.get("/empty", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text(""); });
		g_etag_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"etag: response gets ETag header") {
	ensure_etag_server();
	auto resp = http_get_on(g_etag_port, "/content");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("ETag: \"") != std::string::npos);
}

TEST_CASE(
	"etag: If-None-Match matching ETag returns 304") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(resp1, "ETag");
	REQUIRE(!etag.empty());
	auto resp2 = http_get_on(g_etag_port, "/content", std::format("If-None-Match: {}\r\n", etag));
	REQUIRE(resp2.starts_with("HTTP/1.1 304"));
	CHECK(extract_header(resp2, "ETag") == etag);
}

TEST_CASE(
	"etag: If-None-Match wildcard returns 304") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(resp1, "ETag");
	REQUIRE(!etag.empty());
	auto resp = http_get_on(g_etag_port, "/content", "If-None-Match: *\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 304"));
	CHECK(extract_header(resp, "ETag") == etag);
}

TEST_CASE(
	"etag: If-None-Match uses weak comparison") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(resp1, "ETag");
	REQUIRE(!etag.empty());
	auto resp2 = http_get_on(g_etag_port, "/content", std::format("If-None-Match: W/{}\r\n", etag));
	REQUIRE(resp2.starts_with("HTTP/1.1 304"));
	REQUIRE(extract_header(resp2, "ETag") == etag);
}

TEST_CASE(
	"etag: If-None-Match non-matching tag returns 200 with body") {
	ensure_etag_server();
	auto resp = http_get_on(g_etag_port, "/content", "If-None-Match: \"000000\"\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "hello world");
}

TEST_CASE(
	"etag: empty body response has no ETag") {
	ensure_etag_server();
	auto resp = http_get_on(g_etag_port, "/empty");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("ETag:") == std::string::npos);
}

TEST_CASE(
	"etag: two requests to same route return same ETag") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto resp2 = http_get_on(g_etag_port, "/content");
	auto etag1 = extract_header(resp1, "ETag");
	auto etag2 = extract_header(resp2, "ETag");
	REQUIRE(!etag1.empty());
	REQUIRE(etag1 == etag2);
}

TEST_CASE(
	"etag: weak option produces W/ prefix") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::etag_middleware({.weak = true}));
		router.get("/w", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("body"); });
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/w");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto etag = extract_header(resp, "ETag");
	REQUIRE(!etag.empty());
	REQUIRE(etag.starts_with("W/\""));
}

TEST_CASE(
	"etag: If-None-Match with multiple values matches correct ETag") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(resp1, "ETag");
	REQUIRE(!etag.empty());
	auto inm = std::format("\"deadbeef\", {}, \"cafebabe\"", etag);
	auto resp2 = http_get_on(g_etag_port, "/content", std::format("If-None-Match: {}\r\n", inm));
	REQUIRE(resp2.starts_with("HTTP/1.1 304"));
}

TEST_CASE(
	"etag: weak If-None-Match matches strong ETag (RFC 7232 weak comparison)") {
	ensure_etag_server();
	auto resp1 = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(resp1, "ETag");
	REQUIRE(!etag.empty());
	auto weak_inm = std::string{"W/"} + etag;
	auto resp2 = http_get_on(g_etag_port, "/content", std::format("If-None-Match: {}\r\n", weak_inm));
	REQUIRE(resp2.starts_with("HTTP/1.1 304"));
}

TEST_CASE(
	"etag: handler-set ETag is not overwritten by middleware") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router r;
		r.use(conflux::http::etag_middleware());
		r.get("/custom", [](conflux::http::OwnedRequest const &) {
			auto resp = conflux::http::Response::text("body");
			resp.headers["ETag"] = "\"custom-etag-42\"";
			return resp;
		});
		port = start_mw_server(mw_config(), std::move(r));
	});
	auto resp = http_get_on(port, "/custom");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_header(resp, "ETag") == "\"custom-etag-42\"");
}

TEST_CASE(
	"etag: error responses take precedence over conditional retrieval") {
	ensure_etag_server();
	auto const response = http_get_on(g_etag_port, "/missing", "If-None-Match: *\r\n");
	CHECK(response.starts_with("HTTP/1.1 404"));
}

TEST_CASE(
	"etag: unsafe preconditions run before a state-changing handler") {
	auto writes = std::make_shared<std::atomic<int>>(0);
	conflux::http::Router router;
	router.use(
		conflux::http::etag_middleware(
			{.current_etag = [](conflux::http::RequestView const &) -> std::optional<std::string> {
				return "\"current\"";
			}}));
	router.post("/write", [writes](conflux::http::RequestView const &) {
		++*writes;
		return conflux::http::Response::text("updated");
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	LocalTcpClient client{srv.port()};
	std::string_view const request =
		"POST /write HTTP/1.1\r\nHost: localhost\r\nIf-None-Match: *\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
	REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
	CHECK(client.read_until_close().starts_with("HTTP/1.1 412"));
	CHECK(writes->load() == 0);
}

TEST_CASE(
	"etag: repeated conditions include later matching fields") {
	ensure_etag_server();
	auto initial = http_get_on(g_etag_port, "/content");
	auto etag = extract_header(initial, "ETag");
	REQUIRE(!etag.empty());
	auto response =
		http_get_on(g_etag_port, "/content", std::format("If-None-Match: \"other\"\r\nIf-None-Match: {}\r\n", etag));
	CHECK(response.starts_with("HTTP/1.1 304"));
	conflux::http::Router router;
	router.use(conflux::http::etag_middleware({.current_etag = [](conflux::http::RequestView const &) {
		return std::optional<std::string>{"\"current\""};
	}}));
	router.post("/write", [](conflux::http::RequestView const &) { return conflux::http::Response::text("written"); });
	ScopedTestServer server{mw_config(), std::move(router)};
	auto blocked = http_post_on(
		server.port(),
		"/write",
		"text/plain",
		"body",
		"If-None-Match: \"other\"\r\nIf-None-Match: \"current\"\r\n");
	CHECK(blocked.starts_with("HTTP/1.1 412"));
}

TEST_CASE(
	"etag: supplied validator still handles conditional retrieval") {
	conflux::http::Router router;
	router.use(conflux::http::etag_middleware());
	router.get("/custom", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("body");
		response.headers["ETag"] = "\"custom\"";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto response = http_get_on(server.port(), "/custom", "If-None-Match: \"custom\"\r\n");
	CHECK(response.starts_with("HTTP/1.1 304"));
	CHECK(extract_header(response, "ETag") == "\"custom\"");
}

TEST_CASE(
	"etag: conditional response preserves repeated cache metadata") {
	conflux::http::Router router;
	router.use(conflux::http::etag_middleware());
	router.get("/vary", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("body");
		response.headers["ETag"] = "\"full\"";
		response.headers.append("Vary", "Accept-Encoding");
		response.headers.append("Vary", "Accept-Language");
		response.headers.append("Cache-Control", "public");
		response.headers.append("Cache-Control", "max-age=60");
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/vary", "If-None-Match: \"full\"\r\n");
	CHECK(response.starts_with("HTTP/1.1 304"));
	CHECK(response.find("Vary: Accept-Encoding\r\n") != std::string::npos);
	CHECK(response.find("Vary: Accept-Language\r\n") != std::string::npos);
	CHECK(response.find("Cache-Control: public\r\n") != std::string::npos);
	CHECK(response.find("Cache-Control: max-age=60\r\n") != std::string::npos);
}

TEST_CASE(
	"etag: partial content requires a full representation validator") {
	conflux::http::Router router;
	router.use(conflux::http::etag_middleware());
	router.get("/range", [](conflux::http::RequestView const &request) {
		auto response = conflux::http::Response::text("abc", 206);
		response.headers["Content-Range"] = "bytes 0-2/12";
		if (request.header("x-validator") == "yes") {
			response.headers["ETag"] = "\"whole-representation\"";
		}
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const partial = http_get_on(server.port(), "/range");
	CHECK(partial.starts_with("HTTP/1.1 206"));
	CHECK(extract_header(partial, "ETag").empty());
	CHECK(extract_body(partial) == "abc");
	auto const conditional =
		http_get_on(server.port(), "/range", "X-Validator: yes\r\nIf-None-Match: \"whole-representation\"\r\n");
	CHECK(conditional.starts_with("HTTP/1.1 304"));
	CHECK(extract_header(conditional, "ETag") == "\"whole-representation\"");
}

TEST_CASE(
	"etag: deferred responses generate and evaluate validators") {
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	conflux::http::Router router;
	router.use(conflux::http::etag_middleware());
	router.get("/later", [pool](conflux::http::RequestView const &) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([pending] {
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
				pending->complete(conflux::http::Response::text("deferred representation"));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(pending);
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/later");
	REQUIRE(response.starts_with("HTTP/1.1 200"));
	auto const validator = extract_header(response, "ETag");
	REQUIRE(!validator.empty());
	CHECK(extract_body(response) == "deferred representation");
	auto const conditional = http_get_on(server.port(), "/later", std::format("If-None-Match: {}\r\n", validator));
	CHECK(conditional.starts_with("HTTP/1.1 304"));
	CHECK(extract_body(conditional).empty());
}

TEST_CASE(
	"etag: wildcard conditions match existing empty representations") {
	ensure_etag_server();
	auto const response = http_get_on(g_etag_port, "/empty", "If-None-Match: *\r\n");
	CHECK(response.starts_with("HTTP/1.1 304"));
	CHECK(extract_body(response).empty());
	CHECK(extract_header(response, "ETag").empty());
}

TEST_CASE(
	"etag: conditional responses preserve cookies and applicable response policy") {
	for (bool deferred: {false, true}) {
		conflux::http::Router router;
		router.use(conflux::http::etag_middleware());
		router.get("/metadata", [deferred](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text("representation");
			response.headers.append("ETag", "\"metadata\"");
			response.set_cookie("first", "one", "Path=/");
			response.headers.append("Set-Cookie", "second=two; Path=/");
			response.headers.append("Access-Control-Allow-Origin", "https://example.test");
			response.headers.append("Content-Security-Policy", "default-src 'self'");
			response.headers.append("X-Metadata", "first");
			response.headers.append("X-Metadata", "second");
			response.headers.append("Repr-Digest", "sha-256=:selected-representation:");
			response.headers.append("Content-Digest", "sha-256=:message-content:");
			response.headers.append("Content-Length", "14");
			if (!deferred) {
				return response;
			}
			auto pending = std::make_shared<conflux::http::DeferredResponse>();
			pending->complete(std::move(response));
			return conflux::http::Response::deferred(pending);
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const response = http_get_on(server.port(), "/metadata", "If-None-Match: \"metadata\"\r\n");
		REQUIRE(response.starts_with("HTTP/1.1 304"));
		CHECK(response.find("Set-Cookie: first=one; Path=/\r\n") != std::string::npos);
		CHECK(response.find("Set-Cookie: second=two; Path=/\r\n") != std::string::npos);
		CHECK(response.find("Access-Control-Allow-Origin: https://example.test\r\n") != std::string::npos);
		CHECK(response.find("Content-Security-Policy: default-src 'self'\r\n") != std::string::npos);
		CHECK(response.find("X-Metadata: first\r\n") != std::string::npos);
		CHECK(response.find("X-Metadata: second\r\n") != std::string::npos);
		CHECK(response.find("Repr-Digest: sha-256=:selected-representation:\r\n") != std::string::npos);
		CHECK(response.find("Content-Digest:") == std::string::npos);
		CHECK(response.find("Content-Length:") == std::string::npos);
		CHECK(extract_body(response).empty());
	}
}
