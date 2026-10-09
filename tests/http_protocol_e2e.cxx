// Plain TU — intentionally not a module unit.
// std::thread with a lambda inside a module unit triggers GCC's TU-local
// entity exposure rule (the lambda type leaks into Tup instantiations).
// A plain TU has no such restriction.
#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <conflux/detail/discard.hxx>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

import std;

import conflux.json;
import conflux.http.extended;
import conflux.net.config;
import conflux.net.http_server;
import conflux.net.http.parse_helpers;
import conflux.net.redirect;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using conflux::http::Config;
using namespace conflux::json;
using namespace conflux::tests;

TEST_CASE(
	"HTTP streaming upload failures preserve pending 100 Continue sends") {
	for (bool const fixed_send_buffers: {false, true}) {
		auto config = mw_config();
		config.direct_accept = false;
		config.send_buffer_slabs = fixed_send_buffers ? 8 : 0;
		config.max_body_size = 3;
		conflux::http::Router router;
		router.add_upload_context_with_timeout(
			"POST",
			"/upload",
			nullptr,
			[](conflux::http::RequestView,
			   conflux::http::RequestContext const &context) -> conflux::work::Task<conflux::http::Response> {
				conflux::http::UploadBody upload{context.upload_body};
				for (;;) {
					auto chunk = co_await upload.read();
					if (!chunk) {
						co_return conflux::http::upload_error_response(chunk.error());
					}
					if (!*chunk) {
						break;
					}
				}
				co_return conflux::http::Response::text("unexpected");
			});
		ScopedTestServer server{config, std::move(router)};
		for (bool const oversized: {false, true}) {
			CAPTURE(fixed_send_buffers, oversized);
			LocalTcpClient client{server.port()};
			client.set_recv_timeout(std::chrono::seconds{3});
			auto const request =
				std::string{
					"POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
					"Expect: 100-continue\r\nConnection: close\r\n\r\n"}
				+ (oversized ? "4\r\nabcd\r\n0\r\n\r\n" : "Z\r\n");
			REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
			auto const response = read_until_close_with_state(client.fd());
			REQUIRE(response.closed());
			constexpr std::string_view interim = "HTTP/1.1 100 Continue\r\n\r\n";
			REQUIRE(response.bytes.starts_with(interim));
			auto const final = std::string_view{response.bytes}.substr(interim.size());
			CHECK(final.starts_with(oversized ? "HTTP/1.1 413 " : "HTTP/1.1 400 "));
			CHECK(final.contains("Connection: close\r\n"));
		}
	}
}

TEST_CASE(
	"HTTP streaming upload completion preserves 100 Continue and pipeline ordering") {
	for (bool const fixed_send_buffers: {false, true}) {
		for (bool const delayed: {false, true}) {
			for (bool const chunked: {false, true}) {
				auto config = mw_config();
				config.direct_accept = false;
				config.send_buffer_slabs = fixed_send_buffers ? 8 : 0;
				auto pending = std::make_shared<conflux::http::DeferredResponse>();
				conflux::http::Router router;
				router.add_upload_context_with_timeout(
					"POST",
					"/upload",
					nullptr,
					[pending, delayed](conflux::http::RequestView, conflux::http::RequestContext const &context)
						-> conflux::work::Task<conflux::http::Response> {
						conflux::http::UploadBody upload{context.upload_body};
						std::string payload;
						for (;;) {
							auto chunk = co_await upload.read();
							if (!chunk) {
								co_return conflux::http::upload_error_response(chunk.error());
							}
							if (!*chunk) {
								break;
							}
							payload += (*chunk)->text_view();
						}
						co_return delayed ? conflux::http::Response::deferred(pending) :
											conflux::http::Response::text(std::move(payload));
					});
				router.get("/next", [](conflux::http::RequestView const &) {
					return conflux::http::Response::text("next");
				});
				ScopedTestServer server{config, std::move(router)};
				std::jthread complete{[pending] {
					std::this_thread::sleep_for(std::chrono::milliseconds{100});
					pending->complete(conflux::http::Response::text("uploaded"));
				}};
				CAPTURE(fixed_send_buffers, delayed, chunked);
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{3});
				auto const request = std::format(
					"POST /upload HTTP/1.1\r\nHost: localhost\r\n{}Expect: 100-continue\r\n\r\n{}"
					"GET /next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
					chunked ? "Transfer-Encoding: chunked\r\n" : "Content-Length: 3\r\n",
					chunked ? "3\r\nabc\r\n0\r\n\r\n" : "abc");
				REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
				auto const response = read_until_close_with_state(client.fd());
				REQUIRE(response.closed());
				REQUIRE(response.bytes.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 "));
				CHECK(response.bytes.contains(delayed ? "\r\n\r\nuploadedHTTP/1.1 200 " : "\r\n\r\nabcHTTP/1.1 200 "));
				CHECK(response.bytes.ends_with("\r\n\r\nnext"));
			}
		}
	}
}

TEST_CASE(
	"http1: streaming requests preserve query presence through public request ownership",
	"[http1][uri]") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/stream/{id}",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody upload{ctx.upload_body};
			std::string payload;
			while (true) {
				auto chunk = co_await upload.read();
				if (!chunk) {
					co_return conflux::http::upload_error_response(chunk.error());
				}
				if (!*chunk) {
					break;
				}
				payload += (*chunk)->text_view();
			}
			auto const owned = req.to_owned();
			co_return conflux::http::Response::text(
				std::format("{}:{}:{}:{}", req.query_present, owned.query_present, req.query_string, payload));
		});
	ScopedTestServer origin{mw_config(), std::move(router)};
	for (std::string_view const suffix: {"", "?", "?x=1"}) {
		auto const response = http_post_on(origin.port(), std::format("/stream/1{}", suffix), "text/plain", "abc");
		REQUIRE(response.starts_with("HTTP/1.1 200"));
		CHECK(response.ends_with(
			std::format("{}:{}:{}:abc", !suffix.empty(), !suffix.empty(), suffix.empty() ? suffix : suffix.substr(1))));
	}
}

namespace {

// Actual port chosen by the OS; set once in ensure_server().
std::uint16_t g_test_port = 0;

void ensure_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		Config cfg{};
		cfg.port = 0; // let OS pick a free port — no cross-process port races
		cfg.rings = 1;
		cfg.ring_entries = 256;
		cfg.single_issuer = true;
		cfg.defer_taskrun = true;
		cfg.coop_taskrun = true;
		cfg.taskrun_flag = true;

