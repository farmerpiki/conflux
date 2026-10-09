#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <cstring>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
import conflux.net.config;
import conflux.net.client_wire;
import conflux.net.async_client;
import conflux.file_io_sync;
import conflux.net.tls;
import conflux.net.http.client;
import conflux.net.router;
import conflux.tests.support;

using namespace conflux::tests;
namespace chttp = conflux::http;
using conflux::http::HttpClient;
using conflux::http::HttpClientOptions;
using conflux::http::HttpErrorKind;
using conflux::http::HttpTimeouts;

TEST_CASE(
	"http clients preserve empty query targets and query-only redirects",
	"[http.client][uri]") {
	chttp::Router router;
	auto echo = [](chttp::OwnedRequest const &req) {
		chttp::RequestView const view{req};
		return chttp::Response::text(std::format("{}:{}:{}", req.query_present, view.query_present, req.query_string));
	};
	router.get("/query/{id}", echo);
	router.get("/redirect/{id}", [echo](chttp::OwnedRequest const &req) {
		if (!req.has_query() || !req.query_string.empty()) {
			return chttp::Response::redirect("?");
		}
		return echo(req);
	});
	ScopedTestServer origin{mw_config(), std::move(router)};
	for (bool const asynchronous: {false, true}) {
		HttpClient client;
		for (std::string_view const suffix: {"", "?", "?x=1"}) {
			auto const request =
				chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/query/1{}", origin.port(), suffix)).build();
			auto const response =
				asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE(response);
			CHECK(
				response->body
				== std::format(
					"{}:{}:{}",
					!suffix.empty(),
					!suffix.empty(),
					suffix.empty() ? suffix : suffix.substr(1)));
		}
		auto const request =
			chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/redirect/1?old=1", origin.port()))
				.follow_redirects(2)
				.build();
		auto const response =
			asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE(response);
		CHECK(response->body == "true:true:");
		chttp::Url url{
			.scheme = "http",
			.host = "127.0.0.1",
			.port = origin.port(),
			.path = "/query/1",
			.query_present = true};
		auto const typed = std::move(chttp::ClientRequest::Builder{"GET", std::move(url)}).build();
		auto const typed_response =
			asynchronous ? chttp::async_blocking_send(client, typed) : client.blocking_send(typed);
		REQUIRE(typed_response);
		CHECK(typed_response->body == "true:true:");
	}
}

TEST_CASE(
	"http clients normalize escaped ASCII hosts before connection and reject escaped typed hosts",
	"[http.client][uri]") {
	for (bool const tls: {false, true}) {
#if !CONFLUX_HAS_TLS
		if (tls) {
			continue;
		}
#endif
		auto cfg = mw_config();
		if (tls) {
			configure_test_tls(cfg);
		}
		chttp::Router router;
		router.get("/host", [](chttp::RequestView const &req) {
			return chttp::Response::text(std::string{req.headers["host"]});
		});
		ScopedTestServer origin{cfg, std::move(router)};
		for (bool const asynchronous: {false, true}) {
			HttpClientOptions options{};
			options.verify_peer = false;
			HttpClient client{options};
			auto const request = chttp::ClientRequest::get(
									 std::format("{}://%6cocalhost:{}/host", tls ? "https" : "http", origin.port()))
									 .build();
			REQUIRE(request.url().host == "localhost");
			auto const response =
				asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE(response);
			CHECK(response->body == std::format("localhost:{}", origin.port()));
			if (!asynchronous) {
				auto const ordinary = chttp::ClientRequest::get(
										  std::format("{}://localhost:{}/host", tls ? "https" : "http", origin.port()))
										  .build();
				auto const reused = client.blocking_send(ordinary);
				REQUIRE(reused);
				CHECK(reused->telemetry.reused_connection);
				CHECK(reused->body == response->body);
			}
			for (std::string_view const host:
				 {"%6cocalhost",
				  "b\xc3\xbc"
				  "cher.example"}) {
				chttp::Url url{
					.scheme = tls ? "https" : "http",
					.host = std::string{host},
					.port = origin.port(),
					.path = "/host"};
				auto const typed = std::move(chttp::ClientRequest::Builder{"GET", std::move(url)}).build();
				auto const rejected =
					asynchronous ? chttp::async_blocking_send(client, typed) : client.blocking_send(typed);
				REQUIRE_FALSE(rejected);
				CHECK(rejected.error().kind == HttpErrorKind::protocol);
				CHECK(rejected.error().phase == chttp::HttpPhase::write);
			}
		}
	}
}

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
	std::string response,
	bool asynchronous = false,
	bool follow_redirects = false,
	HttpClientOptions options = {},
	bool streaming = false) {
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
	auto server = std::jthread([listener, response = std::move(response), follow_redirects] {
		for (unsigned attempt = 0; attempt < (follow_redirects ? 2U : 1U); ++attempt) {
			int const client = ::accept(listener, nullptr, nullptr);
			if (client < 0) {
				return;
			}
			std::array<char, 4096> request{};
			auto const received = ::recv(client, request.data(), request.size(), 0);
			auto const reply =
				attempt == 0 ?
					std::string_view{response} :
					std::string_view{"HTTP/1.1 200 OK\r\nContent-Length: 8\r\nConnection: close\r\n\r\nfollowed"};
			auto const sent = received > 0 ? ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL) : -1;
			auto const closed = ::close(client);
			if (sent != static_cast<ssize_t>(reply.size()) || closed != 0) {
				return;
			}
		}
	});
	HttpClient client{std::move(options)};
	auto builder = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", ntohs(address.sin_port)));
	if (follow_redirects) {
		builder.follow_redirects(1);
	}
	auto request = std::move(builder).build();
	chttp::ClientResult result{};
	if (streaming) {
		std::string body;
		auto streamed = client.blocking_send_streaming(request, [&](std::string_view chunk) {
			body.append(chunk);
			return true;
		});
		if (streamed) {
			result = chttp::ClientResponse{
				.head = std::move(streamed->head),
				.body = std::move(body),
				.telemetry = streamed->telemetry,
			};
		} else {
			result = std::unexpected(std::move(streamed).error());
		}
	} else {
		result = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
	}
	CHECK(::shutdown(listener, SHUT_RDWR) == 0);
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
		  "HTTP/1.1 600 Invalid\r\nContent-Length: 0",
		  "HTTP/1.1 999 Invalid\r\nContent-Length: 0",
		  "HTTP/1.1 200 OK\r\nMalformed",
		  "HTTP/1.1 200 OK\r\nBad Header: value",
		  "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip",
		  "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip"}) {
		INFO(head);
		CHECK_FALSE(chttp::client_wire::parse_http1_response_head(head, 1024));
	}
}

