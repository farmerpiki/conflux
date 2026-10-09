#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.http.extended;
import conflux.net.config;
import conflux.net.etag;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using conflux::http::Config;
using conflux::tests::read_one_response;
using conflux::tests::ScopedTestServer;

// ---------------------------------------------------------------------------
// C1: SseChannel bounded queue + overflow policies (unit tests, no server)
// ---------------------------------------------------------------------------

TEST_CASE(
	"SseChannel: DropNewest policy drops overflowing frames") {
	conflux::http::SseChannel ch{64, conflux::http::SseOverflowPolicy::DropNewest};
	// Each frame is 10 bytes; queue holds at most 64 bytes → 6 fit.
	for (int i = 0; i < 10; ++i) {
		std::string frame(10, 'x');
		[[maybe_unused]] auto const _ = ch.send(std::move(frame));
	}
	REQUIRE(ch.dropped_count() == 4);
	auto out = ch.drain();
	REQUIRE(out.size() == 60);
}
TEST_CASE(
	"SseChannel: DropOldest policy keeps newest frames") {
	conflux::http::SseChannel ch{30, conflux::http::SseOverflowPolicy::DropOldest};
	for (int i = 0; i < 5; ++i) {
		std::string frame(10, static_cast<char>('a' + i));
		[[maybe_unused]] auto const _ = ch.send(std::move(frame));
	}
	REQUIRE(ch.dropped_count() >= 2);
	auto out = ch.drain();
	// After overflow, the final 3 frames (cc…, dd…, ee…) should remain.
	REQUIRE(out.find("eeeeeeeeee") != std::string::npos);
	REQUIRE(out.find("aaaaaaaaaa") == std::string::npos);
}
TEST_CASE(
	"SseChannel: Disconnect policy closes on overflow") {
	conflux::http::SseChannel ch{20, conflux::http::SseOverflowPolicy::Disconnect};
	int closes{};
	ch.on_close([&] {
		++closes;
		CHECK_FALSE(ch.send("closed"));
	});
	REQUIRE(ch.send(std::string(10, 'x')));
	// Next send exceeds the cap → channel is closed; further sends return false.
	REQUIRE_FALSE(ch.send(std::string(20, 'y')));
	REQUIRE(ch.is_closed());
	ch.close();
	CHECK(closes == 1);
	REQUIRE_FALSE(ch.send(std::string(5, 'z')));
}
TEST_CASE(
	"SseChannel: send returns false after close") {
	conflux::http::SseChannel ch{4096};
	ch.close();
	REQUIRE_FALSE(ch.send("hello"));
}

TEST_CASE(
	"SseChannel: concurrent on_close callback can re-enter channel",
	"[sse][http.lifecycle]") {
	struct CallbackState {
		std::mutex mtx{};
		std::condition_variable cv{};
		bool callback_done{false};
		bool on_close_done{false};
		bool close_done{false};
	};

	auto ch = std::make_shared<conflux::http::SseChannel>();
	auto state = std::make_shared<CallbackState>();
	std::barrier start{3};

	std::thread registrar{[ch, state, &start] {
		start.arrive_and_wait();
		ch->on_close([ch, state] {
			(void)ch->send("after-close");
			{
				std::scoped_lock const lk{state->mtx};
				state->callback_done = true;
			}
			state->cv.notify_all();
		});
		{
			std::scoped_lock const lk{state->mtx};
			state->on_close_done = true;
		}
		state->cv.notify_all();
	}};

	std::thread closer{[ch, state, &start] {
		start.arrive_and_wait();
		ch->close();
		{
			std::scoped_lock const lk{state->mtx};
			state->close_done = true;
		}
		state->cv.notify_all();
	}};

	start.arrive_and_wait();

	bool callback_done = false;
	{
		std::unique_lock lk{state->mtx};
		callback_done = state->cv.wait_for(lk, std::chrono::seconds{5}, [&] {
			return state->callback_done && state->on_close_done && state->close_done;
		});
	}

	auto const completed = callback_done;
	if (!completed) {
		registrar.detach();
		closer.detach();
	}
	REQUIRE(completed);

	registrar.join();
	closer.join();
}
// ---------------------------------------------------------------------------
// C2: conflux::http::DeferredResponse timeout
// ---------------------------------------------------------------------------