		conflux::http::Router router;
		router.get("/", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::html("<html><body><h1>Hello from conflux!</h1></body></html>");
		});
		router.get("/hello/{name}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::html(
				std::format("<html><body><h1>Hello, {}!</h1></body></html>", req.params["name"]));
		});
		router.get("/api/ping", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"status":"ok"})");
		});
		router.get(
			"/api/task-ping",
			[](conflux::http::OwnedRequest const &) -> conflux::work::root::Task<conflux::http::Response> {
				auto [task, source] = conflux::work::root::make_task_source<conflux::http::Response>();
				(void)source.try_set_value(
					conflux::work::root::Success<conflux::http::Response>{
						conflux::http::Response::json(R"({"task":"ok"})")});
				return std::move(task);
			});
		router.get("/api/echo-header", [](conflux::http::OwnedRequest const &req) {
			auto v = req.headers["x-test-header"];
			if (v.empty()) {
				return conflux::http::Response::not_found("x-test-header");
			}
			return conflux::http::Response::text(std::string{v});
		});
		router.post("/api/echo-body", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(req.body);
		});
		router.post("/api/echo-json", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(req.body);
		});
		router.get("/api/echo-query", [](conflux::http::OwnedRequest const &req) {
			auto v = req.query["key"];
			if (v.empty()) {
				return conflux::http::Response::not_found("key");
			}
			return conflux::http::Response::text(std::string{v});
		});
		router.get("/api/with-header", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("ok");
			r.headers["X-Custom"] = "hello";
			r.headers["X-Another"] = "world";
			return r;
		});
		router.get("/api/redirect-302", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/api/ping");
		});
		router.get("/api/redirect-301", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/api/ping", 301);
		});
		// PUT / PATCH / DELETE / OPTIONS routes.
		router.put("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"PUT","id":"{}"}})", req.params["id"]));
		});
		router.patch("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"PATCH","id":"{}"}})", req.params["id"]));
		});
		router.del("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"DELETE","id":"{}"}})", req.params["id"]));
		});
		router.options("/api/resource", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("");
			r.status = 204;
			r.status_text = "No Content";
			r.headers["Allow"] = "GET, POST, PUT, PATCH, DELETE, OPTIONS";
			return r;
		});
		// Route group: /api/v2/* with a version header middleware.
		router.group("/api/v2", [](conflux::http::Router::Group &g) {
			g.use([](conflux::http::OwnedRequest const &req, conflux::http::Router::Handler const &next) {
				auto resp = next(req);
				resp.headers["X-Api-Version"] = "2";
				return resp;
			});
			g.get("/status", [](conflux::http::OwnedRequest const &) {
				return conflux::http::Response::json(R"({"v":"2","status":"ok"})");
			});
			g.get("/item/{id}", [](conflux::http::OwnedRequest const &req) {
				return conflux::http::Response::json(std::format(R"({{"id":"{}"}})", req.params["id"]));
			});
		});
		// Route outside the group — must NOT have X-Api-Version header.
		router.get("/api/v1/status", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"v":"1","status":"ok"})");
		});
		// Cookie echo: returns value of named cookie.
		router.get("/api/echo-cookie", [](conflux::http::OwnedRequest const &req) {
			auto v = req.cookies["name"];
			if (v.empty()) {
				return conflux::http::Response::not_found("name");
			}
			return conflux::http::Response::text(std::string{v});
		});
		// Set-cookie: sets two cookies on the response.
		router.get("/api/set-cookie", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("ok");
			r.set_cookie("session", "abc123", "Path=/; HttpOnly");
			r.set_cookie("theme", "dark");
			return r;
		});
		// Create server on heap so port() can be queried from this std::thread
		// while run() blocks on the worker std::thread.
		g_test_port = test_servers().start(cfg, std::move(router));
	});
}
// Connect, send a GET, parse Content-Length, return the full response.
// No shutdown(SHUT_WR) needed — stops reading once body is complete.
std::string http_get(
	std::string_view path) {
	ensure_server();
	return conflux::tests::http_get_on(g_test_port, path);
}
// Like http_get but sends extra request headers.
std::string http_get_with_headers(
	std::string_view path,
	std::string_view extra_headers) {
	ensure_server();
	return conflux::tests::http_get_on(g_test_port, path, extra_headers);
}
// Send a POST request with a body; returns the full response.
std::string http_post(
	std::string_view path,
	std::string_view content_type,
	std::string_view body) {
	ensure_server();
	return conflux::tests::http_post_on(g_test_port, path, content_type, body);
}
// Read exactly one HTTP/1.1 response from an already-connected fd.
// Returns the full raw response (status + headers + body).
// Send two sequential GET requests on one persistent connection.
// Returns {response1, response2}.
std::pair<std::string, std::string> http_two_gets(
	std::string_view path1,
	std::string_view path2) {
	ensure_server();

	LocalTcpClient client{g_test_port};
	auto r1_str = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\n\r\n", path1);
	(void)client.send(r1_str);
	auto resp1 = client.read_one_response();

	auto r2_str = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\n\r\n", path2);
	(void)client.send(r2_str);
	auto resp2 = client.read_one_response();

	return {resp1, resp2};
}
// Returns true if the server closed the connection after the response.
bool server_closed_after(
	std::string_view path,
	std::string_view extra_headers) {
	ensure_server();

	LocalTcpClient client{g_test_port};
	auto req = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\n{}\r\n", path, extra_headers);
	(void)client.send(req);
	(void)client.read_one_response(); // discard response

	// Try one more recv — should return 0 if server closed.
	char probe{};
	auto n = client.recv(&probe, 1);
	return n == 0;
}
// Extract the value of a named header (case-sensitive) from a raw HTTP response.
// Returns empty std::string if not found.
std::string extract_header(
	std::string_view resp,
	std::string_view name) {
	// Search for "\r\nName: " (after the status line).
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
// Extract body (everything after the first blank line).
std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}
void check_problem_code(
	std::string_view resp,
	std::string_view code) {
	auto doc = conflux::json::parse_copy(extract_body(resp));
	REQUIRE(doc.has_value());

	auto code_node = doc->root().at_pointer("/code");
	REQUIRE(code_node.has_value());
	auto code_value = code_node->as_string();
	REQUIRE(code_value.has_value());
	CHECK(*code_value == code);

	auto diagnostic_node = doc->root().at_pointer("/diagnostic_code");
	REQUIRE(diagnostic_node.has_value());
	auto diagnostic_value = diagnostic_node->as_string();
	REQUIRE(diagnostic_value.has_value());
	CHECK(*diagnostic_value == code);
}

} // namespace
// ---------------------------------------------------------------------------
// Basic connectivity
// ---------------------------------------------------------------------------

TEST_CASE(
	"GET / returns 200 with body") {
	auto resp = http_get("/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Hello from conflux") != std::string::npos);
}
TEST_CASE(
	"keep-alive header present on 200") {
	auto resp = http_get("/");
	REQUIRE(resp.find("Connection: keep-alive") != std::string::npos);
}
TEST_CASE(
	"Date header is present on HTTP/1.1 responses") {
	auto resp = http_get("/");
	auto date = extract_header(resp, "Date");
	REQUIRE(date.size() == std::string_view{"Wed, 29 Apr 2026 00:00:00 GMT"}.size());
	REQUIRE(date.ends_with(" GMT"));
}
TEST_CASE(
	"GET /api/ping returns JSON") {
	auto resp = http_get("/api/ping");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("application/json") != std::string::npos);
	REQUIRE(resp.find(R"("status":"ok")") != std::string::npos);
}
TEST_CASE(
	"GET /api/task-ping returns root task payload") {
	auto resp = http_get("/api/task-ping");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find(R"("task":"ok")") != std::string::npos);
}
TEST_CASE(
	"GET /hello/{name} captures param") {
	auto resp = http_get("/hello/World");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Hello, World!") != std::string::npos);
}
TEST_CASE(
	"GET /hello/{name} captures different param") {
	auto resp = http_get("/hello/conflux");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Hello, conflux!") != std::string::npos);
}
TEST_CASE(
	"unregistered route returns 404") {
	auto resp = http_get("/does/not/exist");
	REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
}
TEST_CASE(
	"404 body contains the requested path") {
	auto resp = http_get("/nope");
	REQUIRE(resp.find("/nope") != std::string::npos);
}
// ---------------------------------------------------------------------------
// Headers
// ---------------------------------------------------------------------------

TEST_CASE(
	"request header is accessible in handler") {
	auto resp = http_get_with_headers("/api/echo-header", "X-Test-Header: hello-world\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "hello-world");
}
TEST_CASE(
	"request header lookup is case-insensitive") {
	auto resp = http_get_with_headers("/api/echo-header", "x-test-header: case-test\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "case-test");
}
TEST_CASE(
	"missing request header returns 404") {
	auto resp = http_get("/api/echo-header");
	REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
}
// ---------------------------------------------------------------------------
// POST / body
// ---------------------------------------------------------------------------

TEST_CASE(
	"POST body is echoed back as plain text") {
	auto resp = http_post("/api/echo-body", "text/plain", "hello server");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "hello server");
}
TEST_CASE(
	"POST JSON body is echoed back with application/json content-type") {
	auto resp = http_post("/api/echo-json", "application/json", R"({"key":"value"})");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("application/json") != std::string::npos);
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == R"({"key":"value"})");
}
TEST_CASE(
	"POST with empty body is handled") {
	auto resp = http_post("/api/echo-body", "text/plain", "");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4).empty());
}
TEST_CASE(
	"POST with Expect: 100-continue receives interim response before body") {
	ensure_server();
	LocalTcpClient client{g_test_port};
	client.set_recv_timeout(std::chrono::seconds{5});

	std::string body = "hello server";
	auto req = std::format(
		"POST /api/echo-body HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Type: text/plain\r\n"
		"Content-Length: {}\r\n"
		"Expect: 100-continue\r\n"
		"Connection: close\r\n"
		"\r\n",
		body.size());
	(void)client.send(req);

	auto interim = client.read_headers();
	REQUIRE(interim.starts_with("HTTP/1.1 100 Continue"));

	(void)client.send(body);
	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	CHECK(resp.substr(hdr_end + 4) == body);
}
TEST_CASE(
	"POST with Expect: 100-continue supports pipelined follow-up request") {
	ensure_server();
	LocalTcpClient client{g_test_port};
	client.set_recv_timeout(std::chrono::seconds{5});

	std::string body = "first";
	auto req = std::format(
		"POST /api/echo-body HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nExpect: "
		"100-continue\r\n\r\n",
		body.size());
	(void)client.send(req);
	auto interim = client.read_headers();
	REQUIRE(interim.starts_with("HTTP/1.1 100 Continue"));

	std::string rest = body;
	rest += "GET /api/ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	(void)client.send(rest);
	auto combined = client.read_until_close();
	auto first_pos = combined.find("HTTP/1.1 200 OK");
	REQUIRE(first_pos != std::string::npos);
	auto second_pos = combined.find("HTTP/1.1 200 OK", first_pos + 1);
	REQUIRE(second_pos != std::string::npos);
	auto first = combined.substr(first_pos, second_pos - first_pos);
	auto second = combined.substr(second_pos);
	REQUIRE(extract_body(first) == body);
	REQUIRE(extract_body(second) == R"({"status":"ok"})");
}
TEST_CASE(
	"POST with Expect: 100-continue works with chunked body") {
	ensure_server();
	LocalTcpClient client{g_test_port};
	client.set_recv_timeout(std::chrono::seconds{5});

	std::string_view const headers =
		"POST /api/echo-body HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nTransfer-Encoding: "
		"chunked\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n";
	(void)client.send(headers);
	auto interim = client.read_headers();
	REQUIRE(interim.starts_with("HTTP/1.1 100 Continue"));

	(void)client.send("5\r\nhello\r\n0\r\n\r\n");
	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "hello");
}
TEST_CASE(
	"POST with Expect: 100-continue times out if body never arrives") {
	Config cfg = Config::test();
	cfg.request_timeout_ms = 1500;
	conflux::http::Router router;
	router.post("/upload", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(req.body);
	});
	ScopedTestServer srv{cfg, std::move(router)};

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(srv.port());
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
	timeval tv{.tv_sec = 5, .tv_usec = 0};
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	std::string_view const req =
		"POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n";
	::send(fd, req.data(), req.size(), 0);
	auto interim = read_one_response(fd);
	REQUIRE(interim.starts_with("HTTP/1.1 100 Continue"));

	auto timeout_response = read_one_response(fd);
	::close(fd);
	REQUIRE(timeout_response.starts_with("HTTP/1.1 408 Request Timeout"));
	check_problem_code(timeout_response, "body_timeout");
}
TEST_CASE(
	"POST with unsupported Expect returns 417") {
	ensure_server();
	LocalTcpClient client{g_test_port};
	client.set_recv_timeout(std::chrono::seconds{5});
	std::string req =
		"POST /api/echo-body HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Length: 5\r\n"
		"Expect: wait-for-magic\r\n"
		"Connection: close\r\n"
		"\r\n";
	(void)client.send(req);

	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 417 Expectation Failed"));
}
TEST_CASE(
	"POST to unknown route returns 404") {
	auto resp = http_post("/api/no-such-route", "text/plain", "body");
	REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
}
// ---------------------------------------------------------------------------
// Query std::string (GET form)
// ---------------------------------------------------------------------------