TEST_CASE(
	"http clients reject transfer encoding on HTTP/1.0 responses",
	"[http.client][review-regression]") {
	for (std::string_view const transport: {"blocking", "async", "streaming"}) {
		for (std::string_view const connection: {"close", "keep-alive"}) {
			CAPTURE(transport, connection);
			auto const response = blocking_raw_response(
				std::format(
					"HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: {}\r\n\r\n2\r\nok\r\n0\r\n\r\n",
					connection),
				transport == "async",
				false,
				{},
				transport == "streaming");
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::protocol);
			CHECK(response.error().phase == chttp::HttpPhase::first_byte);
		}
	}
}

TEST_CASE(
	"http clients report response head failures in first byte diagnostics",
	"[http.client][review-regression]") {
	constexpr auto malformed = std::array<std::string_view, 19>{
		"malformed\r\n\r\n",
		"HTTP/2 200 OK\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 abc OK\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 200junk OK\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 099 Invalid\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 600 Invalid\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 200 bad\x01"
		"reason\r\nContent-Length: 0\r\n\r\n",
		"HTTP/1.1 200 OK\r\nMalformed\r\n\r\n",
		"HTTP/1.1 200 OK\r\nBad Header: value\r\n\r\n",
		"HTTP/1.1 200 OK\r\nX-Test: bad\x7f"
		"value\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length:\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: nope\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 184467440737095516160\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 0, 1\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nContent-Length: 1\r\n\r\n",
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n",
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n",
	};
	for (bool asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		for (auto const wire: malformed) {
			CAPTURE(wire);
			auto response = blocking_raw_response(std::string{wire}, asynchronous);
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::protocol);
			CHECK(response.error().phase == chttp::HttpPhase::first_byte);
			CHECK(response.error().os_errno == 0);
		}
		auto oversized = blocking_raw_response(
			std::format("HTTP/1.1 200 OK\r\nContent-Length: {}\r\n\r\n", HttpClientOptions{}.max_body_bytes + 1),
			asynchronous);
		REQUIRE_FALSE(oversized);
		CHECK(oversized.error().kind == HttpErrorKind::body_too_large);
		CHECK(oversized.error().phase == chttp::HttpPhase::first_byte);
		CHECK(oversized.error().os_errno == 0);
		std::string excessive;
		for (int i = 0; i < 17; ++i) {
			excessive += "HTTP/1.1 103 Early Hints\r\n\r\n";
		}
		excessive += "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
		auto informational = blocking_raw_response(std::move(excessive), asynchronous);
		REQUIRE_FALSE(informational);
		CHECK(informational.error().kind == HttpErrorKind::protocol);
		CHECK(informational.error().phase == chttp::HttpPhase::first_byte);
		CHECK(informational.error().os_errno == 0);
	}
}

TEST_CASE(
	"http clients saturate header read allowances without relaxing header caps",
	"[http.client][review-regression]") {
	constexpr auto maximum = std::numeric_limits<std::size_t>::max();
	auto const padding = std::string(8 * 1024, 'x');
	auto const head =
		"HTTP/1.1 200 OK\r\nX-Padding: " + padding + "\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
	auto const header_bytes = head.find("\r\n\r\n");
	auto const accepted_caps =
		std::array{maximum, maximum - 1, maximum - 4095, maximum - 4096, maximum - 4097, header_bytes};
	for (std::string_view const transport: {"blocking", "async", "streaming"}) {
		bool const asynchronous = transport == "async";
		bool const streaming = transport == "streaming";
		for (bool informational: {false, true}) {
			auto const wire = informational ? "HTTP/1.1 103 Early Hints\r\n\r\n" + head : head;
			for (auto const cap: accepted_caps) {
				CAPTURE(transport, informational, cap);
				HttpClientOptions options;
				options.max_header_bytes = cap;
				auto response = blocking_raw_response(wire, asynchronous, false, std::move(options), streaming);
				REQUIRE(response);
				CHECK(response->head.status == 200);
				CHECK(response->head.headers["x-padding"] == padding);
				CHECK(response->body == "ok");
			}
			for (auto const cap: {std::size_t{4096}, header_bytes - 1}) {
				CAPTURE(transport, informational, cap);
				HttpClientOptions options;
				options.max_header_bytes = cap;
				auto response = blocking_raw_response(wire, asynchronous, false, std::move(options), streaming);
				REQUIRE_FALSE(response);
				CHECK(response.error().kind == HttpErrorKind::header_too_large);
				CHECK(response.error().phase == chttp::HttpPhase::first_byte);
				CHECK(response.error().os_errno == 0);
			}
		}
	}
}

