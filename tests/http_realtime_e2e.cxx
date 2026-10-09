#include <catch2/catch_test_macros.hpp>

#include <conflux/detail/discard.hxx>

#include <sys/socket.h>

import std;
import conflux.net.app.defer;
import conflux.net.config;
import conflux.net.http.realtime;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using namespace conflux::tests;
using conflux::work::WorkPool;
using conflux::work::WorkPoolOptions;

namespace {

std::uint16_t g_realtime_port = 0;

void ensure_realtime_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		cfg.defer_taskrun = true;

		conflux::http::Router router;
		auto defer_ok_pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 1, .max_inject_queue = 16});
		auto defer_full_pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 1});
		defer_full_pool->stop();
		router.get("/api/defer-ok", [defer_ok_pool](conflux::http::OwnedRequest const &) {
			return conflux::http::defer(defer_ok_pool, [] {
				return conflux::http::Response::json(R"({"defer":"ok"})");
			});
		});
		router.get("/api/defer-full", [defer_full_pool](conflux::http::OwnedRequest const &) {
			return conflux::http::defer(defer_full_pool, [] {
				return conflux::http::Response::json(R"({"defer":"unreachable"})");
			});
		});
		router.sse(
			"/events",
			[](conflux::http::OwnedRequest const &, std::shared_ptr<conflux::http::SseChannel> const &ch) {
				auto _ = ch->send("data: event1\n\n");
				CONFLUX_DISCARD(ch->send("data: event2\n\n"));
				CONFLUX_DISCARD(ch->send("data: event3\n\n"));
				ch->close();
			});
		router.sse(
			"/events/{name}",
			[](conflux::http::OwnedRequest const &req, std::shared_ptr<conflux::http::SseChannel> const &ch) {
				auto _ = ch->send(std::format("data: hello {}\n\n", req.params["name"]));
				ch->close();
			});

		g_realtime_port = test_servers().start(cfg, std::move(router));
	});
}

std::string realtime_get(
	std::string_view path) {
	ensure_realtime_server();
	return conflux::tests::http_get_on(g_realtime_port, path);
}

std::string realtime_sse_get(
	std::string_view path) {
	ensure_realtime_server();

	LocalTcpClient client{g_realtime_port};
	auto req_str = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\nAccept: text/event-stream\r\n\r\n", path);
	auto _ = client.send(req_str);
	client.set_recv_timeout(std::chrono::seconds{5});
	return client.read_until_close();
}

std::string_view response_body(
	std::string_view response) {
	auto body_start = response.find("\r\n\r\n");
	REQUIRE(body_start != std::string_view::npos);
	return response.substr(body_start + 4);
}

} // namespace

TEST_CASE(
	"GET /api/defer-ok returns deferred payload") {
	auto resp = realtime_get("/api/defer-ok");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find(R"("defer":"ok")") != std::string::npos);
}

TEST_CASE(
	"GET /api/defer-full returns queue-full error") {
	auto resp = realtime_get("/api/defer-full");
	REQUIRE(resp.starts_with("HTTP/1.1 500 Internal Server Error"));
	REQUIRE(resp.find("offload queue full") != std::string::npos);
}

TEST_CASE(
	"SSE /events returns text/event-stream") {
	auto resp = realtime_sse_get("/events");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Content-Type: text/event-stream") != std::string::npos);
}

TEST_CASE(
	"SSE /events streams all 3 events") {
	auto resp = realtime_sse_get("/events");
	auto body = response_body(resp);
	REQUIRE(body.find("data: event1") != std::string_view::npos);
	REQUIRE(body.find("data: event2") != std::string_view::npos);
	REQUIRE(body.find("data: event3") != std::string_view::npos);
}

TEST_CASE(
	"SSE /events/{name} captures param") {
	auto resp = realtime_sse_get("/events/alice");
	auto body = response_body(resp);
	REQUIRE(body.find("data: hello alice") != std::string_view::npos);
}