TEST_CASE(
	"query param is parsed and accessible") {
	auto resp = http_get("/api/echo-query?key=hello");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "hello");
}
TEST_CASE(
	"query param is percent-decoded") {
	auto resp = http_get("/api/echo-query?key=hello%20world");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "hello world");
}
TEST_CASE(
	"query param + is decoded as space") {
	auto resp = http_get("/api/echo-query?key=hello+world");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "hello world");
}
TEST_CASE(
	"query std::string does not bleed into path matching") {
	auto resp = http_get("/api/ping?ignored=1");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("application/json") != std::string::npos);
}
TEST_CASE(
	"missing query param returns 404") {
	auto resp = http_get("/api/echo-query");
	REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
}
// ---------------------------------------------------------------------------
// Unicode
// ---------------------------------------------------------------------------

TEST_CASE(
	"percent-encoded UTF-8 multibyte in query is decoded correctly") {
	// café: é = U+00E9 = %C3%A9
	auto resp = http_get("/api/echo-query?key=caf%C3%A9");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "café");
}
TEST_CASE(
	"percent-encoded emoji in query is decoded correctly") {
	// 😀 = U+1F600 = F0 9F 98 80
	auto resp = http_get("/api/echo-query?key=%F0%9F%98%80");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "😀");
}
TEST_CASE(
	"raw UTF-8 bytes in POST body pass through unchanged") {
	auto resp = http_post("/api/echo-body", "text/plain", "héllo");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "héllo");
}
TEST_CASE(
	"malformed percent sequence in query is passed through as-is") {
	// %GG is invalid hex — % emitted literally, GG follows as plain chars
	auto resp = http_get("/api/echo-query?key=%GGx");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.substr(hdr_end + 4) == "%GGx");
}
// ---------------------------------------------------------------------------
// conflux::http::Response headers
// ---------------------------------------------------------------------------

TEST_CASE(
	"custom response headers are sent to client") {
	auto resp = http_get("/api/with-header");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("X-Custom: hello\r\n") != std::string::npos);
	REQUIRE(resp.find("X-Another: world\r\n") != std::string::npos);
}
TEST_CASE(
	"response status_text with CRLF is sanitized") {
	Config cfg = mw_config();
	conflux::http::Router router;
	router.get("/bad-status", [](conflux::http::OwnedRequest const &) {
		conflux::http::Response r = conflux::http::Response::text("ok");
		r.status = 299;
		r.status_text = "Fine\r\nX-Injected: yes";
		return r;
	});
	ScopedTestServer srv{cfg, std::move(router)};
	auto resp = http_get_on(srv.port(), "/bad-status", "Connection: close\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 299 \r\n"));
	REQUIRE(resp.find("X-Injected: yes") == std::string::npos);
}
TEST_CASE(
	"302 redirect sets Location header and status") {
	auto resp = http_get("/api/redirect-302");
	REQUIRE(resp.starts_with("HTTP/1.1 302 Found"));
	REQUIRE(resp.find("Location: /api/ping\r\n") != std::string::npos);
}
TEST_CASE(
	"301 redirect sets Location header and status") {
	auto resp = http_get("/api/redirect-301");
	REQUIRE(resp.starts_with("HTTP/1.1 301 Moved Permanently"));
	REQUIRE(resp.find("Location: /api/ping\r\n") != std::string::npos);
}
TEST_CASE(
	"HTTPS redirect uses absolute-form authority and normalized target") {
	Config cfg = mw_config();
	cfg.http_redirect_to_https = true;
	cfg.https_redirect_hosts = {"example.com"};
	conflux::http::Router router;
	router.get("/path", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
	ScopedTestServer srv{cfg, std::move(router)};

	LocalTcpClient client{srv.port()};
	std::string_view const req =
		"GET http://example.com/path?q=1 HTTP/1.1\r\nHost: ignored.test\r\nConnection: close\r\n\r\n";
	(void)client.send(req);
	auto resp = client.read_until_close();
	REQUIRE(resp.starts_with("HTTP/1.1 308 Permanent Redirect"));
	REQUIRE(resp.find("Location: https://example.com/path?q=1\r\n") != std::string::npos);
	REQUIRE(resp.find("https://example.comhttp://") == std::string::npos);
}
// ---------------------------------------------------------------------------
// Keep-alive / persistent connections
// ---------------------------------------------------------------------------

TEST_CASE(
	"two sequential requests on one connection both succeed") {
	auto [r1, r2] = http_two_gets("/api/ping", "/");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r1.find("{\"status\":\"ok\"}") != std::string::npos);
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.find("Hello from conflux") != std::string::npos);
}
TEST_CASE(
	"Connection: close causes server to close after response") {
	REQUIRE(server_closed_after("/api/ping", "Connection: close\r\n"));
}
TEST_CASE(
	"HTTP/1.0 request causes server to close after response") {
	ensure_server();

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	REQUIRE(fd >= 0);

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(g_test_port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);

	std::string_view const req = "GET /api/ping HTTP/1.0\r\nHost: localhost\r\n\r\n";
	::send(fd, req.data(), req.size(), 0);
	read_one_response(fd);

	char probe{};
	auto n = ::recv(fd, &probe, 1, 0);
	::close(fd);
	REQUIRE(n == 0); // server closed
}

TEST_CASE(
	"HTTP compliance: Host syntax and absolute-form authority") {
	conflux::http::Router router;
	router.get("/authority", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.headers["host"]});
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	for (auto const host: {"bad host", "foo/bar", "[bad", "foo:abc", "[xyz]", "bad%xx", "::1"}) {
		LocalTcpClient client{srv.port()};
		auto const request = std::format("GET /authority HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n", host);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		CHECK(client.read_until_close().starts_with("HTTP/1.1 400"));
	}
	for (auto const host: {"example.test:80", "[::1]:80", "[v1.foo]:80", "encoded%20host"}) {
		LocalTcpClient client{srv.port()};
		auto const request = std::format("GET /authority HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n", host);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		CHECK(client.read_until_close().starts_with("HTTP/1.1 200"));
	}
	LocalTcpClient client{srv.port()};
	std::string_view const request =
		"GET http://target.test:8080/authority?q=1 HTTP/1.1\r\nHost: other.test\r\nConnection: close\r\n\r\n";
	REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
	auto const response = client.read_until_close();
	CHECK(response.ends_with("\r\n\r\ntarget.test:8080"));
}

TEST_CASE(
	"HTTP compliance: HEAD suppresses missing, error and middleware bodies") {
	for (auto const path: {"/missing", "/error", "/early", "/sse-early", "/api/task-ping"}) {
		conflux::http::Router router;
		router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
			if (req.path == "/sse-early") {
				auto channel = std::make_shared<conflux::http::SseChannel>();
				channel->close();
				return conflux::http::Response::sse(std::move(channel));
			}
			return req.path == "/early" ? conflux::http::Response::forbidden() : next(req);
		});
		router.get("/error", [](conflux::http::RequestView const &) -> conflux::http::Response {
			throw std::runtime_error{"expected error"};
		});
		router.get(
			"/api/task-ping",
			[](conflux::http::RequestView const &) -> conflux::work::root::Task<conflux::http::Response> {
				co_return conflux::http::Response::text("deferred content");
			});
		ScopedTestServer srv{mw_config(), std::move(router)};
		LocalTcpClient client{srv.port()};
		auto const request = std::format("HEAD {} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		auto const response = client.read_until_close();
		REQUIRE(response.find("\r\n\r\n") != std::string::npos);
		CHECK(response.ends_with("\r\n\r\n"));
	}
}