TEST_CASE(
	"http clients report body processing failures in between bytes diagnostics",
	"[http.client][review-regression]") {
	constexpr auto malformed = std::array<std::string_view, 3>{
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nz\r\n",
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nok",
		"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nok",
	};
	for (bool asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		for (auto const wire: malformed) {
			CAPTURE(wire);
			auto response = blocking_raw_response(std::string{wire}, asynchronous);
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::read);
			CHECK(response.error().phase == chttp::HttpPhase::between_bytes);
		}
		auto oversized = blocking_raw_response(
			std::format(
				"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n{:x}\r\n",
				HttpClientOptions{}.max_body_bytes + 1),
			asynchronous);
		REQUIRE_FALSE(oversized);
		CHECK(oversized.error().kind == HttpErrorKind::body_too_large);
		CHECK(oversized.error().phase == chttp::HttpPhase::between_bytes);
		CHECK(oversized.error().os_errno == 0);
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
	CHECK(response.error().phase == chttp::HttpPhase::first_byte);
	CHECK(response.error().os_errno == 0);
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
	"http client: request headers override defaults regardless of container case mode") {
	ensure_client_server();
	for (bool case_insensitive: {false, true}) {
		for (bool asynchronous: {false, true}) {
			HttpClientOptions opts{};
			opts.default_headers = chttp::HttpFields{case_insensitive};
			opts.default_headers.append("X-Test-Header", "default");
			opts.default_headers.append("x-test-header", "another default");
			HttpClient client{opts};
			auto request = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/api/echo-header", g_client_port))
							   .header("x-test-header", "override")
							   .build();
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE(response);
			CHECK(response->head.status == 200);
			CHECK(response->body == "override");
		}
	}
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
	"http clients report invalid outgoing inputs in write diagnostics",
	"[http.client][review-regression]") {
	struct InvalidInput {
		std::string_view method{"GET"};
		std::string_view scheme{"http"};
		std::string_view host{"invalid.invalid"};
		std::uint16_t port{80};
		std::string_view path{"/"};
		std::string_view query{};
		std::string_view header_name{};
		std::string_view header_value{};
		bool default_header{};
	};
	constexpr auto inputs = std::array{
		InvalidInput{.scheme = "ftp"},
		InvalidInput{.port = 0},
		InvalidInput{.method = "GE T"},
		InvalidInput{.method = "CONNECT", .path = "target.test:443"},
		InvalidInput{.path = "invalid-target"},
		InvalidInput{.query = "invalid query"},
		InvalidInput{.host = "invalid host"},
		InvalidInput{.header_name = "Host", .header_value = "invalid host"},
		InvalidInput{.header_name = "Bad Header", .header_value = "value"},
		InvalidInput{.header_name = "X-Test", .header_value = "value\r\nX-Injected: yes"},
		InvalidInput{.header_name = "Bad Header", .header_value = "value", .default_header = true},
		InvalidInput{.header_name = "X-Test", .header_value = "value\r\nX-Injected: yes", .default_header = true},
	};
	for (bool asynchronous: {false, true}) {
		for (auto const &input: inputs) {
			CAPTURE(
				asynchronous,
				input.method,
				input.scheme,
				input.host,
				input.port,
				input.path,
				input.query,
				input.header_name,
				input.header_value,
				input.default_header);
			chttp::Url url{
				.scheme = std::string{input.scheme},
				.host = std::string{input.host},
				.port = input.port,
				.path = std::string{input.path},
				.query = std::string{input.query},
			};
			auto builder = chttp::ClientRequest::Builder{input.method, std::move(url)};
			HttpClientOptions options;
			if (!input.header_name.empty()) {
				if (input.default_header) {
					options.default_headers.append(std::string{input.header_name}, std::string{input.header_value});
				} else {
					builder.header(input.header_name, input.header_value);
				}
			}
			HttpClient client{std::move(options)};
			auto request = std::move(builder).build();
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::protocol);
			CHECK(response.error().phase == chttp::HttpPhase::write);
			CHECK(response.error().os_errno == 0);
		}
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
	"http clients drop explicit and default content metadata on 303 across redirect chains") {
	constexpr std::array<std::string_view, 8> metadata{
		"Content-Type",
		"Content-Encoding",
		"Content-Language",
		"Content-Location",
		"Content-Digest",
		"Content-MD5",
		"Digest",
		"Repr-Digest"};
	for (int const status: {303, 307, 308}) {
		chttp::Router router;
		router.post("/start", [status](chttp::RequestView const &request) {
			if (request.body != "payload" || request.headers.header_value("content-encoding") != "gzip") {
				return chttp::Response::bad_request("source body metadata missing");
			}
			return chttp::Response::redirect("/middle", status);
		});
		auto middle = [](chttp::RequestView const &) { return chttp::Response::redirect("/final", 307); };
		router.get("/middle", middle);
		router.post("/middle", middle);
		auto final = [metadata](chttp::RequestView const &request) {
			std::size_t count = 0;
			for (auto const name: metadata) {
				count += request.headers.header_count(name);
			}
			return chttp::Response::text(
				std::format(
					"{}|{}|{}|{}",
					request.method,
					request.body,
					count,
					request.headers.header_value("x-retained")));
		};
		router.get("/final", final);
		router.post("/final", final);
		ScopedTestServer server{mw_config(), std::move(router)};
		for (bool const explicit_headers: {false, true}) {
			for (bool const asynchronous: {false, true}) {
				CAPTURE(status, explicit_headers, asynchronous);
				HttpClientOptions options{};
				options.default_headers = chttp::HttpFields{};
				for (auto const name: metadata) {
					options.default_headers.append(std::string{name}, name == "Content-Encoding" ? "gzip" : "old");
				}
				options.default_headers["X-Retained"] = "retained";
				auto builder = chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/start", server.port()));
				if (explicit_headers) {
					for (auto const name: metadata) {
						builder.header(chttp::ascii_lower(name), name == "Content-Encoding" ? "gzip" : "old");
					}
				}
				builder.body("payload").follow_redirects(3);
				auto const request = std::move(builder).build();
				HttpClient client{std::move(options)};
				auto const response =
					asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
				REQUIRE(response);
				CHECK(response->head.status == 200);
				CHECK(response->body == (status == 303 ? "GET||0|retained" : "POST|payload|8|retained"));
			}
		}
	}
}

TEST_CASE(
	"http client: cross-origin redirects strip case-sensitive default credentials") {
	ensure_redirect_servers();
	HttpClientOptions opts{};
	opts.default_headers = chttp::HttpFields{};
	opts.default_headers["Authorization"] = "Bearer default-secret";
	opts.default_headers["aUtHoRiZaTiOn"] = "Bearer second-secret";
	opts.default_headers["Cookie"] = "session=default-cookie";
	opts.default_headers["X-Tenant-Token"] = "tenant-secret";
	opts.extra_redirect_sensitive_headers = {"x-tenant-token"};
	HttpClient client{opts};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/cross", g_redirect_source_port))
			.follow_redirects(2));
	REQUIRE(response);
	CHECK(response->head.status == 200);
	for (std::string_view const secret: {"default-secret", "second-secret", "default-cookie", "tenant-secret"}) {
		CHECK(response->body.find(secret) == std::string::npos);
	}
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
	for (bool asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		HttpClient client{};
		auto request = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/loop", g_redirect_source_port))
						   .follow_redirects(1)
						   .build();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE_FALSE(response);
		CHECK(response.error().kind == HttpErrorKind::redirect_limit);
		CHECK(response.error().phase == chttp::HttpPhase::first_byte);
		CHECK(response.error().os_errno == 0);
	}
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

