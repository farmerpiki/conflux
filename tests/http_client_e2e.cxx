#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.net.config;
import conflux.net.client_wire;
import conflux.net.http.client;
import conflux.net.router;
import conflux.tests.support;

using namespace conflux::tests;
namespace chttp = conflux::http;
using conflux::http::HttpClient;
using conflux::http::HttpClientOptions;
using conflux::http::HttpErrorKind;
using conflux::http::HttpTimeouts;

namespace {

std::uint16_t g_client_port = 0;
std::uint16_t g_redirect_source_port = 0;
std::uint16_t g_redirect_target_port = 0;

void ensure_client_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router router;
		router.get("/api/ping", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"status":"ok"})");
		});
		router.get("/api/echo-header", [](conflux::http::OwnedRequest const &req) {
			auto v = req.headers["x-test-header"];
			if (v.empty()) {
				return conflux::http::Response::not_found("x-test-header");
			}
			return conflux::http::Response::text(std::string{v});
		});
		router.post("/api/echo-json", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(req.body);
		});
		router.get("/api/with-header", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("ok");
			r.headers["X-Custom"] = "hello";
			r.headers["X-Another"] = "world";
			return r;
		});
		router.get("/api/large", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text(std::string(128, 'x'));
		});
		router.put("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"PUT","id":"{}"}})", req.params["id"]));
		});
		router.patch("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"PATCH","id":"{}"}})", req.params["id"]));
		});
		router.del("/api/resource/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"method":"DELETE","id":"{}"}})", req.params["id"]));
		});
		g_client_port = test_servers().start(cfg, std::move(router));
	});
}

void ensure_redirect_servers() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();

		auto echo_redirect = [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(
				std::format(
					"method={}\nbody={}\ncontent-type={}",
					req.method,
					req.body,
					std::string{req.headers["content-type"]}));
		};

		conflux::http::Router target;
		target.get("/echo-headers", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(
				std::format(
					"auth={}\ncookie={}\nproxy-authorization={}\nx-api-key={}\nx-api-token={}\n"
					"x-tenant-token={}\nhost={}",
					std::string{req.headers["authorization"]},
					std::string{req.headers["cookie"]},
					std::string{req.headers["proxy-authorization"]},
					std::string{req.headers["x-api-key"]},
					std::string{req.headers["x-api-token"]},
					std::string{req.headers["x-tenant-token"]},
					std::string{req.headers["host"]}));
		});
		target.post("/echo-redirect", echo_redirect);
		g_redirect_target_port = test_servers().start(cfg, std::move(target));

		conflux::http::Router source;
		source.get("/echo-headers", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(
				std::format(
					"auth={}\ncookie={}\nproxy-authorization={}\nx-api-token={}\nhost={}",
					std::string{req.headers["authorization"]},
					std::string{req.headers["cookie"]},
					std::string{req.headers["proxy-authorization"]},
					std::string{req.headers["x-api-token"]},
					std::string{req.headers["host"]}));
		});
		source.get("/echo-redirect", echo_redirect);
		source.post("/echo-redirect", echo_redirect);
		source.get("/same", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/echo-headers");
		});
		source.get("/cross", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect(
				std::format("http://127.0.0.1:{}/echo-headers", g_redirect_target_port));
		});
		source.post("/see-other", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/echo-redirect", 303);
		});
		source.post("/temporary", [](conflux::http::OwnedRequest const &req) {
			if (req.body != "payload") {
				return conflux::http::Response::bad_request("missing redirect source body");
			}
			return conflux::http::Response::redirect(
				std::format("http://127.0.0.1:{}/echo-redirect", g_redirect_target_port),
				307);
		});
		source.get("/loop", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/loop");
		});
		g_redirect_source_port = test_servers().start(cfg, std::move(source));
	});
}