TEST_CASE(
	"HTTP compliance: chunk extensions accept permitted whitespace") {
	ensure_server();
	LocalTcpClient client{g_test_port};
	std::string_view const request =
		"POST /api/echo-body HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5 "
		"\t; foo=\"ok\"\r\nhello\r\n0 ; final=yes\r\n\r\n";
	REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
	auto const response = client.read_until_close();
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response.ends_with("\r\n\r\nhello"));
}

TEST_CASE(
	"HTTP compliance: SSE retains middleware response metadata") {
	conflux::http::Router router;
	router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
		auto response = next(req);
		response.status = 201;
		response.status_text = "Created";
		response.headers["Access-Control-Allow-Origin"] = "https://example.test";
		response.headers["X-Request-Id"] = "event-id";
		response.set_cookie("session", "events");
		return response;
	});
	router.get("/events", [](conflux::http::OwnedRequest const &) {
		auto channel = std::make_shared<conflux::http::SseChannel>();
		auto _ = channel->send("data: event\n\n");
		channel->close();
		return conflux::http::Response::sse(std::move(channel));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/events");
	CHECK(response.starts_with("HTTP/1.1 201 Created\r\n"));
	CHECK(response.find("Access-Control-Allow-Origin: https://example.test\r\n") != std::string::npos);
	CHECK(response.find("X-Request-Id: event-id\r\n") != std::string::npos);
	CHECK(response.find("Set-Cookie: session=events") != std::string::npos);
	CHECK(response.find("Transfer-Encoding: chunked\r\n") != std::string::npos);
	CHECK(response.find("Content-Length:") == std::string::npos);
}

TEST_CASE(
	"HTTP/1.0 validates supplied Host while allowing its omission") {
	conflux::http::Router router;
	router.get("/host", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const headers:
		 {"", "Host: localhost\r\n", "Host: first.example\r\nHost: second.example\r\n", "Host: bad host\r\n"}) {
		LocalTcpClient client{server.port()};
		auto const _ = client.send(std::format("GET /host HTTP/1.0\r\n{}Connection: close\r\n\r\n", headers));
		auto const response = client.read_one_response();
		bool const valid = headers.empty() || headers == "Host: localhost\r\n";
		CHECK(response.starts_with(valid ? "HTTP/1.0 200" : "HTTP/1.0 400"));
	}
}
TEST_CASE(
	"HTTP 205 suppresses content and preserves persistent response framing") {
	conflux::http::Router router;
	router.get("/reset", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("forbidden", 205);
	});
	router.get("/next", [](conflux::http::RequestView const &) { return conflux::http::Response::text("next"); });
	ScopedTestServer server{mw_config(), std::move(router)};
	LocalTcpClient client{server.port()};
	auto const _ = client.send(
		"GET /reset HTTP/1.1\r\nHost: localhost\r\n\r\nGET /next HTTP/1.1\r\nHost: localhost\r\nConnection: "
		"close\r\n\r\n");
	auto const wire = client.read_until_close();
	auto const headers_end = wire.find("\r\n\r\n");
	REQUIRE(headers_end != std::string::npos);
	auto const reset = std::string_view{wire}.substr(0, headers_end + 4);
	CHECK(reset.starts_with("HTTP/1.1 205"));
	CHECK(reset.find("Content-Length: 0\r\n") != std::string::npos);
	CHECK(reset.find("forbidden") == std::string::npos);
	auto const next = std::string_view{wire}.substr(headers_end + 4);
	CHECK(next.starts_with("HTTP/1.1 200"));
	CHECK(next.ends_with("next"));
}

TEST_CASE(
	"HTTP receive buffering remains bounded during an in-flight large response") {
	auto cfg = mw_config();
	cfg.max_body_size = 16;
	cfg.parser_limits.max_chunks = 1;
	cfg.parser_limits.max_header_block_size = 4096;
	cfg.parser_limits.max_request_line_size = 2048;
	conflux::http::Router router;
	router.get("/large", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::string(8 * 1024 * 1024, 'x'));
	});
	ScopedTestServer server{cfg, std::move(router)};
	LocalTcpClient client{server.port()};
	int const small_window = 1024;
	REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &small_window, sizeof(small_window)) == 0);
	REQUIRE(client.send("GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n") > 0);
	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	REQUIRE(client.send(std::string(65536, 'x')) > 0);
	auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
	while (server.metrics().rejections.body_too_large == 0 && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	CHECK(server.metrics().rejections.body_too_large == 1);
}

TEST_CASE(
	"HTTP stalled response sends close before drain") {
	auto cfg = mw_config();
	cfg.request_timeout_ms = 300;
	conflux::http::Router router;
	router.get("/large", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::string(8 * 1024 * 1024, 'x'));
	});
	ScopedTestServer server{cfg, std::move(router)};
	LocalTcpClient client{server.port()};
	int const small_window = 1024;
	REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &small_window, sizeof(small_window)) == 0);
	REQUIRE(client.send("GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n") > 0);
	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
	while (server.metrics().pressure.connections_closed_for_pressure == 0
		   && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	CHECK(server.metrics().pressure.connections_closed_for_pressure == 1);
	CHECK(http_get_on(server.port(), "/large", "Connection: close\r\n").starts_with("HTTP/1.1 200"));
}

TEST_CASE(
	"deferred responses retain middleware metadata and merge Vary dimensions") {
	conflux::http::Router router;
	router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
		auto response = next(req);
		response.headers["X-Middleware"] = "present";
		response.headers["Vary"] = "Origin";
		response.set_cookie("middleware", "yes");
		return response;
	});
	router.get("/async", [](conflux::http::OwnedRequest const &) -> conflux::work::root::Task<conflux::http::Response> {
		auto [task, source] = conflux::work::root::make_task_source<conflux::http::Response>();
		auto response = conflux::http::Response::text("async");
		response.headers["Vary"] = "Accept-Encoding";
		response.set_cookie("handler", "yes");
		auto const _ = source.try_set_value(conflux::work::root::Success<conflux::http::Response>{std::move(response)});
		return std::move(task);
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/async");
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response.ends_with("async"));
	CHECK(response.find("X-Middleware: present\r\n") != std::string::npos);
	CHECK(response.find("Vary: Accept-Encoding, Origin\r\n") != std::string::npos);
	CHECK(response.find("Set-Cookie: middleware=yes") != std::string::npos);
	CHECK(response.find("Set-Cookie: handler=yes") != std::string::npos);
}

TEST_CASE(
	"HTTP parameter admission rejects excessive query and form fields") {
	auto cfg = mw_config();
	cfg.parser_limits.max_parameter_fields = 4;
	std::atomic<int> calls{};
	conflux::http::Router router;
	auto handler = [&](conflux::http::RequestView const &req) {
		++calls;
		return conflux::http::Response::text(std::format("{}:{}", req.query.size(), req.form.size()));
	};
	router.get("/fields", handler);
	router.post("/fields", handler);
	ScopedTestServer server{cfg, std::move(router)};
	CHECK(http_get_on(server.port(), "/fields?a=1&b=2&c=3&d=4").ends_with("4:0"));
	CHECK(http_get_on(server.port(), "/fields?a&b&c&d&e").starts_with("HTTP/1.1 400"));
	for (auto const &body: {std::string{"a&b&c&d"}, std::string{"a&b&c&d&e"}, std::string(200000, '&') + "a&b&c&d&e"}) {
		LocalTcpClient client{server.port()};
		REQUIRE(
			client.send(
				std::format(
					"POST /fields HTTP/1.1\r\nHost: localhost\r\nContent-Type: "
					"application/x-www-form-urlencoded\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
					body.size(),
					body))
			> 0);
		auto const response = client.read_one_response();
		CHECK(response.starts_with(body == "a&b&c&d" ? "HTTP/1.1 200" : "HTTP/1.1 400"));
	}
	CHECK(calls == 2);
}