TEST_CASE(
	"http client: 303 redirects retain HEAD method") {
	conflux::http::Router router;
	router.add("HEAD", "/source", [](conflux::http::RequestView const &) {
		return conflux::http::Response::redirect("/target", 303);
	});
	router.add("HEAD", "/target", [](conflux::http::RequestView const &req) {
		auto response = conflux::http::Response::text("representation");
		response.headers["X-Method"] = std::string{req.method};
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto result = HttpClient{}.blocking_send(
		chttp::ClientRequest::head(std::format("http://127.0.0.1:{}/source", server.port())).follow_redirects());
	REQUIRE(result);
	CHECK(result->head.headers["X-Method"] == "HEAD");
	CHECK(result->body.empty());
}

TEST_CASE(
	"http client: explicit built-in timeout overrides customized client default") {
	conflux::http::Router router;
	router.get("/slow", [](conflux::http::OwnedRequest const &) {
		std::this_thread::sleep_for(std::chrono::milliseconds{100});
		return conflux::http::Response::text("ok");
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	HttpClientOptions options{};
	options.default_timeouts.first_byte = std::chrono::milliseconds{10};
	HttpClient client{options};
	auto response = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/slow", server.port()))
			.timeouts({.first_byte = std::chrono::seconds{30}}));
	REQUIRE(response);
	CHECK(response->body == "ok");
}

TEST_CASE(
	"http client: caller constructed URL host is validated by wire helper") {
	for (std::string_view host: {"example.com\r\nX-Injected: yes", "example.com/path", "", "a b"}) {
		chttp::Url url{};
		url.host = host;
		url.path = "/";
		auto req = std::move(chttp::ClientRequest::Builder{"GET", std::move(url)}).build();
		auto wire = chttp::client_wire::build_http1_request_wire(req, {});
		REQUIRE_FALSE(wire);
		CHECK(wire.error().kind == HttpErrorKind::protocol);
	}
}

TEST_CASE(
	"http client: repeated explicit fields override every default without collapsing") {
	chttp::HttpFields defaults{true};
	defaults.append("Accept", "*/*");
	defaults.append("accept", "application/xml");
	chttp::HttpFields fields{true};
	fields.append("Accept", "application/json");
	fields.append("Accept", "text/plain");
	auto req = chttp::ClientRequest::get("http://localhost/").headers(fields).build();
	auto wire = chttp::client_wire::build_http1_request_wire(req, defaults);
	REQUIRE(wire);
	CHECK(wire->find("Accept: application/json\r\n") != std::string::npos);
	CHECK(wire->find("Accept: text/plain\r\n") != std::string::npos);
	CHECK(wire->find("application/xml") == std::string::npos);
	CHECK(wire->find("*/*") == std::string::npos);
}

TEST_CASE(
	"http client: redirects retain a TLS identity override only on the same origin") {
	auto const request =
		chttp::ClientRequest::get("https://origin.test/start").server_name("override.test").follow_redirects().build();
	for (auto const &[location, same_origin]: std::array<std::pair<std::string_view, bool>, 5>{
			 {{"/next", true},
			  {"https://ORIGIN.test:443/next", true},
			  {"https://other.test/next", false},
			  {"https://origin.test:8443/next", false},
			  {"http://origin.test/next", false}}
    }) {
		chttp::HttpFields headers{true};
		headers["Location"] = std::string{location};
		auto next = chttp::client_wire::follow_redirect_request(request, 302, headers);
		REQUIRE(next.has_value());
		REQUIRE(next->has_value());
		CHECK((**next).server_name() == (same_origin ? "override.test" : ""));
	}
}

#if CONFLUX_HAS_TLS
TEST_CASE(
	"http client: redirect telemetry describes the terminal plain HTTP connection") {
	chttp::Router destination_router;
	destination_router.get("/final", [](chttp::RequestView const &) { return chttp::Response::text("final"); });
	ScopedTestServer destination{mw_config(), std::move(destination_router)};
	auto source_cfg = mw_config();
	configure_test_tls(source_cfg);
	chttp::Router source_router;
	source_router.get("/redirect", [port = destination.port()](chttp::RequestView const &) {
		return chttp::Response::redirect(std::format("http://127.0.0.1:{}/final", port));
	});
	ScopedTestServer source{source_cfg, std::move(source_router)};
	for (bool asynchronous: {false, true}) {
		HttpClientOptions options{};
		options.verify_peer = false;
		HttpClient client{options};
		auto request = chttp::ClientRequest::get(std::format("https://127.0.0.1:{}/redirect", source.port()))
						   .follow_redirects()
						   .build();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE(response);
		REQUIRE(response->body == "final");
		CHECK(response->telemetry.tls_cipher.empty());
		CHECK(response->telemetry.tls_version.empty());
		CHECK_FALSE(response->telemetry.tls_verified);
		CHECK(response->telemetry.negotiated_protocol != "https/1.1");
		CHECK(response->telemetry.tls > std::chrono::steady_clock::duration::zero());
		CHECK(response->telemetry.peer_addr == std::format("127.0.0.1:{}", destination.port()));
		CHECK(response->telemetry.ttfb > std::chrono::steady_clock::duration::zero());
		CHECK(response->telemetry.body > std::chrono::steady_clock::duration::zero());
	}
}
#endif

TEST_CASE(
	"http client: invalid typed URL invariants fail before connection establishment") {
	for (auto const &[scheme, port, path, query]:
		 std::array<std::tuple<std::string_view, std::uint16_t, std::string_view, std::string_view>, 5>{
			 {{"ftp", 80, "/", ""},
			  {"http", 0, "/", ""},
			  {"http", 80, "relative", ""},
			  {"http", 80, "/fragment#part", ""},
			  {"http", 80, "/", "a#b"}}
    }) {
		chttp::Url url{
			.scheme = std::string{scheme},
			.host = "invalid.invalid",
			.port = port,
			.path = std::string{path},
			.query = std::string{query}};
		auto request = std::move(chttp::ClientRequest::Builder{"GET", std::move(url)}).build();
		auto wire = chttp::client_wire::build_http1_request_wire(request, {});
		REQUIRE_FALSE(wire);
		for (bool asynchronous: {false, true}) {
			HttpClient client;
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::protocol);
		}
	}
}
#if CONFLUX_HAS_TLS
TEST_CASE(
	"http client: typed uppercase HTTPS URLs use TLS through both builder entry points") {
	auto cfg = mw_config();
	configure_test_tls(cfg);
	chttp::Router router;
	router.get("/tls", [](chttp::RequestView const &) { return chttp::Response::text("TLS"); });
	ScopedTestServer server{cfg, std::move(router)};
	for (bool setter: {false, true}) {
		for (bool asynchronous: {false, true}) {
			chttp::Url url{.scheme = "HTTPS", .host = "127.0.0.1", .port = server.port(), .path = "/tls"};
			auto request = setter ? chttp::ClientRequest::get("http://localhost/").url(url).build() :
									std::move(chttp::ClientRequest::Builder{"GET", url}).build();
			REQUIRE(request.url().scheme == "https");
			HttpClientOptions options{};
			options.verify_peer = false;
			HttpClient client{options};
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE(response);
			CHECK(response->body == "TLS");
			CHECK_FALSE(response->telemetry.tls_cipher.empty());
		}
	}
}
#endif

TEST_CASE(
	"http client: invalid absolute redirects never become origin-relative requests") {
	for (std::string_view location:
		 {"ftp://example.test/file", "https://example.test:bad/file", "https:relative", "1invalid:relative"}) {
		auto calls = std::make_shared<std::atomic<int>>(0);
		conflux::http::Router router;
		router.get("/source", [location](conflux::http::RequestView const &) {
			return conflux::http::Response::redirect(std::string{location});
		});
		router.get("/*", [calls](conflux::http::RequestView const &) {
			calls->fetch_add(1);
			return conflux::http::Response::text("incorrect fallback");
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		for (bool asynchronous: {false, true}) {
			HttpClient client;
			auto request = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/source", server.port()))
							   .follow_redirects()
							   .build();
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE_FALSE(response);
			CHECK(response.error().kind == HttpErrorKind::protocol);
			CHECK(response.error().phase == chttp::HttpPhase::first_byte);
			CHECK(calls->load() == 0);
		}
	}
	auto const base = chttp::Url::parse("http://example.test/a/b");
	REQUIRE(base);
	for (std::string_view location:
		 {"/space here", "/tab\there", "ftp://example.test/file", "https://example.test:bad/file"}) {
		CHECK_FALSE(chttp::client_wire::resolve_redirect_target(*base, location));
	}
	auto const relative = chttp::client_wire::resolve_redirect_target(*base, "c/d:e");
	REQUIRE(relative);
	CHECK(relative->path == "/a/c/d:e");
	auto const absolute = chttp::client_wire::resolve_redirect_target(*base, "HTTPS://example.test/a/../b");
	REQUIRE(absolute);
	CHECK(absolute->path == "/b");
}

#if CONFLUX_HAS_TLS
namespace {

class DelayedClientTlsPeer {
	conflux::file_io_sync::UniqueFd listener_;
	std::unique_ptr<conflux::net_tls::TlsServerContext> context_;
	std::atomic<int> connected_{-1};
	std::uint16_t port_{};
	std::jthread worker_;
	void run(
		bool slow_read,
		std::stop_token stop) {
		conflux::file_io_sync::UniqueFd socket{::accept(listener_.fd(), nullptr, nullptr)};
		if (!socket.valid()) {
			return;
		}
		connected_.store(socket.fd());
		struct ClearConnection {
			std::atomic<int> &connection;
			~ClearConnection() { connection.store(-1); }
		} clear{connected_};
		timeval const timeout{.tv_sec = 5, .tv_usec = 0};
		int const receive_size = 128 * 1024;
		if (::setsockopt(socket.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0
			|| ::setsockopt(socket.fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0
			|| ::setsockopt(socket.fd(), SOL_SOCKET, SO_RCVBUF, &receive_size, sizeof(receive_size)) != 0) {
			return;
		}
		conflux::net_tls::UniqueSsl ssl;
		if (context_) {
			ssl.reset(SSL_new(context_->native_handle()));
			if (!ssl || SSL_set_fd(ssl.get(), socket.fd()) != 1 || SSL_accept(ssl.get()) != 1) {
				return;
			}
		}
		std::array<char, 4096> buffer{};
		std::string request;
		while (!stop.stop_requested()) {
			auto const count = ssl ? SSL_read(ssl.get(), buffer.data(), static_cast<int>(buffer.size())) :
									 static_cast<int>(::recv(socket.fd(), buffer.data(), buffer.size(), 0));
			if (count <= 0) {
				return;
			}
			if (slow_read) {
				std::this_thread::sleep_for(std::chrono::milliseconds{3});
				continue;
			}
			request.append(buffer.data(), static_cast<std::size_t>(count));
			if (request.find("\r\n\r\n") != std::string::npos) {
				break;
			}
		}
		for (std::string_view fragment:
			 {"HTTP/1.1 200", " OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\na", "b"}) {
			std::this_thread::sleep_for(std::chrono::milliseconds{30});
			auto const sent = ssl ?
								  SSL_write(ssl.get(), fragment.data(), static_cast<int>(fragment.size())) :
								  static_cast<int>(::send(socket.fd(), fragment.data(), fragment.size(), MSG_NOSIGNAL));
			if (sent != static_cast<int>(fragment.size())) {
				return;
			}
		}
	}

public:
	explicit DelayedClientTlsPeer(
		bool slow_read = false,
		bool tls = true)
		: listener_{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)} {
		if (!listener_.valid()) {
			throw std::system_error{errno, std::system_category(), "TLS peer socket"};
		}
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof(address);
		if (::bind(listener_.fd(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0
			|| ::getsockname(listener_.fd(), reinterpret_cast<sockaddr *>(&address), &length) != 0
			|| ::listen(listener_.fd(), 1) != 0) {
			throw std::system_error{errno, std::system_category(), "TLS peer listen"};
		}
		port_ = ntohs(address.sin_port);
		if (tls) {
			auto const &[certificate, key] = cached_test_cert();
			conflux::net_tls::init_openssl_once();
			context_ = std::make_unique<conflux::net_tls::TlsServerContext>(
				conflux::net_tls::TlsServerOptions{.cert_pem = certificate, .key_pem = key});
		}
		worker_ = std::jthread{[this, slow_read](std::stop_token stop) { run(slow_read, stop); }};
	}
	~DelayedClientTlsPeer() {
		worker_.request_stop();
		auto const fd = connected_.load();
		if (fd >= 0) {
			auto const _ = ::shutdown(fd, SHUT_RDWR);
		}
		auto const _ = ::shutdown(listener_.fd(), SHUT_RDWR);
		if (worker_.joinable()) {
			worker_.join();
		}
	}
	[[nodiscard]] std::uint16_t port() const noexcept { return port_; }
	[[nodiscard]] bool disconnect() noexcept {
		auto const fd = connected_.load();
		return fd >= 0 && ::shutdown(fd, SHUT_RDWR) == 0;
	}
};

}
TEST_CASE(
	"http async telemetry records delayed header and body phases and the connected peer") {
	for (bool const tls: {false, true}) {
		DelayedClientTlsPeer server{false, tls};
		HttpClientOptions options{};
		options.verify_peer = false;
		HttpClient client{options};
		auto request =
			chttp::ClientRequest::get(std::format("{}://127.0.0.1:{}/", tls ? "https" : "http", server.port())).build();
		auto response = chttp::async_blocking_send(client, request);
		REQUIRE(response);
		CHECK(response->body == "ab");
		CHECK(response->telemetry.peer_addr == std::format("127.0.0.1:{}", server.port()));
		CHECK(response->telemetry.ttfb >= std::chrono::milliseconds{40});
		CHECK(response->telemetry.body >= std::chrono::milliseconds{15});
		CHECK(response->telemetry.bytes_received >= 2);
	}
}
TEST_CASE(
	"http async TLS client accepts delayed ciphertext with receive timeouts disabled") {
	for (auto const timeout: {std::chrono::milliseconds{0}, std::chrono::milliseconds{-1}}) {
		DelayedClientTlsPeer server;
		HttpClientOptions options{};
		options.verify_peer = false;
		HttpClient client{options};
		HttpTimeouts timeouts{};
		timeouts.first_byte = timeout;
		timeouts.between_bytes = timeout;
		auto request =
			chttp::ClientRequest::get(std::format("https://127.0.0.1:{}/", server.port())).timeouts(timeouts).build();
		auto response = chttp::async_blocking_send(client, request);
		REQUIRE(response);
		CHECK(response->body == "ab");
	}
}
TEST_CASE(
	"http TLS clients retain one deadline while a peer reads slowly") {
	for (bool asynchronous: {false, true}) {
		DelayedClientTlsPeer server{true};
		HttpClientOptions options{};
		options.verify_peer = false;
		HttpClient client{options};
		HttpTimeouts timeouts{};
		timeouts.write = std::chrono::seconds{1};
		auto request = chttp::ClientRequest::post(std::format("https://127.0.0.1:{}/", server.port()))
						   .timeouts(timeouts)
						   .body(std::string(8 * 1024 * 1024, 'x'))
						   .build();
		std::atomic_bool disconnect_failed{};
		std::jthread watchdog{[&](std::stop_token stop) {
			std::mutex mutex;
			std::condition_variable_any wake;
			std::unique_lock lock{mutex};
			auto const _ = wake.wait_for(lock, stop, std::chrono::seconds{3}, [] { return false; });
			if (!stop.stop_requested()) {
				disconnect_failed = !server.disconnect();
			}
		}};
		auto const started = std::chrono::steady_clock::now();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		auto const elapsed = std::chrono::steady_clock::now() - started;
		watchdog.request_stop();
		REQUIRE_FALSE(response);
		CHECK(response.error().phase == chttp::HttpPhase::write);
		CHECK(response.error().os_errno == ETIMEDOUT);
		CHECK(elapsed < std::chrono::seconds{2});
		CHECK_FALSE(disconnect_failed.load());
	}
}
#endif

TEST_CASE(
	"http clients reject unsupported CONNECT before resolving or connecting") {
	for (bool asynchronous: {false, true}) {
		HttpClient client;
		chttp::Url url{.scheme = "http", .host = "invalid.invalid", .port = 443, .path = "target.test:443"};
		auto request = std::move(chttp::ClientRequest::Builder{"CONNECT", std::move(url)}).build();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE_FALSE(response);
		CHECK(response.error().kind == HttpErrorKind::protocol);
		CHECK(response.error().message.find("CONNECT") != std::string::npos);
	}
}

#if CONFLUX_HAS_TLS
namespace {

class TricklingClientHeaderPeer {
	conflux::file_io_sync::UniqueFd listener_;
	std::unique_ptr<conflux::net_tls::TlsServerContext> context_;
	std::atomic<int> connected_{-1};
	std::uint16_t port_{};
	std::jthread worker_;

public:
	TricklingClientHeaderPeer(
		bool tls,
		bool informational,
		std::string body_head = {})
		: listener_{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)} {
		if (!listener_.valid()) {
			throw std::system_error{errno, std::system_category(), "header peer socket"};
		}
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof(address);
		if (::bind(listener_.fd(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0
			|| ::getsockname(listener_.fd(), reinterpret_cast<sockaddr *>(&address), &length) != 0
			|| ::listen(listener_.fd(), 1) != 0) {
			throw std::system_error{errno, std::system_category(), "header peer listen"};
		}
		port_ = ntohs(address.sin_port);
		if (tls) {
			auto const &[certificate, key] = cached_test_cert();
			context_ = std::make_unique<conflux::net_tls::TlsServerContext>(
				conflux::net_tls::TlsServerOptions{.cert_pem = certificate, .key_pem = key});
		}
		worker_ = std::jthread{[this, tls, informational, body_head = std::move(body_head)](std::stop_token stop) {
			conflux::file_io_sync::UniqueFd socket{::accept(listener_.fd(), nullptr, nullptr)};
			if (!socket.valid()) {
				return;
			}
			connected_.store(socket.fd());
			struct Clear {
				std::atomic<int> &fd;
				~Clear() { fd.store(-1); }
			} clear{connected_};
			timeval const timeout{.tv_sec = 2, .tv_usec = 0};
			if (::setsockopt(socket.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0
				|| ::setsockopt(socket.fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
				return;
			}
			conflux::net_tls::UniqueSsl ssl;
			if (tls) {
				ssl.reset(SSL_new(context_->native_handle()));
				if (!ssl || SSL_set_fd(ssl.get(), socket.fd()) != 1 || SSL_accept(ssl.get()) != 1) {
					return;
				}
			}
			std::string request;
			std::array<char, 4096> buffer{};
			while (!stop.stop_requested() && request.find("\r\n\r\n") == std::string::npos) {
				auto const count = tls ? SSL_read(ssl.get(), buffer.data(), static_cast<int>(buffer.size())) :
										 static_cast<int>(::recv(socket.fd(), buffer.data(), buffer.size(), 0));
				if (count <= 0) {
					return;
				}
				request.append(buffer.data(), static_cast<std::size_t>(count));
			}
			auto send = [&](std::string_view bytes) {
				return tls ? SSL_write(ssl.get(), bytes.data(), static_cast<int>(bytes.size()))
								 == static_cast<int>(bytes.size()) :
							 ::send(socket.fd(), bytes.data(), bytes.size(), MSG_NOSIGNAL)
								 == static_cast<ssize_t>(bytes.size());
			};
			if (!body_head.empty()) {
				if (!send(body_head)) {
					return;
				}
				while (!stop.stop_requested()) {
					std::this_thread::sleep_for(std::chrono::milliseconds{10});
				}
				return;
			}
			if (informational) {
				for (unsigned i = 0; i < 10 && !stop.stop_requested(); ++i) {
					if (!send("HTTP/1.1 103 Early Hints\r\n\r\n")) {
						return;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds{40});
				}
				if (!stop.stop_requested()) {
					auto const _ = send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
				}
			} else {
				for (char const byte: std::string_view{"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"}) {
					if (stop.stop_requested() || !send(std::string_view{&byte, 1})) {
						return;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds{20});
				}
			}
		}};
	}
	~TricklingClientHeaderPeer() {
		worker_.request_stop();
		auto const fd = connected_.load();
		if (fd >= 0) {
			auto const _ = ::shutdown(fd, SHUT_RDWR);
		}
		auto const _ = ::shutdown(listener_.fd(), SHUT_RDWR);
		if (worker_.joinable()) {
			worker_.join();
		}
	}
	[[nodiscard]] std::uint16_t port() const noexcept { return port_; }
};

}
TEST_CASE(
	"http clients share a precise response header deadline across fragments and informational responses") {
	for (bool tls: {false, true}) {
		for (bool informational: {false, true}) {
			for (bool asynchronous: {false, true}) {
				CAPTURE(tls, informational, asynchronous);
				TricklingClientHeaderPeer server{tls, informational};
				HttpClientOptions options{};
				options.verify_peer = false;
				HttpClient client{options};
				auto request =
					chttp::ClientRequest::get(std::format("{}://127.0.0.1:{}/", tls ? "https" : "http", server.port()))
						.timeouts({.first_byte = std::chrono::milliseconds{100}})
						.build();
				auto const started = std::chrono::steady_clock::now();
				auto result =
					asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
				auto const elapsed = std::chrono::steady_clock::now() - started;
				REQUIRE_FALSE(result);
				CHECK(result.error().kind == (asynchronous ? HttpErrorKind::read : HttpErrorKind::timeout));
				if (asynchronous) {
					CHECK(result.error().os_errno == ETIMEDOUT);
				}
				CHECK(result.error().phase == chttp::HttpPhase::first_byte);
				CHECK(elapsed < std::chrono::milliseconds{600});
			}
		}
	}
}
#endif

TEST_CASE(
	"http clients return protocol errors for oversized resolved redirects") {
	for (bool const long_base: {false, true}) {
		auto const path = long_base ? "/" + std::string(4000, 'b') + "/source" : "/source";
		auto const location = std::string(long_base ? 5000 : 8193, 'a');
		chttp::Router router;
		router.get(path, [location](chttp::RequestView const &) { return chttp::Response::redirect(location); });
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const request = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}{}", server.port(), path))
								 .follow_redirects()
								 .build();
		for (bool const asynchronous: {false, true}) {
			HttpClient client;
			auto const result =
				asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE_FALSE(result);
			CHECK(result.error().kind == HttpErrorKind::protocol);
			CHECK(result.error().message.find("redirect URL") != std::string::npos);
		}
	}
}
#if CONFLUX_HAS_TLS
TEST_CASE(
	"http clients accept maximum timeout budgets without overflowing phase deadlines") {
	for (bool const tls: {false, true}) {
		auto cfg = mw_config();
		if (tls) {
			configure_test_tls(cfg);
		}
		chttp::Router router;
		router.get("/large-budget", [](chttp::RequestView const &) {
			return chttp::Response::text(std::string(8192, 'x'));
		});
		ScopedTestServer server{cfg, std::move(router)};
		auto const maximum = std::chrono::milliseconds::max();
		auto const request = chttp::ClientRequest::get(
								 std::format("{}://localhost:{}/large-budget", tls ? "https" : "http", server.port()))
								 .timeouts(
									 {.resolve = maximum,
									  .connect = maximum,
									  .tls = maximum,
									  .write = maximum,
									  .first_byte = maximum,
									  .between_bytes = maximum})
								 .build();
		for (bool const asynchronous: {false, true}) {
			HttpClientOptions options{};
			options.verify_peer = false;
			HttpClient client{options};
			auto const result =
				asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			REQUIRE(result);
			CHECK(result->body == std::string(8192, 'x'));
		}
	}
}
#endif

namespace {

void verify_blocking_body_deadlines(
	bool streaming) {
	for (bool const tls: {false, true}) {
		for (std::string_view framing:
			 {"Content-Length: 5\r\n", "Transfer-Encoding: chunked\r\n", "Connection: close\r\n"}) {
			{
				auto head = std::string{"HTTP/1.1 200 OK\r\n"} + std::string{framing} + "\r\n";
				head += framing.starts_with("Transfer-Encoding") ? "5\r\nx" : "x";
				TricklingClientHeaderPeer server{tls, false, std::move(head)};
				HttpClientOptions options{};
				options.verify_peer = false;
				HttpClient client{options};
				auto request =
					chttp::ClientRequest::get(std::format("{}://127.0.0.1:{}/", tls ? "https" : "http", server.port()))
						.timeouts({.between_bytes = std::chrono::milliseconds{100}})
						.build();
				if (streaming) {
					auto result = client.blocking_send_streaming(request, [](std::string_view) { return true; });
					REQUIRE_FALSE(result);
					CHECK(result.error().kind == HttpErrorKind::timeout);
					CHECK(result.error().phase == chttp::HttpPhase::between_bytes);
					CHECK(result.error().os_errno == ETIMEDOUT);
				} else {
					auto result = client.blocking_send(request);
					REQUIRE_FALSE(result);
					CHECK(result.error().kind == HttpErrorKind::timeout);
					CHECK(result.error().phase == chttp::HttpPhase::between_bytes);
					CHECK(result.error().os_errno == ETIMEDOUT);
				}
			}
		}
	}
}

}
TEST_CASE(
	"blocking buffered HTTP body deadlines classify every framing as timeout") {
	verify_blocking_body_deadlines(false);
}
TEST_CASE(
	"blocking streaming HTTP body deadlines classify every framing as timeout") {
	verify_blocking_body_deadlines(true);
}

TEST_CASE(
	"TLS peer closure preserves default SIGPIPE process behavior") {
	if (std::getenv("CONFLUX_HTTP_SIGPIPE_PROBE") != nullptr) {
		std::array<int, 2> descriptors{};
		REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors.data()) == 0);
		conflux::file_io_sync::UniqueFd socket{descriptors[0]};
		conflux::file_io_sync::UniqueFd peer{descriptors[1]};
		peer.reset();
		conflux::net_tls::TlsContext context;
		context.disable_verify();
		conflux::net_tls::TlsStream stream{context, socket.fd()};
		REQUIRE_FALSE(stream.handshake_connect(1));
		stream.shutdown_safe();
		return;
	}
	posix_spawnattr_t attributes{};
	REQUIRE(::posix_spawnattr_init(&attributes) == 0);
	sigset_t signals{};
	CHECK(::sigemptyset(&signals) == 0);
	CHECK(::sigaddset(&signals, SIGPIPE) == 0);
	CHECK(::posix_spawnattr_setsigdefault(&attributes, &signals) == 0);
	CHECK(::sigemptyset(&signals) == 0);
	CHECK(::posix_spawnattr_setsigmask(&attributes, &signals) == 0);
	CHECK(::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK) == 0);
	char executable[] = "/proc/self/exe";
	char filter[] = "TLS peer closure preserves default SIGPIPE process behavior";
	std::array<char *, 3> arguments{executable, filter, nullptr};
	std::vector<char *> environment;
	for (auto current = ::environ; *current != nullptr; ++current) {
		environment.push_back(*current);
	}
	char probe[] = "CONFLUX_HTTP_SIGPIPE_PROBE=1";
	environment.push_back(probe);
	environment.push_back(nullptr);
	pid_t child{};
	auto const spawned = ::posix_spawn(&child, executable, nullptr, &attributes, arguments.data(), environment.data());
	CHECK(::posix_spawnattr_destroy(&attributes) == 0);
	REQUIRE(spawned == 0);
	int status{};
	auto const completed = wait_until(
		[&] { return ::waitpid(child, &status, WNOHANG) == child; },
		std::chrono::seconds{5},
		std::chrono::milliseconds{1});
	if (!completed) {
		CHECK(::kill(child, SIGKILL) == 0);
		CHECK(::waitpid(child, &status, 0) == child);
	}
	REQUIRE(completed);
	REQUIRE(WIFEXITED(status));
	CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE(
	"http clients validate control bytes in response reason phrases") {
	for (bool const asynchronous: {false, true}) {
		for (unsigned const byte: std::views::iota(0U, 32U)) {
			if (byte == '\t') {
				continue;
			}
			CAPTURE(asynchronous, byte);
			std::string reason{"before"};
			reason += static_cast<char>(byte);
			reason += "after";
			auto const result = blocking_raw_response(
				std::format("HTTP/1.1 200 {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", reason),
				asynchronous);
			REQUIRE_FALSE(result);
			CHECK(result.error().kind == HttpErrorKind::protocol);
		}
		auto const deleted = blocking_raw_response(
			"HTTP/1.1 200 before\x7f"
			"after\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
			asynchronous);
		REQUIRE_FALSE(deleted);
		CHECK(deleted.error().kind == HttpErrorKind::protocol);
		for (std::string_view const reason: {std::string_view{}, std::string_view{"okay\t\x80\xff"}}) {
			auto const result = blocking_raw_response(
				std::format("HTTP/1.1 200 {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", reason),
				asynchronous);
			REQUIRE(result);
			CHECK(result->head.status_text == reason);
		}
	}
}

TEST_CASE(
	"http clients remove response field boundary OWS and preserve interior bytes",
	"[http.client][review-regression]") {
	for (bool const asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		auto const result = blocking_raw_response(
			"HTTP/1.1 200  \tokay \t \r\n"
			"Content-Length: \t 2 \t \r\n"
			"Connection: \t close \t \r\n"
			"Content-Type: \t text/plain \t \r\n"
			"X-Both: \t first\t second  \t \r\n"
			"X-Quoted: \t \" left \t right \" \t \r\n"
			"X-Empty: \t \t \r\n"
			"X-Empty-Plain:\r\n"
			"X-Repeated: \t first \t \r\n"
			"x-repeated:\t second\t \r\n"
			"Set-Cookie: \t sid=abc; Path=/ \t \r\n"
			"Set-Cookie:\t theme=dark; Path=/\t \r\n\r\nok",
			asynchronous);
		REQUIRE(result);
		CHECK(result->body == "ok");
		CHECK(result->head.status_text == " \tokay \t ");
		CHECK(result->head.headers.header_value("content-type") == "text/plain");
		CHECK(result->head.headers.header_value("x-both") == "first\t second");
		CHECK(result->head.headers.header_value("x-quoted") == "\" left \t right \"");
		CHECK(result->head.headers.header_count("x-empty") == 1);
		CHECK(result->head.headers.header_value("x-empty").empty());
		CHECK(result->head.headers.header_count("x-empty-plain") == 1);
		CHECK(result->head.headers.header_value("x-empty-plain").empty());
		auto const repeated = result->head.headers.values("x-repeated");
		REQUIRE(repeated.size() == 2);
		CHECK(repeated[0] == "first");
		CHECK(repeated[1] == "second");
		REQUIRE(result->head.set_cookies.size() == 2);
		CHECK(result->head.set_cookies[0] == "sid=abc; Path=/");
		CHECK(result->head.set_cookies[1] == "theme=dark; Path=/");

		auto const chunked = blocking_raw_response(
			"HTTP/1.1 200 OK\r\nTransfer-Encoding: \t chunked \t \r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\n\r\n",
			asynchronous);
		REQUIRE(chunked);
		CHECK(chunked->body == "ok");
	}
}

TEST_CASE(
	"http clients follow relative and absolute Locations surrounded by OWS",
	"[http.client][review-regression]") {
	ensure_client_server();
	for (bool const asynchronous: {false, true}) {
		for (bool const absolute: {false, true}) {
			CAPTURE(asynchronous, absolute);
			auto const location =
				absolute ? std::format("http://127.0.0.1:{}/api/ping", g_client_port) : std::string{"../next?key=1"};
			auto const result = blocking_raw_response(
				std::format(
					"HTTP/1.1 302 Found\r\nLocation: \t {} \t \r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
					location),
				asynchronous,
				true);
			REQUIRE(result);
			CHECK(result->head.status == 200);
			CHECK(result->body == (absolute ? R"({"status":"ok"})" : "followed"));
		}
	}
}

TEST_CASE(
	"http clients reject response field controls before trimming OWS",
	"[http.client][review-regression]") {
	for (bool const asynchronous: {false, true}) {
		for (unsigned const byte: std::views::iota(0U, 128U)) {
			if (byte == '\t' || (byte >= 0x20U && byte != 0x7fU)) {
				continue;
			}
			CAPTURE(asynchronous, byte);
			std::string value{" \t"};
			value += static_cast<char>(byte);
			value += "inside";
			value += static_cast<char>(byte);
			value += "\t ";
			auto const result = blocking_raw_response(
				std::format(
					"HTTP/1.1 200 OK\r\nX-Invalid: {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
					value),
				asynchronous);
			REQUIRE_FALSE(result);
			CHECK(result.error().kind == HttpErrorKind::protocol);
		}
	}
}

TEST_CASE(
	"http clients satisfy required lengths for empty POST PUT and PATCH requests",
	"[http.client][review-regression]") {
	constexpr std::array<std::string_view, 8>
		methods{"POST", "PUT", "PATCH", "GET", "HEAD", "DELETE", "OPTIONS", "post"};
	chttp::Router upstream;
	auto require_length = [](chttp::RequestView const &req) {
		bool const requires_length =
			!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH";
		auto const expected = requires_length ? std::format("{}", req.body.size()) : std::string{};
		if (req.headers.header_count("content-length") != (requires_length ? 1U : 0U)
			|| req.headers.header_value("content-length") != expected
			|| req.headers.header_count("transfer-encoding") != 0) {
			return chttp::Response::text("Length Required", 411);
		}
		auto response = chttp::Response::text(std::string{req.body});
		response.headers["X-Observed-Content-Length"] = requires_length ? expected : "absent";
		response.headers["X-Observed-Method"] = std::string{req.method};
		return response;
	};
	for (auto const method: methods) {
		upstream.add(method, "/length", require_length);
	}
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	for (bool const asynchronous: {false, true}) {
		for (auto const method: methods) {
			for (std::string_view const body_mode: {"unset", "empty", "payload"}) {
				CAPTURE(asynchronous, method, body_mode);
				HttpClientOptions options{};
				options.default_headers.append("CoNtEnT-LeNgTh", "999");
				HttpClient client{std::move(options)};
				auto builder =
					chttp::ClientRequest::method(method, std::format("http://127.0.0.1:{}/length", origin.port()));
				chttp::HttpFields caller_headers{true};
				caller_headers.append("Content-Length", "777");
				caller_headers.append("content-length", "888");
				builder.headers(caller_headers);
				std::string const payload = body_mode == "payload" ? std::string{"a\0b", 3} : std::string{};
				if (body_mode != "unset") {
					builder.body(payload);
				}
				auto const request = std::move(builder).build();
				auto const result =
					asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
				REQUIRE(result);
				CHECK(result->head.status == 200);
				bool const requires_length =
					!payload.empty() || method == "POST" || method == "PUT" || method == "PATCH";
				auto const expected = requires_length ? std::format("{}", payload.size()) : std::string{"absent"};
				CHECK(result->head.headers.header_value("x-observed-content-length") == expected);
				CHECK(result->head.headers.header_value("x-observed-method") == method);
				CHECK(result->body == (method == "HEAD" ? std::string{} : payload));
			}
		}
	}
}

TEST_CASE(
	"http clients report invalid followed redirect targets consistently",
	"[http.client][review-regression]") {
	for (bool const asynchronous: {false, true}) {
		for (std::string_view const location:
			 {"http://[bad]/next",
			  "http://valid.test:bad/next",
			  "http:///next",
			  "//[bad]/next",
			  "//valid.test:bad/next",
			  "http://bad%xx/next",
			  "ftp://valid.test/next",
			  "/bad path"}) {
			for (bool const follow: {false, true}) {
				CAPTURE(asynchronous, location, follow);
				auto const result = blocking_raw_response(
					std::format(
						"HTTP/1.1 302 Found\r\nLocation: {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
						location),
					asynchronous,
					follow);
				if (follow) {
					REQUIRE_FALSE(result);
					CHECK(result.error().kind == HttpErrorKind::protocol);
					CHECK(result.error().phase == chttp::HttpPhase::first_byte);
					CHECK(result.error().os_errno == 0);
					CHECK(result.error().message.starts_with("invalid redirect URL"));
				} else {
					REQUIRE(result);
					CHECK(result->head.status == 302);
					CHECK(result->head.headers.header_value("location") == location);
				}
			}
		}
	}
}