TEST_CASE(
	"deferred response that never completes returns 504 after its deadline") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	cfg.ring_entries = 256;
	cfg.single_issuer = true;
	cfg.defer_taskrun = true;
	cfg.coop_taskrun = true;
	cfg.taskrun_flag = true;
	cfg.request_timeout_ms = 30000;

	conflux::http::Router router;
	// Handler returns a conflux::http::DeferredResponse with a 1-second deadline but never completes it.
	// The idle-timer sweeper should expire it with a 504 shortly after.
	router.get("/stuck", [](conflux::http::OwnedRequest const &) {
		auto d = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{1000});
		return conflux::http::Response::deferred(d);
	});

	ScopedTestServer srv{cfg, std::move(router)};
	std::uint16_t const p = srv.port();

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(p);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
	std::string_view const req = "GET /stuck HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	::send(fd, req.data(), req.size(), 0);

	auto const response = read_one_response(fd);
	::close(fd);
	REQUIRE(response.starts_with("HTTP/1.1 504"));
	srv.stop();
}
TEST_CASE(
	"deferred response that completes before its deadline returns the completed payload") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	cfg.ring_entries = 256;
	cfg.single_issuer = true;
	cfg.defer_taskrun = true;
	cfg.coop_taskrun = true;
	cfg.taskrun_flag = true;

	conflux::http::Router router;
	router.get("/fast", [](conflux::http::OwnedRequest const &) {
		auto d = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{10000});
		std::thread([d]() {
			std::this_thread::sleep_for(std::chrono::milliseconds{80});
			d->complete(conflux::http::Response::text("pong"));
		}).detach();
		return conflux::http::Response::deferred(d);
	});

	ScopedTestServer srv{cfg, std::move(router)};
	std::uint16_t const p = srv.port();

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(p);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
	std::string_view const req = "GET /fast HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	::send(fd, req.data(), req.size(), 0);

	auto const response = read_one_response(fd);
	::close(fd);
	REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(response.find("pong") != std::string::npos);
	srv.stop();
}

TEST_CASE(
	"deferred deadline expires with transport timeouts disabled") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	cfg.request_timeout_ms = 0;
	cfg.tls_sniff_timeout_ms = 0;
	conflux::http::Router router;
	router.get("/deadline", [](conflux::http::RequestView const &) {
		return conflux::http::Response::deferred(
			std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{100}));
	});
	ScopedTestServer server{cfg, std::move(router)};
	auto response = conflux::tests::http_get_on(server.port(), "/deadline");
	CHECK(response.starts_with("HTTP/1.1 504"));
}

TEST_CASE(
	"deferred SSE response installs channel and completes framing") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	conflux::http::Router router;
	router.get("/events", [](conflux::http::RequestView const &) {
		auto channel = std::make_shared<conflux::http::SseChannel>();
		auto const _ = channel->send("data: deferred-event\n\n");
		channel->close();
		auto deferred = std::make_shared<conflux::http::DeferredResponse>();
		deferred->complete(conflux::http::Response::sse(std::move(channel)));
		return conflux::http::Response::deferred(std::move(deferred));
	});
	ScopedTestServer server{cfg, std::move(router)};
	conflux::tests::LocalTcpClient client{server.port()};
	REQUIRE(client.send("GET /events HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") > 0);
	auto const response = client.read_until_close();
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response.find("deferred-event") != std::string::npos);
}

TEST_CASE(
	"deferred SQE pressure and disconnected requests do not affect replacement connections") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	cfg.ring_entries = 16;
	std::mutex mutex;
	std::vector<std::shared_ptr<conflux::http::DeferredResponse>> pending;
	conflux::http::Router router;
	router.get("/pending", [&](conflux::http::RequestView const &) {
		auto response = std::make_shared<conflux::http::DeferredResponse>();
		{
			std::scoped_lock lock{mutex};
			pending.push_back(response);
		}
		return conflux::http::Response::deferred(std::move(response));
	});
	router.get("/fresh", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.query["id"]});
	});
	ScopedTestServer server{cfg, std::move(router)};
	std::vector<std::unique_ptr<conflux::tests::LocalTcpClient>> clients;
	for (int i = 0; i < 48; ++i) {
		auto client = std::make_unique<conflux::tests::LocalTcpClient>(server.port());
		auto const sent = client->send("GET /pending HTTP/1.1\r\nHost: localhost\r\n\r\n");
		REQUIRE(sent > 0);
		clients.push_back(std::move(client));
	}
	REQUIRE(
		conflux::tests::wait_until(
			[&] {
				std::scoped_lock lock{mutex};
				return pending.size() == 48;
			},
			std::chrono::seconds{3},
			std::chrono::milliseconds{5}));
	clients.clear();
	{
		std::scoped_lock lock{mutex};
		for (auto const &response: pending) {
			response->complete(conflux::http::Response::text("old-response"));
		}
	}
	for (int i = 0; i < 32; ++i) {
		auto response = conflux::tests::http_get_on(server.port(), std::format("/fresh?id={}", i));
		auto const offset = response.find("\r\n\r\n");
		REQUIRE(offset != std::string::npos);
		CHECK(response.substr(offset + 4) == std::to_string(i));
	}
}