chttp::ClientResult blocking_raw_response(
	std::string response) {
	int const listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (listener < 0) {
		throw std::system_error{errno, std::system_category(), "socket"};
	}
	int yes = 1;
	::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
		throw std::system_error{errno, std::system_category(), "bind"};
	}
	socklen_t address_size = sizeof(address);
	::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &address_size);
	::listen(listener, 1);
	auto server = std::thread([listener, response = std::move(response)] {
		int const client = ::accept(listener, nullptr, nullptr);
		if (client < 0) {
			return;
		}
		std::array<char, 4096> request{};
		(void)::recv(client, request.data(), request.size(), 0);
		(void)::send(client, response.data(), response.size(), MSG_NOSIGNAL);
		::close(client);
	});
	auto result = HttpClient{}.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", ntohs(address.sin_port))));
	server.join();
	::close(listener);
	return result;
}

} // namespace

TEST_CASE(
	"http client: GET /api/ping returns parsed response") {
	ensure_client_server();
	auto response = HttpClient{}.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]} == "application/json");
	CHECK(response->body == R"({"status":"ok"})");
}

TEST_CASE(
	"http client: GET /api/ping returns parsed response (blocking_send)") {
	ensure_client_server();
	HttpClient client{};
	auto response =
		client.blocking_send(chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]} == "application/json");
	CHECK(response->body == R"({"status":"ok"})");
}

TEST_CASE(
	"http client: blocking client reuses an eligible HTTP/1.1 connection") {
	ensure_client_server();
	HttpClient client{};
	auto const url = std::format("http://127.0.0.1:{}/api/ping", g_client_port);
	auto first = client.blocking_send(chttp::ClientRequest::get(url));
	REQUIRE(first);
	CHECK_FALSE(first->telemetry.reused_connection);
	auto copied_client = client;
	auto second = copied_client.blocking_send(chttp::ClientRequest::get(url));
	REQUIRE(second);
	CHECK(second->telemetry.reused_connection);
	CHECK(second->body == R"({"status":"ok"})");
}

TEST_CASE(
	"http client: response parser preserves connection close semantics") {
	auto parsed = chttp::client_wire::parse_http1_response_head(
		"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close",
		1024);
	REQUIRE(parsed);
	CHECK(parsed->http_1_1);
	CHECK(parsed->connection_close);
	CHECK_FALSE(parsed->connection_keep_alive);
}

TEST_CASE(
	"http client: response parser rejects malformed framing syntax") {
	for (auto const head:
		 {"garbage 200 OK\r\nContent-Length: 0",
		  "HTTP/1.1 200junk OK\r\nContent-Length: 0",
		  "HTTP/1.1 200 OK\r\nMalformed",
		  "HTTP/1.1 200 OK\r\nBad Header: value",
		  "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip",
		  "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip"}) {
		INFO(head);
		CHECK_FALSE(chttp::client_wire::parse_http1_response_head(head, 1024));
	}
}

TEST_CASE(
	"http client: skips informational responses and suppresses bodyless statuses") {
	auto informational = blocking_raw_response(
		"HTTP/1.1 100 Continue\r\n\r\n"
		"HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
		"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
	REQUIRE(informational);
	CHECK(informational->head.status == 200);
	CHECK(informational->body == "ok");

	for (auto const status: {204, 304}) {
		auto response = blocking_raw_response(std::format("HTTP/1.1 {} Status\r\nConnection: close\r\n\r\n", status));
		REQUIRE(response);
		CHECK(response->head.status == status);
		CHECK(response->body.empty());
	}

	std::string excessive;
	for (int i = 0; i < 17; ++i) {
		excessive += "HTTP/1.1 103 Early Hints\r\n\r\n";
	}
	excessive += "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
	auto too_many = blocking_raw_response(std::move(excessive));
	REQUIRE_FALSE(too_many);
	CHECK(too_many.error().kind == chttp::HttpErrorKind::protocol);
}

TEST_CASE(
	"http client: connection reuse can be disabled") {
	ensure_client_server();
	HttpClientOptions options{};
	options.reuse_connections = false;
	HttpClient client{options};
	auto const url = std::format("http://127.0.0.1:{}/api/ping", g_client_port);
	REQUIRE(client.blocking_send(chttp::ClientRequest::get(url)));
	auto second = client.blocking_send(chttp::ClientRequest::get(url));
	REQUIRE(second);
	CHECK_FALSE(second->telemetry.reused_connection);
}

TEST_CASE(
	"http client: blocking_send_streaming streams response body chunks") {
	ensure_client_server();
	HttpClient client{};
	std::string body;
	auto response = client.blocking_send_streaming(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port)),
		[&](std::string_view chunk) {
			body.append(chunk);
			return true;
		});
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]} == "application/json");
	CHECK(body == R"({"status":"ok"})");
}