TEST_CASE(
	"deferred RequestView handlers retain middleware-owned request data") {
	conflux::work::WorkPool pool{{.threads = 1}};
	conflux::http::Router router;
	router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
		auto owned = req.to_owned();
		owned.headers["X-Transient"] = std::string(200, 't');
		return next(conflux::http::RequestView{owned});
	});
	router.get(
		"/view",
		[&](conflux::http::RequestView const &req) -> conflux::work::root::Task<conflux::http::Response> {
			auto const _ = co_await conflux::work::async_run_on(pool, [] {
				std::this_thread::sleep_for(std::chrono::milliseconds{25});
				return true;
			});
			co_return conflux::http::Response::text(std::string{req.headers["X-Transient"]});
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/view");
	CHECK(response.ends_with(std::string(200, 't')));
}

TEST_CASE(
	"HTTP buffered multipart admission rejects partial and oversized parts") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.post("/parts", [&](conflux::http::RequestView const &req) {
		++calls;
		return conflux::http::Response::text(std::string{req.form["first"]});
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const initial = std::string{"--b\r\nContent-Disposition: form-data; name=\"first\"\r\n\r\nvalid\r\n--b"};
	for (auto const &suffix:
		 {std::string{"--\r\n"},
		  std::string{},
		  std::string{"\r\nContent-Disposition: form-data; name=\"second\"\r\n"},
		  std::string{"\r\nContent-Disposition: form-data; name=\"second\"\r\n\r\nmissing-end"},
		  std::string{"\r\nX-Large: "} + std::string(17000, 'x') + "\r\n\r\nvalue\r\n--b--\r\n"}) {
		auto const body = initial + suffix;
		LocalTcpClient client{server.port()};
		REQUIRE(
			client.send(
				std::format(
					"POST /parts HTTP/1.1\r\nHost: localhost\r\nContent-Type: multipart/form-data; boundary=b\r\n"
					"Content-Length: {}\r\nConnection: close\r\n\r\n{}",
					body.size(),
					body))
			> 0);
		auto const response = client.read_one_response();
		CHECK(response.starts_with(suffix == "--\r\n" ? "HTTP/1.1 200" : "HTTP/1.1 400"));
	}
	CHECK(calls == 1);
}

TEST_CASE(
	"HTTP multipart: buffered and streaming metadata and padded delimiters agree") {
	conflux::http::Router router;
	router.post("/buffered", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.form["title"]});
	});
	router.add_upload_context_with_timeout(
		"POST",
		"/streaming",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::MultipartUpload upload{ctx.upload_body, req.header("content-type")};
			std::string text;
			while (true) {
				auto next = co_await upload.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				if (auto const *data = std::get_if<conflux::http::MultipartPartData>(&**next)) {
					text += data->text_view();
				}
			}
			co_return conflux::http::Response::text(text);
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const path: {"/buffered", "/streaming"}) {
		auto const valid =
			std::string{"--b \t\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nvalue\r\n--b-- \t\r\n"};
		auto response = http_post_on(server.port(), path, "multipart/form-data; boundary=b", valid);
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(response.ends_with("value"));
		for (std::string_view const headers:
			 {"Content-Type: text/plain",
			  "Content-Disposition: attachment; name=\"title\"",
			  "Content-Disposition: form-data; filename=\"x.txt\"",
			  "Content-Disposition: form-data; name=\"title\"\r\nContent-Disposition: form-data; name=\"other\"",
			  "Content-Disposition: form-data; name=\"title\"\r\nX-Part: bad\x01",
			  "Content-Disposition: form-data; name=\"title\"; name=\"other\"",
			  "Content-Disposition: form-data; name=\"unterminated"}) {
			auto const body = std::format("--b\r\n{}\r\n\r\nvalue\r\n--b--\r\n", headers);
			response = http_post_on(server.port(), path, "multipart/form-data; boundary=b", body);
			CHECK(response.starts_with("HTTP/1.1 400"));
		}
		auto const excessive = "--b"
							 + std::string(1025, ' ')
							 + "\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nvalue\r\n--b--\r\n";
		CHECK(http_post_on(server.port(), path, "multipart/form-data; boundary=b", excessive)
				  .starts_with("HTTP/1.1 400"));
	}
}

