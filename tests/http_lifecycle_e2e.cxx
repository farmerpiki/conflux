#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <csignal>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.net.config;
import conflux.net.http_server;
import conflux.net.router;
import conflux.tests.support;

using conflux::http::Config;
using namespace conflux::tests;
namespace chttp = conflux::http;

namespace {

std::string response_body(
	std::string_view response) {
	auto const body_start = response.find("\r\n\r\n");
	REQUIRE(body_start != std::string_view::npos);
	return std::string{response.substr(body_start + 4)};
}

void sigpipe_test_handler(
	int) noexcept {}

} // namespace

TEST_CASE(
	"ephemeral listeners share their published port across rings") {
	bool attach_wq = false;
	SECTION("independent worker queues") {}
	SECTION("attached worker queues") {
		attach_wq = true;
	}
	auto cfg = mw_config();
	cfg.rings = 4;
	cfg.attach_wq = attach_wq;
	std::mutex handled_mu;
	std::set<std::thread::id> handled_by;
	chttp::Router router;
	router.get("/ping", [&](chttp::OwnedRequest const &) {
		std::scoped_lock const lock{handled_mu};
		handled_by.insert(std::this_thread::get_id());
		return chttp::Response::text("pong");
	});
	ScopedTestServer server{cfg, std::move(router)};
	auto const port = server.port();
	REQUIRE(wait_until(
		[&] {
			auto *entries = ::opendir("/proc/self/fd");
			REQUIRE(entries != nullptr);
			unsigned listeners = 0;
			while (auto *entry = ::readdir(entries)) {
				int fd = -1;
				std::string_view const name{entry->d_name};
				auto const parsed = std::from_chars(name.data(), name.data() + name.size(), fd);
				if (parsed.ec != std::errc{}) {
					continue;
				}
				int accepting = 0;
				socklen_t option_size = sizeof(accepting);
				if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &option_size) != 0 || accepting == 0) {
					continue;
				}
				sockaddr_in6 address{};
				socklen_t size = sizeof(address);
				if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size) == 0
					&& address.sin6_family == AF_INET6
					&& ntohs(address.sin6_port) == port) {
					++listeners;
				}
			}
			REQUIRE(::closedir(entries) == 0);
			return listeners == cfg.rings;
		},
		std::chrono::seconds{3}));
	for (unsigned i = 0; i < 128; ++i) {
		REQUIRE(http_get_on(port, "/ping", "Connection: close\r\n").starts_with("HTTP/1.1 200 "));
	}
	server.stop();
	std::scoped_lock const lock{handled_mu};
	CHECK(handled_by.size() > 1);
}

TEST_CASE(
	"ephemeral workers join when shutdown or startup failure precedes listener readiness") {
	bool fail_startup = false;
	SECTION("shutdown requested before run") {}
	SECTION("ring initialization fails") {
		fail_startup = true;
	}
	auto cfg = mw_config();
	cfg.rings = 4;
	cfg.attach_wq = true;
	if (fail_startup) {
		cfg.ring_entries = std::numeric_limits<unsigned>::max();
	}
	chttp::HttpServer server{cfg, chttp::Router{}};
	if (!fail_startup) {
		server.request_shutdown();
	}
	std::promise<chttp::RunStatus> result;
	auto done = result.get_future();
	std::jthread controller{[&](std::stop_token stop) {
		std::stop_callback const shutdown{stop, [&] { server.request_shutdown(); }};
		result.set_value(server.run());
	}};
	REQUIRE(done.wait_for(std::chrono::seconds{3}) == std::future_status::ready);
	CHECK(
		done.get() == (fail_startup ? chttp::RunStatus::fatal_internal_exception : chttp::RunStatus::stopped_normally));
}

TEST_CASE(
	"run preserves the process SIGPIPE disposition") {
	ScopedSignalHandler const signal_guard{SIGPIPE, sigpipe_test_handler};

	Config cfg = mw_config();
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });

	ScopedTestServer srv{cfg, std::move(router)};
	srv.stop();
	struct ::sigaction observed{};
	REQUIRE(::sigaction(SIGPIPE, nullptr, &observed) == 0);
	CHECK(observed.sa_handler == sigpipe_test_handler);
}

TEST_CASE(
	"observability hooks cannot be replaced while the server is running") {
	auto server = std::make_shared<chttp::HttpServer>(mw_config(), chttp::Router{});
	std::jthread controller{[server](std::stop_token stop) {
		std::stop_callback const shutdown{stop, [&] { server->request_shutdown(); }};
		auto _ = server->run();
	}};
	auto _ = server->port();

	CHECK_THROWS_AS(server->set_observability_hooks({}), std::logic_error);
	controller.request_stop();
}