TEST_CASE(
	"SSE overflow policies retain queued events when rejecting oversized frames",
	"[sse][http.pressure]") {
	constexpr auto queued_frame = std::string_view{"data: old\n\n"};
	constexpr auto replacement_frame = std::string_view{"data: new\n\n"};
	constexpr auto oversized_frame = std::string_view{"data: oversized\n\n"};
	struct Scenario {
		conflux::http::SseOverflowPolicy policy;
		std::string_view incoming_frame;
		std::string_view expected_frame;
		bool incoming_enqueued;
		std::uint64_t dropped_newest;
		std::uint64_t dropped_oldest;
	};
	constexpr std::array scenarios{
		Scenario{
				 .policy = conflux::http::SseOverflowPolicy::DropOldest,
				 .incoming_frame = oversized_frame,
				 .expected_frame = queued_frame,
				 .incoming_enqueued = false,
				 .dropped_newest = 1,
				 .dropped_oldest = 0},
		Scenario{
				 .policy = conflux::http::SseOverflowPolicy::DropNewest,
				 .incoming_frame = oversized_frame,
				 .expected_frame = queued_frame,
				 .incoming_enqueued = false,
				 .dropped_newest = 1,
				 .dropped_oldest = 0},
		Scenario{
				 .policy = conflux::http::SseOverflowPolicy::DropOldest,
				 .incoming_frame = replacement_frame,
				 .expected_frame = replacement_frame,
				 .incoming_enqueued = true,
				 .dropped_newest = 0,
				 .dropped_oldest = 1},
		Scenario{
				 .policy = conflux::http::SseOverflowPolicy::DropNewest,
				 .incoming_frame = replacement_frame,
				 .expected_frame = queued_frame,
				 .incoming_enqueued = false,
				 .dropped_newest = 1,
				 .dropped_oldest = 0}
    };
	struct SendState {
		std::atomic<bool> initial_enqueued{};
		std::atomic<bool> incoming_enqueued{};
	};
	for (auto const &scenario: scenarios) {
		CAPTURE(scenario.policy, scenario.incoming_frame);
		auto channel = std::make_shared<conflux::http::SseChannel>(queued_frame.size(), scenario.policy);
		auto state = std::make_shared<SendState>();
		auto cfg = mw_config();
		cfg.request_timeout_ms = 0;
		cfg.tls_sniff_timeout_ms = 0;
		conflux::http::Router router;
		router.get("/events", [channel, state, queued_frame, scenario](conflux::http::RequestView const &) {
			state->initial_enqueued.store(channel->send_view(queued_frame));
			state->incoming_enqueued.store(channel->send_view(scenario.incoming_frame));
			channel->close();
			return conflux::http::Response::sse(channel);
		});
		ScopedTestServer server{cfg, std::move(router)};
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{5});
		REQUIRE(client.send("GET /events HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n") > 0);
		auto const response = read_until_close_with_state(client.fd());
		REQUIRE(response.end == SocketReadEnd::eof);
		REQUIRE(response.bytes.starts_with("HTTP/1.1 200 OK\r\n"));
		CHECK(response.bytes.find("Content-Type: text/event-stream\r\n") != std::string::npos);
		CHECK(
			response_body(response.bytes)
			== std::format("{:x}\r\n{}\r\n0\r\n\r\n", scenario.expected_frame.size(), scenario.expected_frame));
		CHECK(state->initial_enqueued.load());
		CHECK(state->incoming_enqueued.load() == scenario.incoming_enqueued);
		CHECK(channel->dropped_count() == 1);
		auto const metrics = channel->pressure_metrics();
		CHECK(metrics.dropped_newest == scenario.dropped_newest);
		CHECK(metrics.dropped_oldest == scenario.dropped_oldest);
		CHECK(metrics.disconnected_for_pressure == 0);
	}
}

TEST_CASE(
	"throwing SSE handlers close their streams and report the original exception",
	"[sse][http.lifecycle]") {
	struct FailureState {
		std::atomic<unsigned> closes{};
		std::atomic<unsigned> exceptions{};
		std::atomic<bool> original_exception{};
		std::atomic<bool> event_enqueued{};
	};
	for (bool const emit_event: {false, true}) {
		CAPTURE(emit_event);
		auto state = std::make_shared<FailureState>();
		WorkPoolOptions pool_options{.threads = 1};
		pool_options.raw_exception_sink = [state](std::exception_ptr error) {
			try {
				std::rethrow_exception(error);
			} catch (std::runtime_error const &exception) {
				state->original_exception.store(std::string_view{exception.what()} == "SSE handler failure");
			} catch (...) { state->original_exception.store(false); }
			state->exceptions.fetch_add(1);
		};
		auto pool = std::make_shared<WorkPool>(std::move(pool_options));
		auto cfg = mw_config();
		cfg.request_timeout_ms = 0;
		cfg.tls_sniff_timeout_ms = 0;
		conflux::http::Router router;
		router.set_work_pool(pool);
		router.sse(
			"/events",
			[state, emit_event](
				conflux::http::RequestView const &,
				std::shared_ptr<conflux::http::SseChannel> const &channel) {
				channel->on_close([state] { state->closes.fetch_add(1); });
				if (emit_event) {
					state->event_enqueued.store(channel->send_event("message", "before failure"));
				}
				throw std::runtime_error{"SSE handler failure"};
			});
		router.get("/healthy", [](conflux::http::RequestView const &) {
			return conflux::http::Response::text("healthy");
		});
		ScopedTestServer server{cfg, std::move(router)};
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{5});
		REQUIRE(client.send("GET /events HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n") > 0);
		auto const response = read_until_close_with_state(client.fd());
		REQUIRE(response.end == SocketReadEnd::eof);
		REQUIRE(response.bytes.starts_with("HTTP/1.1 200 OK\r\n"));
		CHECK(response.bytes.find("Transfer-Encoding: chunked\r\n") != std::string::npos);
		auto const body = response_body(response.bytes);
		REQUIRE(body.ends_with("0\r\n\r\n"));
		if (emit_event) {
			CHECK(state->event_enqueued.load());
			CHECK(body == "25\r\nevent: message\ndata: before failure\n\n\r\n0\r\n\r\n");
		} else {
			CHECK(body == "0\r\n\r\n");
		}
		REQUIRE(wait_until([&] { return state->exceptions.load() == 1; }));
		CHECK(state->original_exception.load());
		CHECK(state->closes.load() == 1);
		auto const healthy = http_get_on(server.port(), "/healthy");
		CHECK(healthy.starts_with("HTTP/1.1 200 OK\r\n"));
		CHECK(response_body(healthy) == "healthy");
		server.stop();
		CHECK(state->closes.load() == 1);
		CHECK(state->exceptions.load() == 1);
	}
}