TEST_CASE(
	"SSE framing follows HTTP version for immediate and deferred responses") {
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	conflux::http::Router router;
	router.get("/events", [pool](conflux::http::RequestView const &request) {
		auto channel = std::make_shared<conflux::http::SseChannel>();
		auto deferred = request.query["later"] == "yes" ? std::make_shared<conflux::http::DeferredResponse>() : nullptr;
		if (!pool->enqueue([channel, deferred] {
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
				if (deferred) {
					deferred->complete(conflux::http::Response::sse(channel));
				}
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
				auto first = channel->send("data: first\n\n");
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
				auto second = channel->send("data: second\n\n");
				auto _ = first && second;
				channel->close();
			})) {
			return conflux::http::Response::internal_error();
		}
		return deferred ? conflux::http::Response::deferred(deferred) : conflux::http::Response::sse(channel);
	});
	ScopedTestServer server{conflux::tests::mw_config(), std::move(router)};
	for (std::string_view const version: {"HTTP/1.0", "HTTP/1.1"}) {
		for (std::string_view const later: {"no", "yes"}) {
			conflux::tests::LocalTcpClient client{server.port()};
			REQUIRE(
				client.send(
					std::format(
						"GET /events?later={} {}\r\nHost: localhost\r\nConnection: close\r\n\r\n",
						later,
						version))
				> 0);
			auto const response = client.read_until_close();
			REQUIRE(response.starts_with(std::format("{} 200", version)));
			auto const end = response.find("\r\n\r\n");
			REQUIRE(end != std::string::npos);
			auto const body = response.substr(end + 4);
			if (version == "HTTP/1.0") {
				CHECK(response.find("Transfer-Encoding:") == std::string::npos);
				CHECK(response.find("Content-Length:") == std::string::npos);
				CHECK(body == "data: first\n\ndata: second\n\n");
			} else {
				CHECK(response.find("Transfer-Encoding: chunked\r\n") != std::string::npos);
				CHECK(body.ends_with("0\r\n\r\n"));
				CHECK(body.find("data: first") != std::string::npos);
				CHECK(body.find("data: second") != std::string::npos);
			}
		}
	}
}

TEST_CASE(
	"deferred short deadlines expire promptly and reject late completion") {
	for (bool const transport_timer: {false, true}) {
		auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
		auto cfg = conflux::tests::mw_config();
		cfg.request_timeout_ms = transport_timer ? 5000 : 0;
		cfg.tls_sniff_timeout_ms = 0;
		conflux::http::Router router;
		router.get("/deadline", [pool](conflux::http::RequestView const &request) {
			auto response = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{20});
			if (request.query["complete"] == "yes") {
				if (!pool->enqueue([response] {
						std::this_thread::sleep_for(std::chrono::milliseconds{100});
						response->complete(conflux::http::Response::text("late"));
					})) {
					return conflux::http::Response::internal_error();
				}
			}
			return conflux::http::Response::deferred(response);
		});
		ScopedTestServer server{cfg, std::move(router)};
		for (std::string_view complete: {"no", "yes"}) {
			auto const started = std::chrono::steady_clock::now();
			auto const response =
				conflux::tests::http_get_on(server.port(), std::format("/deadline?complete={}", complete));
			CHECK(response.starts_with("HTTP/1.1 504"));
			CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{500});
		}
	}
}
TEST_CASE(
	"deferred late completion loses to its deadline before a transport waits") {
	auto response = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{1});
	std::this_thread::sleep_for(std::chrono::milliseconds{10});
	response->complete(conflux::http::Response::text("late"));
	auto const ready = response->take_ready();
	REQUIRE(ready.has_value());
	CHECK(ready->status == 504);
}