TEST_CASE(
	"destroying a running server requests shutdown and waits for run exit") {
	auto server = std::make_unique<chttp::HttpServer>(mw_config(), chttp::Router{});
	auto *server_ptr = server.get();
	auto status = chttp::RunStatus::fatal_internal_exception;
	std::jthread controller{[&] { status = server_ptr->run(); }};
	auto _ = server->port();

	server.reset();
	controller.join();

	CHECK(status == chttp::RunStatus::stopped_normally);
}

TEST_CASE(
	"shutdown() stops run() and server becomes unreachable") {
	Config cfg{};
	cfg.port = 0;
	cfg.rings = 1;
	cfg.ring_entries = 256;
	cfg.single_issuer = true;
	cfg.defer_taskrun = true;
	cfg.coop_taskrun = true;
	cfg.taskrun_flag = true;

	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });

	ScopedTestServer srv{cfg, std::move(router)};
	std::uint16_t const port = srv.port();

	{
		int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
		std::string_view const req = "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
		::send(fd, req.data(), req.size(), 0);
		auto resp = read_one_response(fd);
		::close(fd);
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	}

	srv.stop();

	REQUIRE(wait_until(
		[&] {
			int const fd2 = ::socket(AF_INET, SOCK_STREAM, 0);
			REQUIRE(fd2 >= 0);
			sockaddr_in addr2{};
			addr2.sin_family = AF_INET;
			addr2.sin_port = htons(port);
			::inet_pton(AF_INET, "127.0.0.1", &addr2.sin_addr);
			int const conn_result = ::connect(fd2, reinterpret_cast<sockaddr *>(&addr2), sizeof(addr2));
			int const connect_errno = errno;
			::close(fd2);
			return conn_result < 0
				&& (connect_errno == ECONNREFUSED || connect_errno == ECONNRESET || connect_errno == ENOENT);
		},
		std::chrono::milliseconds{500},
		std::chrono::milliseconds{10}));
}

TEST_CASE(
	"idle connection is closed after request_timeout_ms") {
	Config cfg = mw_config();
	cfg.request_timeout_ms = 1500;

	conflux::http::Router router;
	router.get("/ok", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });

	ScopedTestServer srv{cfg, std::move(router)};
	auto const timeout_port = srv.port();

	LocalTcpClient client{timeout_port};
	std::this_thread::sleep_for(std::chrono::milliseconds{cfg.request_timeout_ms} + std::chrono::seconds{1});
	auto const close_state = recv_close_state(client.fd(), MSG_DONTWAIT);

	REQUIRE(is_socket_closed(close_state));

	auto resp = http_get_on(timeout_port, "/ok", "Connection: close\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));

	srv.stop();
}

TEST_CASE(
	"slow handler diagnostics: slow sync handler still serves response") {
	Config cfg = mw_config();
	cfg.slow_handler_diagnostics = true;
	cfg.slow_handler_warn_ms = 1;

	conflux::http::Router router;
	router.get("/slow", [](conflux::http::OwnedRequest const &) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		return conflux::http::Response::text("slow-ok");
	});

	ScopedTestServer srv{cfg, std::move(router)};
	auto const port = srv.port();

	auto const started = std::chrono::steady_clock::now();
	auto resp = http_get_on(port, "/slow");
	auto const elapsed_ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();

	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(response_body(resp) == "slow-ok");
	REQUIRE(elapsed_ms >= 10);

	srv.stop();
}

TEST_CASE(
	"drain closes idle keep-alive connection and reports idle close",
	"[http.lifecycle]") {
	Config cfg = mw_config();
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });

	ScopedTestServer srv{cfg, std::move(router)};
	LocalTcpClient client{srv.port()};
	auto _ = client.send("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Connection: keep-alive") != std::string::npos);

	auto report = srv.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{2000}});
	CHECK(report.accepted_before_stop >= 1);
	CHECK(report.idle_closed >= 1);
	CHECK_FALSE(report.deadline_hit);

	char probe{};
	CHECK(client.recv(&probe, 1) == 0);
	auto metrics = srv.metrics();
	CHECK(metrics.pressure.drain_started >= 1);
}

TEST_CASE(
	"drain stops new accepts",
	"[http.lifecycle]") {
	Config cfg = mw_config();
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });

	ScopedTestServer srv{cfg, std::move(router)};
	auto const port = srv.port();
	auto before = http_get_on(port, "/ping", "Connection: close\r\n");
	REQUIRE(before.starts_with("HTTP/1.1 200 OK"));

	auto report = srv.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{2000}});
	CHECK_FALSE(report.deadline_hit);

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	REQUIRE(fd >= 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	auto const rc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
	auto const connect_errno = errno;
	::close(fd);
	REQUIRE(rc < 0);
	bool const refused_or_reset =
		connect_errno == ECONNREFUSED || connect_errno == ECONNRESET || connect_errno == ENOENT;
	CHECK(refused_or_reset);
}