TEST_CASE(
	"WebSocket upgrade performs handshake, echoes text frames, closes cleanly") {
	auto cfg = mw_config();
	cfg.defer_taskrun = true;

	conflux::http::Router router;
	router.ws("/ws", [](conflux::http::OwnedRequest const &, conflux::http::WsConn &ws) {
		while (auto frame = ws.recv()) {
			if (frame->opcode == conflux::http::WsConn::Opcode::Text) {
				if (!ws.send_text(frame->payload)) {
					break;
				}
			}
		}
	});

	ScopedTestServer srv{cfg, std::move(router)};
	LocalTcpClient client{srv.port()};

	std::string_view const ws_key = "dGhlIHNhbXBsZSBub25jZQ==";
	auto upgrade_req = std::format(
		"GET /ws HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: {}\r\n"
		"Sec-WebSocket-Version: 13\r\n\r\n",
		ws_key);
	auto _ = client.send(upgrade_req);

	std::array<char, 4096> buf{};
	auto n = ::recv(client.fd(), buf.data(), buf.size(), 0);
	REQUIRE(n > 0);
	std::string_view const resp{buf.data(), static_cast<std::size_t>(n)};
	REQUIRE(resp.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
	REQUIRE(resp.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string_view::npos);

	std::array<std::uint8_t, 4> const mask = {0x01, 0x02, 0x03, 0x04};
	std::string_view const msg = "hello";
	std::array<std::uint8_t, 11> tx_frame{};
	tx_frame[0] = 0x81;
	tx_frame[1] = 0x80 | 0x05;
	tx_frame[2] = mask[0];
	tx_frame[3] = mask[1];
	tx_frame[4] = mask[2];
	tx_frame[5] = mask[3];
	for (std::size_t i = 0; i < msg.size(); ++i) {
		tx_frame[6 + i] = static_cast<std::uint8_t>(msg[i]) ^ mask[i & 3];
	}
	_ = ::send(client.fd(), tx_frame.data(), tx_frame.size(), 0);

	std::array<std::uint8_t, 64> rx_buf{};
	auto rn = ::recv(client.fd(), rx_buf.data(), rx_buf.size(), 0);
	REQUIRE(rn >= 7);
	REQUIRE(rx_buf[0] == 0x81);
	REQUIRE((rx_buf[1] & 0x80U) == 0U);
	REQUIRE((rx_buf[1] & 0x7FU) == 5U);
	std::string echo{reinterpret_cast<char const *>(rx_buf.data() + 2), 5};
	REQUIRE(echo == "hello");

	std::uint16_t const status = 1000;
	std::array<std::uint8_t, 8> close_frame{};
	close_frame[0] = 0x88;
	close_frame[1] = 0x80 | 0x02;
	close_frame[2] = 0xAA;
	close_frame[3] = 0xBB;
	close_frame[4] = 0xCC;
	close_frame[5] = 0xDD;
	close_frame[6] = static_cast<std::uint8_t>((status >> 8) ^ close_frame[2]);
	close_frame[7] = static_cast<std::uint8_t>((status & 0xFF) ^ close_frame[3]);
	_ = ::send(client.fd(), close_frame.data(), close_frame.size(), 0);

	std::this_thread::sleep_for(std::chrono::milliseconds(200));

	srv.stop();
}

TEST_CASE(
	"SseBroadcaster: subscriber_count tracks subscriptions") {
	conflux::http::SseBroadcaster bc;
	REQUIRE(bc.subscriber_count() == 0);
	auto ch1 = bc.subscribe();
	REQUIRE(bc.subscriber_count() == 1);
	auto ch2 = bc.subscribe();
	REQUIRE(bc.subscriber_count() == 2);
}

TEST_CASE(
	"SseBroadcaster: stale subscriber is evicted on broadcast") {
	conflux::http::SseBroadcaster bc;
	{
		auto ch = bc.subscribe();
		REQUIRE(bc.subscriber_count() == 1);
	}
	bc.broadcast_data("ping");
	REQUIRE(bc.subscriber_count() == 0);
}