TEST_CASE(
	"http client: blocking_send_streaming rejects oversized content-length before emitting body chunks") {
	ensure_client_server();
	HttpClientOptions opts{};
	opts.max_body_bytes = 16;
	HttpClient client{opts};
	bool sink_called = false;
	auto response = client.blocking_send_streaming(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/large", g_client_port)),
		[&](std::string_view) {
			sink_called = true;
			return true;
		});
	CHECK_FALSE(response.has_value());
	CHECK(response.error().kind == HttpErrorKind::body_too_large);
	CHECK_FALSE(sink_called);
}

TEST_CASE(
	"http client: convenience client sends headers and parses response headers") {
	ensure_client_server();
	HttpClient client{};
	conflux::http::HttpFields headers{true};
	headers["X-Test-Header"] = "client-header";

	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/echo-header", g_client_port)).headers(headers));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body == "client-header");

	auto with_headers = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/with-header", g_client_port)));
	REQUIRE(with_headers);
	CHECK(with_headers->head.headers["x-custom"] == "hello");
	CHECK(with_headers->head.headers["x-another"] == "world");
}

TEST_CASE(
	"http client: request headers override default headers once") {
	ensure_client_server();
	HttpClientOptions opts{};
	opts.default_headers["X-Test-Header"] = "default";
	HttpClient client{opts};

	auto default_response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/echo-header", g_client_port)));
	REQUIRE(default_response);
	CHECK(default_response->head.status == 200);
	CHECK(default_response->body == "default");

	auto override_response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/echo-header", g_client_port))
			.header("x-test-header", "override"));
	REQUIRE(override_response);
	CHECK(override_response->head.status == 200);
	CHECK(override_response->body == "override");
}

TEST_CASE(
	"http client: rejects invalid request wire inputs") {
	ensure_client_server();
	HttpClient client{};
	{
		auto response = client.blocking_send(
			chttp::ClientRequest::method("GE T", std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
		REQUIRE_FALSE(response.has_value());
		CHECK(response.error().kind == HttpErrorKind::protocol);
	}
	{
		auto response = client.blocking_send(
			chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port))
				.header("X-Test-Header", "ok\r\nX-Injected: yes"));
		REQUIRE_FALSE(response.has_value());
		CHECK(response.error().kind == HttpErrorKind::protocol);
	}
	{
		HttpClientOptions opts{};
		opts.default_headers["Bad Header"] = "value";
		auto response = HttpClient{opts}.blocking_send(
			chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
		REQUIRE_FALSE(response.has_value());
		CHECK(response.error().kind == HttpErrorKind::protocol);
	}
}

TEST_CASE(
	"http client: POST generates length instead of forwarding caller framing",
	"[http.client][review-regression]") {
	ensure_client_server();
	bool request_header = true;
	bool default_header = true;
	SECTION("request header") {
		default_header = false;
	}
	SECTION("default header") {
		request_header = false;
	}
	SECTION("request and default headers") {}
	for (std::string_view const name: {"Content-Length", "content-length", "CoNtEnT-LeNgTh"}) {
		for (std::string_view const body: {"hello", ""}) {
			CAPTURE(name, body);
			HttpClientOptions options;
			if (default_header) {
				options.default_headers[name] = "999";
			}
			HttpClient client{std::move(options)};
			auto builder = chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/api/echo-json", g_client_port));
			if (request_header) {
				builder.header(name, "0");
			}
			auto response = client.blocking_send(std::move(builder).body(std::string{body}));
			REQUIRE(response.has_value());
			REQUIRE(response->head.status == 200);
			CHECK(response->body == body);
		}
	}
}

TEST_CASE(
	"http client: convenience client POST sends body and content type") {
	ensure_client_server();
	HttpClient client{};

	auto response = client.blocking_send(
		chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/api/echo-json", g_client_port))
			.content_type("application/json")
			.body(R"({"from":"client"})"));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]} == "application/json");
	CHECK(response->body == R"({"from":"client"})");
}