TEST_CASE(
	"drain lets in-flight response finish",
	"[http.lifecycle]") {
	Config cfg = mw_config();
	conflux::http::Router router;
	constexpr auto body_size = 512UZ * 1024UZ;
	router.get("/large", [](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::text(std::string(body_size, 'x'));
	});

	ScopedTestServer srv{cfg, std::move(router)};
	LocalTcpClient client{srv.port()};
	auto _ = client.send("GET /large HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
	auto headers = client.read_headers();
	REQUIRE(headers.starts_with("HTTP/1.1 200 OK"));

	std::string tail;
	std::jthread reader{[&] { tail = client.read_until_close(); }};
	auto report = srv.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{5000}, .finish_requests = true});
	reader.join();
	CHECK_FALSE(report.deadline_hit);
	auto resp = headers + tail;
	CHECK(resp.starts_with("HTTP/1.1 200 OK"));
	CHECK(resp.find(std::format("Content-Length: {}", body_size)) != std::string::npos);
	auto const header_end = resp.find("\r\n\r\n");
	REQUIRE(header_end != std::string::npos);
	auto const body = std::string_view{resp}.substr(header_end + 4);
	CHECK(body.size() == body_size);
	CHECK(std::ranges::all_of(body, [](char c) { return c == 'x'; }));
}

TEST_CASE(
	"drain deadline reports hit when idle close is disabled",
	"[http.lifecycle]") {
	Config cfg = mw_config();
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });

	ScopedTestServer srv{cfg, std::move(router)};
	LocalTcpClient client{srv.port()};
	auto _ = client.send("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));

	auto report = srv.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{1}, .close_idle = false});
	CHECK(report.deadline_hit);
	auto metrics = srv.metrics();
	CHECK(metrics.pressure.drain_started >= 1);
}

TEST_CASE(
	"drain deadline aborts zero-copy sends whose peer stops reading",
	"[http.lifecycle]") {
	for (bool const direct: {false, true}) {
		Config config = mw_config();
		config.direct_accept = direct;
		conflux::http::Router router;
		router.get("/large", [](conflux::http::RequestView const &) {
			return conflux::http::Response::text(std::string(32 * 1024 * 1024, 'x'));
		});
		ScopedTestServer server{config, std::move(router)};
		LocalTcpClient client{server.port()};
		int const receive_bytes = 16 * 1024;
		REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &receive_bytes, sizeof(receive_bytes)) == 0);
		REQUIRE(client.send("GET /large HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") > 0);
		REQUIRE(client.read_headers().starts_with("HTTP/1.1 200"));
		auto const started = std::chrono::steady_clock::now();
		auto const report =
			server.drain(chttp::DrainOptions{.deadline = std::chrono::milliseconds{150}, .finish_requests = true});
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
		CHECK(report.deadline_hit);
		CHECK(server.metrics().pressure.drain_forced_close == 1);
	}
}

TEST_CASE(
	"run returns an error and joins workers when listener startup fails") {
	for (bool udp: {false, true}) {
#if !CONFLUX_HAS_HTTP3
		if (udp) {
			continue;
		}
#endif
		int const fd = ::socket(AF_INET6, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, 0);
		REQUIRE(fd >= 0);
		struct SocketGuard {
			int fd;
			~SocketGuard() { auto _ = ::close(fd); }
		} const guard{fd};
		sockaddr_in6 address{};
		address.sin6_family = AF_INET6;
		address.sin6_addr = in6addr_any;
		REQUIRE(::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
		if (!udp) {
			REQUIRE(::listen(fd, 4) == 0);
		}
		socklen_t size = sizeof(address);
		REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size) == 0);
		auto cfg = mw_config();
		cfg.port = ntohs(address.sin6_port);
#if CONFLUX_HAS_HTTP3
		cfg.http3.enabled = udp;
		if (udp) {
			configure_test_tls(cfg);
		}
#endif
		chttp::HttpServer server{cfg, chttp::Router{}};
		std::promise<chttp::RunStatus> result;
		auto done = result.get_future();
		std::jthread controller{[&](std::stop_token stop) {
			std::stop_callback const shutdown{stop, [&] { server.request_shutdown(); }};
			result.set_value(server.run());
		}};
		REQUIRE(done.wait_for(std::chrono::seconds{3}) == std::future_status::ready);
		REQUIRE(done.get() == chttp::RunStatus::fatal_internal_exception);
	}
}
