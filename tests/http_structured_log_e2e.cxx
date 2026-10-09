#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import conflux.json;
import conflux.net.config;
import conflux.net.router;
import conflux.work;
import conflux.net.structured_log;
import conflux.tests.support;
import conflux.tests.assert_probe_support;

using conflux::http::Config;
using namespace conflux::json;
using namespace conflux::tests;

namespace {

std::uint16_t g_slog_port = 0;
char g_slog_path[64]{};
conflux::http::StructuredLogCounters g_slog_counters;

Document require_json_text(
	std::string_view text) {
	auto doc = conflux::json::parse_copy(std::string{text});
	REQUIRE(doc.has_value());
	return std::move(*doc);
}

NodeRef require_json_pointer(
	Document const &doc,
	std::string_view pointer) {
	auto node = doc.root().at_pointer(pointer);
	REQUIRE(node.has_value());
	return *node;
}

void check_json_string_at(
	Document const &doc,
	std::string_view pointer,
	std::string_view expected) {
	auto node = require_json_pointer(doc, pointer);
	auto value = node.as_string();
	REQUIRE(value.has_value());
	CHECK(*value == expected);
}

void check_json_u64_at(
	Document const &doc,
	std::string_view pointer,
	std::uint64_t expected) {
	auto node = require_json_pointer(doc, pointer);
	auto value = node.as_u64();
	REQUIRE(value.has_value());
	CHECK(*value == expected);
}

void check_json_absent_at(
	Document const &doc,
	std::string_view pointer) {
	CHECK_FALSE(doc.root().at_pointer(pointer).has_value());
}

std::string read_log_file(
	char const *path) {
	int const fd = ::open(path, O_RDONLY);
	REQUIRE(fd >= 0);
	std::array<char, 4096> buf{};
	ssize_t const n = ::read(fd, buf.data(), buf.size() - 1);
	::close(fd);
	REQUIRE(n > 0);
	return std::string{buf.data(), static_cast<std::size_t>(n)};
}

void ensure_slog_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		std::strcpy(g_slog_path, "/tmp/conflux_slog_XXXXXX");
		int const tmp = ::mkstemp(g_slog_path);
		::close(tmp);

		conflux::http::Router router;
		router.use(
			conflux::http::structured_log_middleware(
				{.log_file = g_slog_path, .app_name = "test", .counters = g_slog_counters}));
		router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });
		g_slog_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"structured_log: request is logged as a JSON line to file") {
	ensure_slog_server();
	auto const written_before = g_slog_counters.written_lines();
	auto resp = http_get_on(g_slog_port, "/ping");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(wait_until([written_before] { return g_slog_counters.written_lines() > written_before; }));

	auto const doc = require_json_text(read_log_file(g_slog_path));
	check_json_string_at(doc, "/method", "GET");
	check_json_string_at(doc, "/path", "/ping");
	check_json_u64_at(doc, "/status", 200);
	check_json_string_at(doc, "/app", "test");
}

TEST_CASE(
	"structured_log: no app_name omits app field") {
	char path[64]{};
	std::strcpy(path, "/tmp/conflux_slog2_XXXXXX");
	int const tmp = ::mkstemp(path);
	REQUIRE(tmp >= 0);
	::close(tmp);

	Config cfg = mw_config();
	conflux::http::Router router;
	conflux::http::StructuredLogCounters counters;
	router.use(conflux::http::structured_log_middleware({.log_file = path, .counters = counters}));
	router.get("/x", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("x"); });
	ScopedTestServer srv{cfg, std::move(router)};

	auto resp = http_get_on(srv.port(), "/x");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(wait_until([&counters] { return counters.written_lines() == 1; }));

	auto const doc = require_json_text(read_log_file(path));
	::unlink(path);
	check_json_absent_at(doc, "/app");
	check_json_string_at(doc, "/path", "/x");
}

TEST_CASE(
	"structured_log: path with double-quote is JSON-escaped in log") {
	char path[64]{};
	std::strcpy(path, "/tmp/conflux_slog3_XXXXXX");
	int const tmp = ::mkstemp(path);
	REQUIRE(tmp >= 0);
	::close(tmp);

	Config cfg = mw_config();
	conflux::http::Router router;
	conflux::http::StructuredLogCounters counters;
	router.use(conflux::http::structured_log_middleware({.log_file = path, .app_name = "test", .counters = counters}));
	router.get("/{*path}", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
	ScopedTestServer srv{cfg, std::move(router)};

	LocalTcpClient client{srv.port()};
	client.set_recv_timeout(std::chrono::seconds{5});
	std::string_view const raw_request =
		"GET /q\" HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Connection: close\r\n"
		"\r\n";
	REQUIRE(client.send(raw_request, MSG_NOSIGNAL) == static_cast<ssize_t>(raw_request.size()));
	auto resp = client.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(wait_until([&counters] { return counters.written_lines() == 1; }));

	auto const doc = require_json_text(read_log_file(path));
	::unlink(path);
	check_json_string_at(doc, "/app", "test");
	check_json_string_at(doc, "/path", "/q\"");
}

TEST_CASE(
	"structured_log: bounded queue reports oversized lines without blocking handlers") {
	char path[64]{};
	std::strcpy(path, "/tmp/conflux_slog4_XXXXXX");
	int const tmp = ::mkstemp(path);
	REQUIRE(tmp >= 0);
	::close(tmp);

	conflux::http::StructuredLogCounters counters;
	conflux::http::Router router;
	router.use(
		conflux::http::structured_log_middleware({.log_file = path, .max_queued_bytes = 1, .counters = counters}));
	router.get("/x", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("x"); });
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = http_get_on(srv.port(), "/x");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(wait_until([&counters] { return counters.dropped_lines() == 1; }));
	CHECK(counters.written_lines() == 0);
	::unlink(path);
}