TEST_CASE(
	"http client: PUT sends body and receives response") {
	ensure_client_server();
	HttpClient client{};

	auto response = client.blocking_send(
		chttp::ClientRequest::put(std::format("http://127.0.0.1:{}/api/resource/42", g_client_port))
			.content_type("application/json")
			.body(R"({"x":1})"));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("PUT") != std::string::npos);
	CHECK(response->body.find("42") != std::string::npos);
}

TEST_CASE(
	"http client: PATCH sends body and receives response") {
	ensure_client_server();
	HttpClient client{};

	auto response = client.blocking_send(
		chttp::ClientRequest::patch(std::format("http://127.0.0.1:{}/api/resource/7", g_client_port))
			.content_type("application/json")
			.body(R"({"delta":1})"));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("PATCH") != std::string::npos);
	CHECK(response->body.find("7") != std::string::npos);
}

TEST_CASE(
	"http client: DELETE returns response") {
	ensure_client_server();
	HttpClient client{};

	auto response = client.blocking_send(
		chttp::ClientRequest::del(std::format("http://127.0.0.1:{}/api/resource/99", g_client_port)));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("DELETE") != std::string::npos);
	CHECK(response->body.find("99") != std::string::npos);
}

TEST_CASE(
	"http client: HEAD /api/ping returns 200 with no body") {
	ensure_client_server();
	HttpClient client{};

	auto response =
		client.blocking_send(chttp::ClientRequest::head(std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]} == "application/json");
	CHECK(response->body.empty());
}