TEST_CASE(
	"HTTP multipart: buffered and streaming quoted-pairs and empty filenames agree") {
	conflux::http::Router router;
	router.post("/buffered", [](conflux::http::RequestView const &req) {
		std::string result;
		for (auto const &[name, value]: req.form) {
			result += std::format("T|{}|{}\n", name, value);
		}
		for (auto const &file: req.files) {
			auto copied_file = file;
			auto moved_file = std::move(copied_file);
			result += std::format(
				"F|{}|{}|{}|{}\n",
				moved_file.name,
				moved_file.filename,
				moved_file.content_type,
				moved_file.data);
		}
		return conflux::http::Response::text(std::move(result));
	});
	router.add_upload_context_with_timeout(
		"POST",
		"/streaming",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::MultipartUpload upload{ctx.upload_body, req.header("content-type")};
			std::string result;
			while (true) {
				auto next = co_await upload.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				if (auto const *begin = std::get_if<conflux::http::MultipartPartBegin>(&**next)) {
					if (begin->is_file()) {
						result += std::format("F|{}|{}|{}|", begin->name, begin->filename, begin->content_type);
					} else {
						result += std::format("T|{}|", begin->name);
					}
				} else if (auto const *data = std::get_if<conflux::http::MultipartPartData>(&**next)) {
					result += data->text_view();
				} else {
					result += '\n';
				}
			}
			co_return conflux::http::Response::text(std::move(result));
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	std::string const body =
		"--quoted-boundary\r\n"
		"Content-Disposition: form-data; name=\"fi\\eld\"\r\n\r\nvalue\r\n"
		"--quoted-boundary\r\n"
		"Content-Disposition: form-data; name=\"up\\\"load\\\\slot\"; filename=\"a\\;\\\"\\\\b.txt\"\r\n"
		"Content-Type: text/plain\r\n\r\npayload\r\n"
		"--quoted-boundary\r\n"
		"Content-Disposition: form-data; name=\"empty\"; filename=\"\"\r\n\r\nempty-file\r\n"
		"--quoted-boundary--\r\n";
	std::string_view const expected =
		"T|field|value\nF|up\"load\\slot|a;\"\\b.txt|text/plain|payload\nF|empty||text/plain|empty-file\n";
	for (std::string_view const path: {"/buffered", "/streaming"}) {
		auto response = http_post_on(server.port(), path, R"(multipart/form-data; boundary="quoted\-boundary")", body);
		REQUIRE(response.starts_with("HTTP/1.1 200"));
		CHECK(response.ends_with(expected));
	}
}

TEST_CASE(
	"HTTP fragmented buffered bodies preserve framing and pipelined requests") {
	conflux::http::Router router;
	router.post("/echo", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(
			std::format("{}|{}|{}", request.header("x-marker"), request.query["q"], request.body));
	});
	router.get("/next", [](conflux::http::RequestView const &) { return conflux::http::Response::text("next"); });
	ScopedTestServer server{mw_config(), std::move(router)};
	for (bool const chunked: {false, true}) {
		LocalTcpClient client{server.port()};
		std::string headers =
			"POST /echo?q=one HTTP/1.1\r\nHost: localhost\r\nX-Marker: validated\r\nExpect: 100-continue\r\n";
		for (unsigned i = 0; i < 40; ++i) {
			headers += std::format("X-Extra-{}: {}\r\n", i, std::string(128, 'h'));
		}
		headers += chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Content-Length: 1024\r\n\r\n";
		REQUIRE(client.send(headers) > 0);
		REQUIRE(client.read_headers().starts_with("HTTP/1.1 100"));
		for (unsigned i = 0; i < 128; ++i) {
			REQUIRE(client.send(chunked ? "8\r\nxxxxxxxx\r\n" : "xxxxxxxx") > 0);
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
		if (chunked) {
			REQUIRE(client.send("0\r\nX-Trailer: ignored\r\n\r\n") > 0);
		}
		REQUIRE(client.send("GET /next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") > 0);
		auto const received = read_until_close_with_state(client.fd());
		REQUIRE(received.closed());
		auto const first_header_end = received.bytes.find("\r\n\r\n");
		REQUIRE(first_header_end != std::string::npos);
		auto const expected_body = "validated|one|" + std::string(1024, 'x');
		REQUIRE(received.bytes.size() >= first_header_end + 4 + expected_body.size());
		CHECK(received.bytes.starts_with("HTTP/1.1 200"));
		CHECK(received.bytes.substr(first_header_end + 4, expected_body.size()) == expected_body);
		auto const second = std::string_view{received.bytes}.substr(first_header_end + 4 + expected_body.size());
		CHECK(second.starts_with("HTTP/1.1 200"));
		CHECK(second.ends_with("\r\n\r\nnext"));
	}
}

TEST_CASE(
	"HTTP fragmented headers preserve syntax and reset before pipelined requests") {
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(
			std::format("{}|{}|{}", request.query["q"], request.header("x-marker"), request.headers.count("x-repeat")));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	LocalTcpClient client{server.port()};
	std::string request =
		"GET /headers?q=first HTTP/1.1\r\nHost: localhost\r\nX-Marker: retained\r\nX-Repeat: one\r\nX-Repeat: two\r\n";
	for (unsigned index = 0; index < 16; ++index) {
		request += std::format("X-Large-{}: {}\r\n", index, std::string(96, 'h'));
	}
	request += "\r\n";
	for (std::size_t offset = 0; offset < request.size(); offset += 7) {
		auto const fragment = std::string_view{request}.substr(offset, 7);
		REQUIRE(client.send(fragment) == static_cast<ssize_t>(fragment.size()));
		std::this_thread::sleep_for(std::chrono::microseconds{100});
	}
	REQUIRE(
		client.send("GET /headers?q=second HTTP/1.1\r\nHost: localhost\r\nX-Marker: next\r\nConnection: close\r\n\r\n")
		> 0);
	CHECK(client.read_one_response().ends_with("first|retained|2"));
	CHECK(client.read_one_response().ends_with("second|next|0"));
}

TEST_CASE(
	"HTTP exact header limits allow delimiters split before LF") {
	auto config = mw_config();
	config.parser_limits.max_request_line_size = 14;
	config.parser_limits.max_header_line_size = 7;
	config.parser_limits.max_header_block_size = 7;
	conflux::http::Router router;
	router.get("/", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
	ScopedTestServer server{config, std::move(router)};
	LocalTcpClient client{server.port()};
	for (std::string_view fragment: {"GET / HTTP/1.1\r", "\nHost: x\r", "\n\r", "\n"}) {
		REQUIRE(client.send(fragment) == static_cast<ssize_t>(fragment.size()));
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	auto const response = client.read_one_response();
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response.ends_with("ok"));
}

TEST_CASE(
	"HTTP exact chunk extension and trailer limits survive split delimiters") {
	conflux::http::Router router;
	router.post("/buffered", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(std::string{request.body});
	});
	router.add_upload_context_with_timeout(
		"POST",
		"/streaming",
		nullptr,
		[](conflux::http::RequestView,
		   conflux::http::RequestContext const &context) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody upload{context.upload_body};
			std::string payload;
			while (true) {
				auto chunk = co_await upload.read();
				if (!chunk) {
					co_return conflux::http::upload_error_response(chunk.error());
				}
				if (!*chunk) {
					break;
				}
				payload += (*chunk)->text_view();
			}
			co_return conflux::http::Response::text(std::move(payload));
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const size_line = "1;x=" + std::string(conflux::http::kMaxChunkSizeLineBytes - 4, 'a');
	auto const trailer = "X-Trailer: " + std::string(conflux::http::kMaxChunkTrailerBytes - 2 - 11, 't');
	for (std::string_view path: {"/buffered", "/streaming"}) {
		LocalTcpClient client{server.port()};
		REQUIRE(
			client.send(
				std::format(
					"POST {} HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n",
					path))
			> 0);
		REQUIRE(client.send(size_line + "\r") > 0);
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
		REQUIRE(client.send("\na\r\n0\r\n" + trailer + "\r") > 0);
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
		REQUIRE(client.send("\n\r\n") > 0);
		auto const response = client.read_one_response();
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(response.ends_with("a"));
	}
}

TEST_CASE(
	"multipart boundary grammar and length agree for buffered and streaming uploads") {
	auto app = conflux::http::App::default_server();
	app.post("/buffered", [](conflux::http::RequestView const &) { return conflux::http::Response::text("accepted"); });
	app.post("/streaming", [](conflux::http::MultipartUpload upload) -> conflux::work::Task<conflux::http::Response> {
		for (;;) {
			auto next = co_await upload.read();
			if (!next) {
				co_return conflux::http::upload_error_response(next.error());
			}
			if (!*next) {
				break;
			}
		}
		co_return conflux::http::Response::text("accepted");
	});
	ScopedTestServer server{mw_config(), std::move(conflux::http::router(app))};
	for (auto const &boundary:
		 {std::string(70, 'b'), std::string(71, 'b'), std::string{"bad[boundary"}, std::string{"trailing "}}) {
		auto const body =
			"--" + boundary + "\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nx\r\n--" + boundary + "--\r\n";
		for (std::string_view path: {"/buffered", "/streaming"}) {
			auto const response =
				http_post_on(server.port(), path, "multipart/form-data; boundary=\"" + boundary + "\"", body);
			CHECK(response.starts_with(boundary.size() == 70 ? "HTTP/1.1 200" : "HTTP/1.1 400"));
		}
	}
}

TEST_CASE(
	"HTTP/1.0 chunked requests close after rejection for buffered and upload routes") {
	auto app = conflux::http::App::default_server();
	app.post("/buffered", [](conflux::http::RequestView const &) { return conflux::http::Response::text("accepted"); });
	app.post("/upload", [](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
		auto const result = co_await body.discard();
		co_return result ? conflux::http::Response::text("accepted") :
						   conflux::http::upload_error_response(result.error());
	});
	ScopedTestServer server{mw_config(), std::move(conflux::http::router(app))};
	for (std::string_view path: {"/buffered", "/upload"}) {
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{1});
		auto const request = std::format(
			"POST {} HTTP/1.0\r\nHost: localhost\r\nConnection: keep-alive\r\nTransfer-Encoding: "
			"chunked\r\n\r\n1\r\nx\r\n0\r\n\r\n",
			path);
		REQUIRE(client.send(request) > 0);
		auto const response = read_until_close_with_state(client.fd());
		CHECK(response.closed());
		CHECK(response.bytes.starts_with("HTTP/1.0 400"));
		CHECK(extract_header(response.bytes, "Connection") == "close");
	}
}

TEST_CASE(
	"HTTPS redirect matches configured authorities and preserves HEAD and targets") {
	struct AuthorityCase {
		std::string_view allowed;
		std::string_view requested;
		std::string_view destination;
	};
	for (auto const &item: std::array{
			 AuthorityCase{     "example.com", "EXAMPLE.COM:8080",      "example.com"},
			 AuthorityCase{"example.com:8080", "EXAMPLE.COM:8080", "example.com:8080"},
			 AuthorityCase{"example.com:8080", "example.com:8081",                 {}},
			 AuthorityCase{"example.com:8080",      "example.com",                 {}},
			 AuthorityCase{           "[::1]",       "[::1]:8080",            "[::1]"},
			 AuthorityCase{      "[::1]:8080",       "[::1]:8080",       "[::1]:8080"},
			 AuthorityCase{      "[::1]:8080",       "[::1]:8081",                 {}},
			 AuthorityCase{      "[::1]:8080",            "[::1]",                 {}},
			 AuthorityCase{             "::1",       "[::1]:8080",            "[::1]"},
			 AuthorityCase{             "::1",       "[::2]:8080",                 {}}
    }) {
		INFO(item.allowed);
		INFO(item.requested);
		auto cfg = mw_config();
		configure_test_tls(cfg);
		cfg.http_redirect_to_https = true;
		cfg.https_redirect_hosts = {std::string{item.allowed}};
		conflux::http::Router router;
		ScopedTestServer server{cfg, std::move(router)};
		for (std::string_view const method: {"GET", "HEAD"}) {
			for (bool const absolute: {false, true}) {
				constexpr std::string_view suffix = "/prefix/path%2Fpart?q=a%2Fb&empty=";
				auto const target = absolute ? std::format("http://{}{}", item.requested, suffix) : std::string{suffix};
				LocalTcpClient client{server.port()};
				auto const request = std::format(
					"{} {} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n",
					method,
					target,
					absolute ? "ignored.test" : item.requested);
				REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
				auto const response = client.read_until_close();
				if (item.destination.empty()) {
					CHECK(response.starts_with("HTTP/1.1 400 Bad Request\r\n"));
					CHECK(response.find("\r\nLocation:") == std::string::npos);
				} else {
					CHECK(response.starts_with("HTTP/1.1 308 Permanent Redirect\r\n"));
					CHECK(
						response.find(std::format("\r\nLocation: https://{}{}\r\n", item.destination, suffix))
						!= std::string::npos);
				}
				if (method == "HEAD") {
					CHECK(response.ends_with("\r\n\r\n"));
				}
			}
		}
	}
}

TEST_CASE(
	"HTTP/1 suppresses Proxy-Connection response fields") {
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("retained body");
		response.headers.append("Proxy-Connection", "keep-alive");
		response.headers.append("pRoXy-CoNnEcTiOn", "close");
		response.headers["X-End"] = "retained";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/headers");
	CHECK(response.starts_with("HTTP/1.1 200 OK\r\n"));
	CHECK(response.ends_with("\r\n\r\nretained body"));
	CHECK(response.find("\r\nX-End: retained\r\n") != std::string::npos);
	CHECK(conflux::http::ascii_lower(response).find("\r\nproxy-connection:") == std::string::npos);
}

TEST_CASE(
	"streaming HEAD timeout and upload failures retain bodyless response framing") {
	struct FailureCase {
		std::string_view framing;
		std::string_view bytes;
		int status;
	};
	for (auto const &failure: std::array{
			 FailureCase{         "Content-Length: 4",                       "a", 408},
			 FailureCase{"Transfer-Encoding: chunked",             "not-hex\r\n", 400},
			 FailureCase{"Transfer-Encoding: chunked", "5\r\nabcde\r\n0\r\n\r\n", 413}
    }) {
		CAPTURE(failure.status);
		auto config = mw_config();
		config.max_body_size = 4;
		config.request_timeout_ms = 100;
		conflux::http::Router router;
		auto handler =
			[](conflux::http::RequestView,
			   conflux::http::RequestContext const &context) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody body{context.upload_body};
			auto result = co_await body.discard();
			co_return result ? conflux::http::Response::text("unexpected payload") :
							   conflux::http::upload_error_response(result.error());
		};
		router.add_upload_context_with_timeout("HEAD", "/upload", nullptr, handler);
		router.add_upload_context_with_timeout("GET", "/upload", nullptr, handler);
		ScopedTestServer server{config, std::move(router)};
		LocalTcpClient client{server.port()};
		auto const request = std::format(
			"HEAD /upload HTTP/1.1\r\nHost: localhost\r\n{}\r\nConnection: close\r\n\r\n{}",
			failure.framing,
			failure.bytes);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		auto const response = client.read_until_close();
		CHECK(response.starts_with(std::format("HTTP/1.1 {} ", failure.status)));
		CHECK(response.ends_with("\r\n\r\n"));
		if (failure.status == 408) {
			LocalTcpClient getter{server.port()};
			REQUIRE(
				getter.send(
					"GET /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nConnection: close\r\n\r\na")
				> 0);
			auto const timeout = getter.read_until_close();
			CHECK(timeout.starts_with("HTTP/1.1 408 "));
			CHECK(timeout.find("body_timeout") != std::string::npos);
		}
	}
}