TEST_CASE(
	"conflux::http::make_access_log_middleware logs request lines via sink") {
	std::vector<std::string> lines;
	std::mutex lines_mtx;

	Config cfg = mw_config();
	conflux::http::Router router;
	router.use(conflux::http::make_access_log_middleware([&](std::string const &line) {
		std::scoped_lock lk{lines_mtx};
		lines.push_back(line);
	}));
	router.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("pong"); });
	router.get("/missing", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::not_found(req.path);
	});

	ScopedTestServer srv{cfg, std::move(router)};

	auto _ = http_get_on(srv.port(), "/ping");
	_ = http_get_on(srv.port(), "/missing");
	REQUIRE(wait_until([&] {
		std::scoped_lock const lk{lines_mtx};
		return lines.size() >= 2;
	}));

	srv.stop();

	std::scoped_lock lk{lines_mtx};
	auto has = [&](std::string_view sub) {
		return std::ranges::any_of(lines, [&](std::string const &line) { return line.find(sub) != std::string::npos; });
	};
	REQUIRE(has("GET /ping 200"));
	REQUIRE(has("GET /missing 404"));
	REQUIRE(has("[20"));
}

TEST_CASE(
	"structured_log: deferred responses log final status and size") {
	char path[] = "/tmp/conflux_slog_deferred_XXXXXX";
	int const fd = ::mkstemp(path);
	REQUIRE(fd >= 0);
	REQUIRE(::close(fd) == 0);
	conflux::http::StructuredLogCounters counters;
	conflux::http::Router router;
	router.use(conflux::http::structured_log_middleware({.log_file = path, .counters = counters}));
	router.get("/async", [](conflux::http::OwnedRequest const &) -> conflux::work::root::Task<conflux::http::Response> {
		auto [task, source] = conflux::work::root::make_task_source<conflux::http::Response>();
		auto const _ = source.try_set_value(
			conflux::work::root::Success<conflux::http::Response>{conflux::http::Response::text("failed", 500)});
		return std::move(task);
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(http_get_on(server.port(), "/async").starts_with("HTTP/1.1 500"));
	REQUIRE(wait_until([&] { return counters.written_lines() == 1; }));
	auto const line = read_log_file(path);
	CHECK(line.find("\"status\":500") != std::string::npos);
	CHECK(line.find("\"bytes\":6") != std::string::npos);
	REQUIRE(::unlink(path) == 0);
}

TEST_CASE(
	"structured_log: FIFO pressure and absent readers cannot block teardown") {
	char directory[] = "/tmp/conflux_slog_fifo_XXXXXX";
	REQUIRE(::mkdtemp(directory) != nullptr);
	auto const path = std::string{directory} + "/log";
	REQUIRE(::mkfifo(path.c_str(), 0600) == 0);
	for (bool const connected: {false, true}) {
		int const reader = connected ? ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1;
		if (connected) {
			REQUIRE(reader >= 0);
		}
		conflux::http::StructuredLogCounters counters;
		auto const started = std::chrono::steady_clock::now();
		{
			conflux::http::Router router;
			router.use(conflux::http::structured_log_middleware({.log_file = path, .counters = counters}));
			router.get("/x", [](conflux::http::RequestView const &) { return conflux::http::Response::text("x"); });
			conflux::http::OwnedRequest request;
			request.method = "GET";
			request.path = "/x";
			for (int i = 0; i < 1000; ++i) {
				CHECK(router.dispatch(request).status == 200);
			}
		}
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
		if (connected) {
			CHECK(counters.dropped_lines() > 0);
			REQUIRE(::close(reader) == 0);
		} else {
			CHECK(counters.write_errors() > 0);
		}
	}
	REQUIRE(::unlink(path.c_str()) == 0);
	REQUIRE(::rmdir(directory) == 0);
}

TEST_CASE(
	"structured_log: socket stderr remains blocking for its owner and logs without waiting") {
	std::array<int, 2> sockets{};
	REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) == 0);
	auto const saved = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 0);
	REQUIRE(saved >= 0);
	REQUIRE(::dup2(sockets[0], STDERR_FILENO) == STDERR_FILENO);
	auto restore = conflux::tests::ScopeExit{[&] {
		auto const _ =
			std::array{::dup2(saved, STDERR_FILENO), ::close(saved), ::close(sockets[0]), ::close(sockets[1])};
	}};
	conflux::http::StructuredLogCounters counters;
	{
		conflux::http::Router router;
		router.use(conflux::http::structured_log_middleware({.counters = counters}));
		router.get("/socket", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
		conflux::http::OwnedRequest request;
		request.method = "GET";
		request.path = "/socket";
		REQUIRE(router.dispatch(request).status == 200);
	}
	REQUIRE(counters.written_lines() == 1);
	CHECK((::fcntl(STDERR_FILENO, F_GETFL) & O_NONBLOCK) == 0);
	std::array<char, 1024> received{};
	auto const count = ::recv(sockets[1], received.data(), received.size(), MSG_DONTWAIT);
	REQUIRE(count > 0);
	auto const line = std::string_view{received.data(), static_cast<std::size_t>(count)};
	CHECK(line.ends_with("\n"));
	CHECK(line.find("/socket") != std::string_view::npos);
}