TEST_CASE(
	"http client: blocking_send works without pool") {
	ensure_client_server();
	HttpClient client{};
	auto response =
		client.blocking_send(chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/ping", g_client_port)));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body == R"({"status":"ok"})");
}

TEST_CASE(
	"http client: connection failure returns an error") {
	HttpTimeouts timeouts{};
	timeouts.connect = std::chrono::milliseconds{1000};
	HttpClientOptions opts{};
	opts.default_timeouts = timeouts;
	HttpClient client{opts};
	auto response = client.blocking_send(chttp::ClientRequest::get("http://127.0.0.1:9/"));
	REQUIRE_FALSE(response);
	CHECK(response.error().kind == HttpErrorKind::connect);
}

TEST_CASE(
	"http client: chunked response without trailers is decoded correctly") {
	std::uint16_t port = 0;
	int const lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	REQUIRE(lfd >= 0);
	int yes = 1;
	::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
	sockaddr_in sa{};
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	REQUIRE(::bind(lfd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0);
	socklen_t salen = sizeof(sa);
	REQUIRE(::getsockname(lfd, reinterpret_cast<sockaddr *>(&sa), &salen) == 0);
	port = ntohs(sa.sin_port);
	REQUIRE(::listen(lfd, 1) == 0);

	auto srv = std::thread([lfd] {
		int const c = ::accept(lfd, nullptr, nullptr);
		if (c < 0) {
			return;
		}
		char buf[4096];
		while (::recv(c, buf, sizeof(buf), 0) > 0) {
			if (std::strstr(buf, "\r\n\r\n")) {
				break;
			}
		}
		std::string_view const resp =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/plain\r\n"
			"Transfer-Encoding: chunked\r\n"
			"Connection: close\r\n"
			"\r\n"
			"5\r\nhello\r\n"
			"6\r\n world\r\n"
			"0\r\n"
			"\r\n";
		::send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
		::close(c);
	});

	auto result = HttpClient{}.blocking_send(chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", port)));

	srv.join();
	::close(lfd);

	REQUIRE(result.has_value());
	CHECK(result->head.status == 200);
	CHECK(result->body == "hello world");
}

TEST_CASE(
	"http client: follow_redirects follows same-origin relative redirects") {
	ensure_redirect_servers();
	HttpClient client{};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/same", g_redirect_source_port))
			.header("Authorization", "Bearer secret")
			.header("Cookie", "session=abc")
			.header("Proxy-Authorization", "Basic proxy")
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("auth=Bearer secret") != std::string::npos);
	CHECK(response->body.find("cookie=session=abc") != std::string::npos);
	CHECK(response->body.find("proxy-authorization=Basic proxy") == std::string::npos);
	CHECK(response->body.find(std::format("host=127.0.0.1:{}", g_redirect_source_port)) != std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects strips sensitive headers across host changes") {
	ensure_redirect_servers();
	HttpClientOptions opts{};
	opts.extra_redirect_sensitive_headers.emplace_back("X-Tenant-Token");
	HttpClient client{opts};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/cross", g_redirect_source_port))
			.header("Authorization", "Bearer secret")
			.header("Cookie", "session=abc")
			.header("Proxy-Authorization", "Basic proxy")
			.header("X-Api-Key", "api-secret")
			.header("X-Tenant-Token", "tenant-secret")
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("auth=") != std::string::npos);
	CHECK(response->body.find("cookie=") != std::string::npos);
	CHECK(response->body.find("proxy-authorization=") != std::string::npos);
	CHECK(response->body.find("Bearer secret") == std::string::npos);
	CHECK(response->body.find("session=abc") == std::string::npos);
	CHECK(response->body.find("Basic proxy") == std::string::npos);
	CHECK(response->body.find("api-secret") == std::string::npos);
	CHECK(response->body.find("tenant-secret") == std::string::npos);
	CHECK(response->body.find(std::format("host=127.0.0.1:{}", g_redirect_target_port)) != std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects preserves default sensitive headers on same origin") {
	ensure_redirect_servers();
	HttpClientOptions opts{};
	opts.default_headers["Authorization"] = "Bearer default-secret";
	opts.default_headers["Cookie"] = "session=default-cookie";
	opts.default_headers["Proxy-Authorization"] = "Basic default-proxy";
	opts.default_headers["X-Api-Token"] = "default-api-secret";
	HttpClient client{opts};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/same", g_redirect_source_port)).follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("auth=Bearer default-secret") != std::string::npos);
	CHECK(response->body.find("cookie=session=default-cookie") != std::string::npos);
	CHECK(response->body.find("Basic default-proxy") == std::string::npos);
	CHECK(response->body.find("x-api-token=default-api-secret") != std::string::npos);
	CHECK(response->body.find(std::format("host=127.0.0.1:{}", g_redirect_source_port)) != std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects strips default sensitive headers across host changes") {
	ensure_redirect_servers();
	HttpClientOptions opts{};
	opts.default_headers["Authorization"] = "Bearer default-secret";
	opts.default_headers["Cookie"] = "session=default-cookie";
	opts.default_headers["Proxy-Authorization"] = "Basic default-proxy";
	opts.default_headers["X-Api-Token"] = "default-api-secret";
	HttpClient client{opts};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/cross", g_redirect_source_port))
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("auth=") != std::string::npos);
	CHECK(response->body.find("cookie=") != std::string::npos);
	CHECK(response->body.find("proxy-authorization=") != std::string::npos);
	CHECK(response->body.find("Bearer default-secret") == std::string::npos);
	CHECK(response->body.find("session=default-cookie") == std::string::npos);
	CHECK(response->body.find("Basic default-proxy") == std::string::npos);
	CHECK(response->body.find("default-api-secret") == std::string::npos);
	CHECK(response->body.find(std::format("host=127.0.0.1:{}", g_redirect_target_port)) != std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects converts 303 to GET without body") {
	ensure_redirect_servers();
	HttpClient client{};
	auto response = client.blocking_send(
		chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/see-other", g_redirect_source_port))
			.content_type("text/plain")
			.body("payload")
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("method=GET") != std::string::npos);
	CHECK(response->body.find("body=") != std::string::npos);
	CHECK(response->body.find("body=payload") == std::string::npos);
	CHECK(response->body.find("content-type=text/plain") == std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects preserves method and body for 307") {
	ensure_redirect_servers();
	HttpClient client{};
	auto response = client.blocking_send(
		chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/temporary", g_redirect_source_port))
			.content_type("text/plain")
			.body("payload")
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(response->body.find("method=POST") != std::string::npos);
	CHECK(response->body.find("body=payload") != std::string::npos);
	CHECK(response->body.find("content-type=text/plain") != std::string::npos);
}

TEST_CASE(
	"http client: follow_redirects reports redirect limit exhaustion") {
	ensure_redirect_servers();
	HttpClient client{};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/loop", g_redirect_source_port)).follow_redirects(1));
	REQUIRE_FALSE(response);
	CHECK(response.error().kind == HttpErrorKind::redirect_limit);
}

TEST_CASE(
	"http client: fragments and relative redirects produce origin-form targets") {
	conflux::http::Router router;
	router.get("/a/b", [](conflux::http::RequestView const &) {
		return conflux::http::Response::redirect("../c?x=1#fragment");
	});
	router.get("/c", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.query_string});
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto direct = HttpClient{}.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/c?x=1#fragment", srv.port())));
	REQUIRE(direct.has_value());
	CHECK(direct->body == "x=1");
	auto redirected = HttpClient{}.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/a/b", srv.port())).follow_redirects());
	REQUIRE(redirected.has_value());
	CHECK(redirected->body == "x=1");
}

TEST_CASE(
	"http client: repeated Connection fields preserve close and strip nominated fields") {
	auto const parsed = chttp::client_wire::parse_http1_response_head(
		"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: close, X-Hop\r\nConnection: keep-alive, X-Other\r\nX-Hop: "
		"first\r\nX-Other: second\r\nX-End: retained",
		4096);
	REQUIRE(parsed.has_value());
	CHECK(parsed->connection_close);
	CHECK(parsed->connection_keep_alive);
	CHECK(parsed->headers["x-hop"].empty());
	CHECK(parsed->headers["x-other"].empty());
	CHECK(parsed->headers["x-end"] == "retained");
}

TEST_CASE(
	"http client: redirect URI resolution preserves path semantics") {
	auto const base = chttp::Url::parse("http://example.test/a/b/c?q=old");
	REQUIRE(base.has_value());
	std::array<std::pair<std::string_view, std::string_view>, 10> const cases{
		{{"../d", "/a/d"},
		 {"../../d", "/d"},
		 {"../../../d", "/d"},
		 {"./d", "/a/b/d"},
		 {".", "/a/b/"},
		 {"..", "/a/"},
		 {"/a//b/../d", "/a//d"},
		 {"/a/%2e%2e/d", "/a/%2e%2e/d"},
		 {"http://example.test/a/../d", "/d"},
		 {"//example.test/a/./d", "/a/d"}}
    };
	for (auto const &[reference, path]: cases) {
		auto const result = chttp::client_wire::resolve_redirect_target(*base, reference);
		REQUIRE(result.has_value());
		CHECK(result->path == path);
	}
	auto const fragment = chttp::client_wire::resolve_redirect_target(*base, "#fragment");
	REQUIRE(fragment.has_value());
	CHECK(fragment->path == base->path);
	CHECK(fragment->query == base->query);
}