TEST_CASE(
	"HTTP/1 receive EOF preserves deferred responses and buffered pipelines") {
	for (bool const chunked: {false, true}) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		conflux::http::Router router;
		router.post("/first", [pending](conflux::http::OwnedRequest const &request) {
			if (request.body != "first") {
				return conflux::http::Response::bad_request("incorrect request body");
			}
			return conflux::http::Response::deferred(pending);
		});
		router.get("/second", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("second");
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		LocalTcpClient client{server.port()};
		timeval const timeout{.tv_sec = 3, .tv_usec = 0};
		REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
		auto const request =
			std::string{"POST /first HTTP/1.1\r\nHost: localhost\r\n"}
			+ (chunked ? "Transfer-Encoding: chunked\r\n\r\n5\r\nfirst\r\n0\r\n\r\n" : "Content-Length: 5\r\n\r\nfirst")
			+ "GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n";
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
		std::jthread complete{[pending] {
			std::this_thread::sleep_for(std::chrono::milliseconds{100});
			pending->complete(conflux::http::Response::text("first"));
		}};
		auto const response = read_until_close_with_state(client.fd());
		CHECK(response.end == SocketReadEnd::eof);
		REQUIRE(response.bytes.starts_with("HTTP/1.1 200 "));
		CHECK(response.bytes.find("\r\n\r\nfirstHTTP/1.1 200 ") != std::string::npos);
		CHECK(response.bytes.ends_with("\r\n\r\nsecond"));
		auto const second = response.bytes.find("HTTP/1.1 200 ", 1);
		REQUIRE(second != std::string::npos);
		CHECK(response.bytes.find("HTTP/1.1 200 ", second + 1) == std::string::npos);
	}
}

TEST_CASE(
	"HTTP/1 receive EOF preserves deferred deadlines and HEAD framing") {
	for (std::string_view const method: {"GET", "HEAD"}) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		conflux::http::Router router;
		router.add(method, "/pending", [pending](conflux::http::OwnedRequest const &) {
			pending->set_deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds{100});
			return conflux::http::Response::deferred(pending);
		});
		auto config = mw_config();
		config.request_timeout_ms = 0;
		ScopedTestServer server{config, std::move(router)};
		LocalTcpClient client{server.port()};
		timeval const timeout{.tv_sec = 3, .tv_usec = 0};
		REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
		auto const request = std::format("{} /pending HTTP/1.1\r\nHost: localhost\r\n\r\n", method);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
		auto const response = read_until_close_with_state(client.fd());
		CHECK(response.end == SocketReadEnd::eof);
		REQUIRE(response.bytes.starts_with("HTTP/1.1 504 "));
		if (method == "HEAD") {
			CHECK(response.bytes.ends_with("\r\n\r\n"));
		} else {
			CHECK_FALSE(response.bytes.ends_with("\r\n\r\n"));
		}
	}
}

TEST_CASE(
	"HTTP/1 receive EOF does not complete partial headers or request bodies") {
	for (bool const pipeline: {false, true}) {
		for (bool const partial_header: {false, true}) {
			auto calls = std::make_shared<std::atomic<unsigned>>(0);
			conflux::http::Router router;
			router.get("/first", [](conflux::http::OwnedRequest const &) {
				return conflux::http::Response::text("first");
			});
			router.post("/partial", [calls](conflux::http::OwnedRequest const &) {
				calls->fetch_add(1);
				return conflux::http::Response::text("unexpected");
			});
			ScopedTestServer server{mw_config(), std::move(router)};
			LocalTcpClient client{server.port()};
			timeval const timeout{.tv_sec = 3, .tv_usec = 0};
			REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
			auto const request =
				std::string{pipeline ? "GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n" : ""}
				+ (partial_header ? "POST /partial HTTP/1.1\r\nHost:" :
									"POST /partial HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nabc");
			REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
			REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
			auto const response = read_until_close_with_state(client.fd());
			CHECK(response.end == SocketReadEnd::eof);
			CHECK(calls->load() == 0);
			if (pipeline) {
				CHECK(response.bytes.starts_with("HTTP/1.1 200 "));
				CHECK(response.bytes.ends_with("\r\n\r\nfirst"));
			} else {
				CHECK(response.bytes.empty());
			}
		}
	}
}

TEST_CASE(
	"HTTP/1 receive EOF distinguishes complete and incomplete streaming uploads") {
	for (bool const complete_body: {false, true}) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		conflux::http::Router router;
		router.add_upload_context_with_timeout(
			"POST",
			"/upload",
			nullptr,
			[pending](conflux::http::RequestView, conflux::http::RequestContext const &context)
				-> conflux::work::Task<conflux::http::Response> {
				conflux::http::UploadBody upload{context.upload_body};
				for (;;) {
					auto chunk = co_await upload.read();
					if (!chunk) {
						co_return conflux::http::upload_error_response(chunk.error());
					}
					if (!*chunk) {
						break;
					}
				}
				co_return conflux::http::Response::deferred(pending);
			});
		ScopedTestServer server{mw_config(), std::move(router)};
		LocalTcpClient client{server.port()};
		timeval const timeout{.tv_sec = 3, .tv_usec = 0};
		REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
		auto const request = std::string{"POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n"}
						   + (complete_body ? "first" : "fir");
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
		std::jthread complete{[pending] {
			std::this_thread::sleep_for(std::chrono::milliseconds{100});
			pending->complete(conflux::http::Response::text("uploaded"));
		}};
		auto const response = read_until_close_with_state(client.fd());
		CHECK(response.closed());
		if (complete_body) {
			CHECK(response.bytes.starts_with("HTTP/1.1 200 "));
			CHECK(response.bytes.ends_with("\r\n\r\nuploaded"));
		} else {
			CHECK(response.bytes.find("HTTP/1.1 200 ") == std::string::npos);
		}
	}
}

TEST_CASE(
	"HTTP detached buffered requests preserve minimal and absolute-form targets") {
	conflux::http::Router router;
	router.get("/", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(
			std::format(
				"{}|{}|{}|{}|{}",
				request.method,
				request.path,
				request.version,
				request.header("host"),
				request.query["q"]));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	{
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{5});
		REQUIRE(client.send("GET / HTTP/1.0\r\n\r\n") > 0);
		CHECK(client.read_until_close().ends_with("GET|/|HTTP/1.0||"));
	}
	{
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{5});
		REQUIRE(
			client.send("GET http://api.example?q=a%20b HTTP/1.1\r\nHost: ignored.example\r\nConnection: close\r\n\r\n")
			> 0);
		CHECK(client.read_until_close().ends_with("GET|/|HTTP/1.1|api.example|a b"));
	}
}