TEST_CASE(
	"shortening an active deferred deadline wakes the transport promptly") {
	for (bool const transform: {false, true}) {
		CAPTURE(transform);
		auto pending = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{5});
		auto entered = std::make_shared<std::atomic<bool>>(false);
		auto cfg = conflux::tests::mw_config();
		cfg.request_timeout_ms = 0;
		cfg.tls_sniff_timeout_ms = 0;
		conflux::http::Router router;
		if (transform) {
			router.use(conflux::http::etag_middleware());
			router.use(conflux::http::etag_middleware());
		}
		router.get("/shorten", [pending, entered](conflux::http::RequestView const &) {
			entered->store(true, std::memory_order_release);
			return conflux::http::Response::deferred(pending);
		});
		ScopedTestServer server{cfg, std::move(router)};
		std::jthread update{[pending, entered] {
			if (!conflux::tests::wait_until([&] { return entered->load(std::memory_order_acquire); })) {
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{30});
			pending->set_deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds{20});
		}};
		auto const started = std::chrono::steady_clock::now();
		auto const response = conflux::tests::http_get_on(server.port(), "/shorten");
		CHECK(response.starts_with("HTTP/1.1 504"));
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{500});
	}
}

TEST_CASE(
	"nested deferred deadlines survive middleware transforms and later shortening") {
	namespace root = conflux::work::root;
	struct NestedResponses {
		std::mutex mutex{};
		std::shared_ptr<conflux::http::DeferredResponse> outer;
		std::shared_ptr<conflux::http::DeferredResponse> middle;
		std::shared_ptr<conflux::http::DeferredResponse> inner;
	};
	for (std::string_view const nesting: {"ready", "later", "chain"}) {
		for (std::string_view const completion: {"never", "late", "shorten"}) {
			CAPTURE(nesting, completion);
			auto pending = std::make_shared<NestedResponses>();
			auto [control, cancellation] = root::make_task_control_source<conflux::http::Response>();
			auto cfg = conflux::tests::mw_config();
			cfg.request_timeout_ms = 0;
			cfg.tls_sniff_timeout_ms = 0;
			conflux::http::Router router;
			router.use(conflux::http::etag_middleware());
			router.use(conflux::http::etag_middleware());
			router.get("/nested", [pending, control, nesting, completion](conflux::http::RequestView const &) {
				auto outer = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{2});
				auto middle = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{2});
				auto inner = std::make_shared<conflux::http::DeferredResponse>(
					completion == "shorten" ? std::chrono::milliseconds{2000} : std::chrono::milliseconds{20});
				inner->attach_cancel(control);
				if (nesting == "ready") {
					outer->complete(conflux::http::Response::deferred(inner));
				} else if (nesting == "chain") {
					outer->complete(conflux::http::Response::deferred(middle));
				}
				{
					std::scoped_lock const lk{pending->mutex};
					pending->outer = outer;
					pending->middle = middle;
					pending->inner = inner;
				}
				return conflux::http::Response::deferred(std::move(outer));
			});
			router.get("/barrier", [](conflux::http::RequestView const &) {
				return conflux::http::Response::text("admitted");
			});
			ScopedTestServer server{cfg, std::move(router)};
			conflux::tests::LocalTcpClient client{server.port()};
			client.set_recv_timeout(std::chrono::seconds{5});
			auto const started = std::chrono::steady_clock::now();
			REQUIRE(client.send("GET /nested HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") > 0);
			REQUIRE(conflux::tests::wait_until([&] {
				std::scoped_lock const lk{pending->mutex};
				return pending->inner != nullptr;
			}));
			REQUIRE(conflux::tests::http_get_on(server.port(), "/barrier").ends_with("admitted"));
			std::shared_ptr<conflux::http::DeferredResponse> outer;
			std::shared_ptr<conflux::http::DeferredResponse> middle;
			std::shared_ptr<conflux::http::DeferredResponse> inner;
			{
				std::scoped_lock const lk{pending->mutex};
				outer = pending->outer;
				middle = pending->middle;
				inner = pending->inner;
			}
			if (nesting == "later") {
				outer->complete(conflux::http::Response::deferred(inner));
			} else if (nesting == "chain") {
				middle->complete(conflux::http::Response::deferred(inner));
			}
			if (completion == "shorten") {
				inner->set_deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds{20});
			}
			std::jthread late_completion{};
			if (completion == "late") {
				late_completion = std::jthread{[inner] {
					std::this_thread::sleep_for(std::chrono::milliseconds{750});
					inner->complete(conflux::http::Response::text("late"));
				}};
			}
			auto const response = client.read_until_close();
			CHECK(response.starts_with("HTTP/1.1 504"));
			CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{500});
			CHECK(control.cancel_requested());
			CHECK(control.cancellation_reason() == root::CancelReason::deadline);
			auto const _ = cancellation.try_set_cancelled(root::CancelReason::deadline);
		}
	}
}
