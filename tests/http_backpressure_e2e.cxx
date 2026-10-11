// Plain TU: raw socket e2e coverage for bounded lifecycle/backpressure paths.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>

import std;
import conflux.net.config;
import conflux.net.http.realtime;
import conflux.net.http_server;
import conflux.net.router;
import conflux.tests.support;

using namespace conflux::tests;
namespace chttp = conflux::http;
namespace {

chttp::Config backpressure_cfg() {
	chttp::Config cfg = chttp::Config::test();
	cfg.rings = 1;
	cfg.ring_entries = 64;
	cfg.single_issuer = true;
	cfg.defer_taskrun = true;
	cfg.coop_taskrun = true;
	cfg.taskrun_flag = true;
	cfg.request_timeout_ms = 0;
	cfg.tls_sniff_timeout_ms = 0;
	cfg.fixed_buffer_slabs = 0;
	cfg.splice_pipe_pairs = 0;
	cfg.send_buffer_slabs = 0;
	return cfg;
}

void shrink_recv_buffer(
	int fd) {
	int size = 4096;
	(void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
}

} // namespace

TEST_CASE(
	"response-send occupancy rises under slow readers and returns to zero",
	"[http][e2e][backpressure][metrics]") {
	conflux::http::Router router;
	auto payload = std::make_shared<std::string>(8 * 1024 * 1024, 'q');
	router.get("/large", [payload](chttp::RequestView const &) { return chttp::Response::text(*payload); });
	ScopedTestServer srv{backpressure_cfg(), std::move(router)};
	LocalTcpClient first{srv.port()};
	LocalTcpClient second{srv.port()};
	int const receive_bytes = 4096;
	for (int fd: {first.fd(), second.fd()}) {
		REQUIRE(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_bytes, sizeof(receive_bytes)) == 0);
		std::string_view const request = "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n";
		REQUIRE(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
	}
	REQUIRE(wait_until([&] { return srv.metrics().pressure.response_sends_pending == 2; }, std::chrono::seconds{2}));
	CHECK(srv.metrics().pressure.response_sends_pending_high_water == 2);
	SECTION("peer disconnect") {
		first.close();
		second.close();
	}
	SECTION("forced drain") {
		auto const report = srv.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{0}});
		CHECK(report.deadline_hit);
	}
	REQUIRE(wait_until([&] { return srv.metrics().pressure.response_sends_pending == 0; }, std::chrono::seconds{2}));
	CHECK(srv.metrics().pressure.response_sends_pending_high_water == 2);
}

TEST_CASE(
	"drain force-closes live connections after deadline and records pressure metrics",
	"[http][e2e][backpressure]") {
	conflux::http::Router router;
	auto deferred = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{30});
	auto handler_started = std::make_shared<std::atomic_bool>(false);
	router.get("/pending", [deferred, handler_started](chttp::RequestView const &) {
		handler_started->store(true, std::memory_order_release);
		return chttp::Response::deferred(deferred);
	});
	ScopedTestServer srv{backpressure_cfg(), std::move(router)};

	LocalTcpClient client{srv.port()};
	client.set_recv_timeout(std::chrono::seconds{3});
	std::string_view const req = "GET /pending HTTP/1.1\r\nHost: localhost\r\n\r\n";
	REQUIRE(client.send(req, MSG_NOSIGNAL) == static_cast<ssize_t>(req.size()));
	REQUIRE(wait_until([&] { return handler_started->load(std::memory_order_acquire); }, std::chrono::seconds{2}));
	REQUIRE_FALSE(deferred->is_ready());

	auto const before = srv.metrics();
	auto report = srv.drain(
		chttp::DrainOptions{
			.deadline = std::chrono::milliseconds{0},
			.close_idle = false,
			.finish_requests = true,
		});
	CHECK(report.deadline_hit);

	auto const metrics = srv.metrics();
	CHECK(metrics.pressure.drain_started == before.pressure.drain_started + 1);
	CHECK(metrics.pressure.drain_deadline_hit == before.pressure.drain_deadline_hit + 1);
	CHECK(metrics.pressure.drain_forced_close == before.pressure.drain_forced_close + 1);
	auto const close_state = recv_close_state(client.fd());
	CHECK(is_socket_closed(close_state));
	client.close();
}

TEST_CASE(
	"drain closes an open SSE stream and records stream pressure metrics",
	"[http][e2e][backpressure][sse][lifecycle]") {
	conflux::http::Router router;
	router.get("/events/open", [](chttp::RequestView const &) {
		auto ch = std::make_shared<conflux::http::SseChannel>();
		(void)ch->send("data: open\n\n");
		return chttp::Response::sse(std::move(ch));
	});
	ScopedTestServer srv{backpressure_cfg(), std::move(router)};

	LocalTcpClient client{srv.port()};
	std::string_view const req = "GET /events/open HTTP/1.1\r\nHost: localhost\r\nAccept: text/event-stream\r\n\r\n";
	REQUIRE(client.send(req, MSG_NOSIGNAL) == static_cast<ssize_t>(req.size()));

	auto headers = client.read_headers();
	REQUIRE(headers.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(headers.find("Content-Type: text/event-stream") != std::string::npos);

	auto report = srv.drain(
		chttp::DrainOptions{
			.deadline = std::chrono::milliseconds{2000},
			.finish_requests = true,
			.finish_streams = false,
			.sse_policy = chttp::DrainStreamPolicy::close,
		});
	CHECK_FALSE(report.deadline_hit);
	CHECK(report.streams_closed >= 1);

	auto const metrics = srv.metrics();
	CHECK(metrics.pressure.drain_started >= 1);
	CHECK(metrics.pressure.connections_closed_for_pressure >= 1);
	client.close();
}

TEST_CASE(
	"websocket outbound send failure records pressure metric",
	"[http][e2e][backpressure][ws]") {
	conflux::http::Router router;
	auto handler_started = std::make_shared<std::atomic_bool>(false);
	router.ws("/ws", [handler_started](chttp::RequestView const &, conflux::http::WsConn &ws) {
		handler_started->store(true, std::memory_order_release);
		std::string payload(64 * 1024, 'w');
		for (int i = 0; i < 1024; ++i) {
			if (!ws.send_text(payload)) {
				return;
			}
		}
	});
	ScopedTestServer srv{backpressure_cfg(), std::move(router)};

	LocalTcpClient client{srv.port()};
	shrink_recv_buffer(client.fd());
	client.set_recv_timeout(std::chrono::seconds{3});
	std::string_view const req =
		"GET /ws HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		"Sec-WebSocket-Version: 13\r\n\r\n";
	REQUIRE(client.send(req, MSG_NOSIGNAL) == static_cast<ssize_t>(req.size()));
	auto headers = client.read_headers();
	REQUIRE(headers.starts_with("HTTP/1.1 101"));

	client.close();
	REQUIRE(wait_until(
		[&] { return srv.metrics().pressure.websocket_closed_for_pressure > 0; },
		std::chrono::seconds{2},
		std::chrono::milliseconds{10}));

	CHECK(handler_started->load(std::memory_order_acquire));
	srv.stop();
}