TEST_CASE(
	"HTTP deferred buffered responses retain borrowed body and multipart spans before pipeline advancement") {
	struct Pending {
		std::mutex mutex;
		std::condition_variable changed;
		std::optional<conflux::http::RequestView> request;
		std::shared_ptr<conflux::http::DeferredResponse> response;
	};
	auto pending = std::make_shared<Pending>();
	conflux::http::Router router;
	router.post("/inspect", [pending](conflux::http::RequestView const &request) {
		auto response = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{5});
		{
			std::scoped_lock const lock{pending->mutex};
			pending->request = request;
			pending->response = response;
		}
		pending->changed.notify_one();
		return conflux::http::Response::deferred(std::move(response));
	});
	router.get("/barrier", [pending](conflux::http::RequestView const &) {
		std::scoped_lock const lock{pending->mutex};
		return conflux::http::Response::text("barrier");
	});
	router.get("/after", [](conflux::http::RequestView const &) { return conflux::http::Response::text("after"); });
	auto config = mw_config();
	config.rings = 1;
	ScopedTestServer server{config, std::move(router)};
	for (bool const chunked: {false, true}) {
		for (unsigned kind = 0; kind < 4; ++kind) {
			std::string body;
			std::string content_type = "text/plain";
			std::string form_value;
			std::string file_data;
			if (kind < 2) {
				body = kind == 0 ? "abc" : std::string(4096, 'x');
			} else if (kind == 2) {
				body = "field=one%20two";
				content_type = "application/x-www-form-urlencoded";
				form_value = "one two";
			} else {
				file_data = std::string(4096, 'f');
				body =
					"--b\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nvalue\r\n"
					"--b\r\nContent-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\n"
					"Content-Type: text/plain\r\n\r\n"
					+ file_data
					+ "\r\n--b--\r\n";
				content_type = "multipart/form-data; boundary=b";
				form_value = "value";
			}
			{
				std::scoped_lock const lock{pending->mutex};
				pending->request.reset();
				pending->response.reset();
			}
			LocalTcpClient client{server.port()};
			client.set_recv_timeout(std::chrono::seconds{5});
			auto wire = std::format(
				"POST http://api.example/inspect?q=a%20b HTTP/1.1\r\nHost: ignored.example\r\n"
				"X-Marker: retained\r\nCookie: session=cookie-value\r\nContent-Type: {}\r\n",
				content_type);
			wire +=
				chunked ? "Transfer-Encoding: chunked\r\n\r\n" : std::format("Content-Length: {}\r\n\r\n", body.size());
			wire += chunked ? std::format("{:x}\r\n{}\r\n0\r\nX-Trailer: ignored\r\n\r\n", body.size(), body) : body;
			wire += "GET /after HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
			REQUIRE(client.send(wire) == static_cast<ssize_t>(wire.size()));
			{
				std::unique_lock lock{pending->mutex};
				REQUIRE(pending->changed.wait_for(lock, std::chrono::seconds{5}, [&] {
					return pending->response != nullptr;
				}));
			}
			CHECK(http_get_on(server.port(), "/barrier").ends_with("barrier"));
			std::shared_ptr<conflux::http::DeferredResponse> deferred;
			std::string observed;
			{
				std::scoped_lock const lock{pending->mutex};
				auto const &request = *pending->request;
				observed = std::format(
					"{}|{}|{}|{}|{}|{}|{}|{}|",
					request.method,
					request.path,
					request.version,
					request.header("host"),
					request.header("x-marker"),
					request.query["q"],
					request.cookies["session"],
					request.form["field"]);
				if (!request.files.empty()) {
					auto const &file = request.files.front();
					observed += std::format("{}|{}|{}|", file.name, file.filename, file.data);
				}
				observed += request.body;
				deferred = pending->response;
			}
			auto expected = std::format("POST|/inspect|HTTP/1.1|api.example|retained|a b|cookie-value|{}|", form_value);
			if (kind == 3) {
				expected += "upload|a.txt|" + file_data + "|";
			}
			expected += body;
			deferred->complete(conflux::http::Response::text(std::move(observed)));
			auto const responses = client.read_until_close();
			auto const header_end = responses.find("\r\n\r\n");
			REQUIRE(header_end != std::string::npos);
			REQUIRE(responses.size() >= header_end + 4 + expected.size());
			CHECK(responses.substr(header_end + 4, expected.size()) == expected);
			auto const second = std::string_view{responses}.substr(header_end + 4 + expected.size());
			CHECK(second.starts_with("HTTP/1.1 200"));
			CHECK(second.ends_with("after"));
		}
	}
}

TEST_CASE(
	"HTTP nested deferred transformations preserve intermediate metadata and outer overrides once") {
	conflux::http::Router router;
	router.get("/nested", [](conflux::http::RequestView const &request) {
		auto ready = conflux::http::Response::text("terminal-body");
		ready.headers = {
			{"vArY", "Accept-Encoding, accept-encoding"},
			{"VARY", "Accept-Language, ACCEPT-ENCODING"}
        };
		if (request.query["wildcard"] == "terminal") {
			ready.headers.append("vary", "*");
		}
		ready.headers["X-Middle-Override"] = "terminal";
		ready.headers["X-Outer-Override"] = "terminal";
		ready.headers["Location"] = "/terminal";
		ready.set_cookie("terminal", "value");
		auto inner = std::make_shared<conflux::http::DeferredResponse>();
		inner->complete(std::move(ready));
		auto intermediate = conflux::http::Response::deferred(std::move(inner));
		intermediate.headers.append("vArY", "Origin, origin");
		intermediate.headers.append("VARY", "Accept-Language, ACCEPT-ENCODING");
		if (request.query["wildcard"] == "middle") {
			intermediate.headers.append("vary", "*");
		}
		intermediate.headers["x-MIDDLE-override"] = "middle";
		intermediate.headers["x-OUTER-override"] = "middle";
		intermediate.headers["lOcAtIoN"] = "/middle";
		intermediate.set_cookie("middle", "value");
		auto outer = std::make_shared<conflux::http::DeferredResponse>();
		outer->complete(std::move(intermediate));
		auto envelope = conflux::http::Response::deferred(std::move(outer));
		envelope.headers.append("VaRy", "User-Agent, ORIGIN");
		envelope.headers.append("vary", "accept-language, User-Agent");
		if (request.query["wildcard"] == "outer") {
			envelope.headers.append("vary", "*");
		}
		envelope.headers["X-Outer-Override"] = "outer";
		envelope.set_cookie("outer", "value");
		if (request.query["transform"] != "yes") {
			return envelope;
		}
		return conflux::http::DeferredResponse::transform(std::move(envelope), [](conflux::http::Response response) {
			response.set_text_body(
				std::format(
					"{}|{}|{}|{}",
					response.headers.header_value("X-Middle-Override"),
					response.headers.header_value("X-Outer-Override"),
					response.headers.header_value("Location"),
					response.set_cookies.size()));
			return response;
		});
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	for (bool const transformed: {false, true}) {
		CAPTURE(transformed);
		auto const response = http_get_on(server.port(), transformed ? "/nested?transform=yes" : "/nested");
		REQUIRE(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(response, "Vary") == "Accept-Encoding, Accept-Language, Origin, User-Agent");
		auto const vary_count = std::ranges::count_if(
			std::string_view{response}.substr(0, response.find("\r\n\r\n"))
				| std::views::split(std::string_view{"\r\n"}),
			[](auto const &line) {
				auto const field = std::string_view{line.begin(), line.end()};
				return conflux::http::ascii_iequals(field.substr(0, field.find(':')), "Vary");
			});
		CHECK(vary_count == 1);
		CHECK(response.find("x-MIDDLE-override: middle\r\n") != std::string::npos);
		CHECK(response.find("X-Outer-Override: outer\r\n") != std::string::npos);
		CHECK(response.find("lOcAtIoN: /middle\r\n") != std::string::npos);
		for (std::string_view const name: {"terminal", "middle", "outer"}) {
			auto const field = std::format("Set-Cookie: {}=value", name);
			auto const first = response.find(field);
			REQUIRE(first != std::string::npos);
			CHECK(response.find(field, first + field.size()) == std::string::npos);
		}
		CHECK(response.ends_with(transformed ? "middle|outer|/middle|3" : "terminal-body"));
		for (std::string_view const wildcard: {"terminal", "middle", "outer"}) {
			CAPTURE(wildcard);
			auto const wildcard_response = http_get_on(
				server.port(),
				std::format("/nested?transform={}&wildcard={}", transformed ? "yes" : "no", wildcard));
			REQUIRE(wildcard_response.starts_with("HTTP/1.1 200"));
			CHECK(extract_header(wildcard_response, "Vary") == "*");
		}
	}
}

TEST_CASE(
	"HTTP/1 responses use each request version for immediate deferred and error results",
	"[http1][review-regression]") {
	conflux::http::Router router;
	router.get("/ordinary", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("ordinary");
	});
	router.get("/deferred", [](conflux::http::RequestView const &) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		pending->complete(conflux::http::Response::text("deferred"));
		return conflux::http::Response::deferred(std::move(pending));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const path: {"/ordinary", "/deferred", "/missing"}) {
		for (bool const persistent: {false, true}) {
			CAPTURE(path, persistent);
			LocalTcpClient client{server.port()};
			client.set_recv_timeout(std::chrono::seconds{2});
			auto request =
				std::format("GET {} HTTP/1.0\r\n{}\r\n", path, persistent ? "Connection: keep-alive\r\n" : "");
			if (persistent) {
				request += "GET /ordinary HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
			}
			REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
			auto const received = read_until_close_with_state(client.fd());
			REQUIRE(received.closed());
			CHECK(received.bytes.starts_with(path == "/missing" ? "HTTP/1.0 404" : "HTTP/1.0 200"));
			if (persistent) {
				CHECK(received.bytes.find("HTTP/1.1 200") != std::string::npos);
				CHECK(received.bytes.ends_with("ordinary"));
			}
		}
	}
}

TEST_CASE(
	"HTTP/1 parser errors and header timeouts use the current request version",
	"[http1][review-regression]") {
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("pong"); });
	auto config = mw_config();
	config.request_timeout_ms = 100;
	ScopedTestServer server{config, std::move(router)};
	for (std::string_view const version: {"HTTP/1.0", "HTTP/1.1"}) {
		for (bool const prior: {false, true}) {
			for (bool const timeout: {false, true}) {
				CAPTURE(version, prior, timeout);
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{3});
				if (prior) {
					auto const preceding = version == "HTTP/1.0" ? "HTTP/1.1" : "HTTP/1.0";
					auto const request =
						std::format("GET /ping {}\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n", preceding);
					REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
					REQUIRE(client.read_one_response().starts_with(std::format("{} 200", preceding)));
				}
				auto const request = std::format(
					"GET /ping {}\r\n{}",
					version,
					timeout ? "Host: localhost\r\n" : "Bad Header: value\r\n\r\n");
				REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
				auto const received = read_until_close_with_state(client.fd());
				REQUIRE(received.closed());
				CHECK(received.bytes.starts_with(std::format("{} {}", version, timeout ? 408 : 400)));
			}
		}
	}
}
