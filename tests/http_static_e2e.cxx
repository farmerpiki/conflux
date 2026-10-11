#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

import std;
import conflux.net.config;
import conflux.net.compress;
import conflux.net.router;
import conflux.net.http.static_core;
import conflux.tests.support;
import conflux.work;
import conflux.uring.handle;

using namespace conflux::tests;

namespace {

struct StaticDirectoryCleanup {
	std::string path;
	~StaticDirectoryCleanup() noexcept {
		std::error_code error;
		auto const _ = std::filesystem::remove_all(path, error);
		if (error) {
			std::cerr << "static fixture cleanup failed for " << path << ": " << error.message() << '\n';
		}
	}
};

std::string_view response_body(
	std::string_view response) {
	auto body_start = response.find("\r\n\r\n");
	REQUIRE(body_start != std::string_view::npos);
	return response.substr(body_start + 4);
}

std::string extract_header(
	std::string_view resp,
	std::string_view name) {
	auto needle = std::string{name} + ": ";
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

void write_file(
	std::string_view dir,
	std::string_view name,
	std::string_view content) {
	auto path = std::string{dir} + "/" + std::string{name};
	int const wfd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(wfd >= 0);
	REQUIRE(::write(wfd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
	::close(wfd);
}

std::string raw_request_on(
	std::uint16_t port,
	std::string_view method,
	std::string_view path,
	std::string_view body = "",
	std::string_view extra_headers = "") {
	LocalTcpClient const client{port};
	auto request = std::format(
		"{} {} HTTP/1.1\r\nHost: localhost\r\nContent-Length: {}\r\n{}Connection: close\r\n\r\n{}",
		method,
		path,
		body.size(),
		extra_headers,
		body);
	auto const sent = client.send(request);
	REQUIRE(sent >= 0);
	REQUIRE(static_cast<std::size_t>(sent) == request.size());
	return client.read_one_response();
}

std::string get_with_extra_header(
	std::uint16_t port,
	std::string_view path,
	std::string_view extra_header) {
	return http_get_on(port, path, std::format("{}Connection: close\r\n", extra_header));
}

std::string head_static_on(
	std::uint16_t port,
	std::string_view path,
	std::string_view extra_headers = {}) {
	LocalTcpClient const client{port};
	auto request =
		std::format("HEAD {} HTTP/1.1\r\nHost: localhost\r\n{}Connection: close\r\n\r\n", path, extra_headers);
	auto const sent = client.send(request);
	REQUIRE(sent >= 0);
	REQUIRE(static_cast<std::size_t>(sent) == request.size());
	return client.read_one_response();
}

} // namespace

TEST_CASE(
	"static file mounts accept root and trailing-slash URL prefixes") {
	auto pattern = (std::filesystem::temp_directory_path() / "conflux_static_prefix_XXXXXX").string();
	std::vector<char> directory_name{pattern.begin(), pattern.end()};
	directory_name.push_back('\0');
	REQUIRE(::mkdtemp(directory_name.data()) != nullptr);
	StaticDirectoryCleanup const cleanup{directory_name.data()};
	write_file(cleanup.path, "hello.txt", "root file");
	std::string prefix = "/";
	SECTION("root mount") { }
	SECTION("trailing-slash mount") {
		prefix = "/assets/";
	}
	conflux::http::Router router;
	router.serve_static(prefix, cleanup.path);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const path = prefix + "hello.txt";
	auto const response = http_get_on(srv.port(), path);
	REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
	CHECK(response_body(response) == "root file");
	auto const headers = head_static_on(srv.port(), path);
	REQUIRE(headers.starts_with("HTTP/1.1 200 OK"));
	CHECK(extract_header(headers, "Content-Length") == "9");
}

TEST_CASE(
	"streamed static admission bounds waiting and releases connections on recovery and shutdown",
	"[http][e2e][backpressure][http.static]") {
	std::string_view action = "disconnect";
	SECTION("peer disconnect") { }
	SECTION("forced drain") {
		action = "drain";
	}
	SECTION("capacity recovery") {
		action = "recover";
	}
	SECTION("waiting deadline") {
		action = "expire";
	}
	auto pattern = (std::filesystem::temp_directory_path() / "conflux_static_pressure_XXXXXX").string();
	std::vector<char> directory_name{pattern.begin(), pattern.end()};
	directory_name.push_back('\0');
	REQUIRE(::mkdtemp(directory_name.data()) != nullptr);
	StaticDirectoryCleanup const cleanup{directory_name.data()};
	std::string const payload(8 * 1024 * 1024, 's');
	write_file(cleanup.path, "large.bin", payload);
	write_file(cleanup.path, "small.txt", "recovered");
	auto config = mw_config();
	config.splice_pipe_pairs = 1;
	config.fixed_buffer_slabs = 2;
	config.request_timeout_ms = action == "expire" ? 100 : 0;
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
	router.serve_static("/", cleanup.path);
	ScopedTestServer server{config, std::move(router)};
	std::array<LocalTcpClient, 3> clients{
		LocalTcpClient{server.port()},
		LocalTcpClient{server.port()},
		LocalTcpClient{server.port()}};
	int const receive_bytes = 4096;
	std::string_view const request = "GET /large.bin HTTP/1.1\r\nHost: localhost\r\n\r\n";
	for (auto &client: clients) {
		REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &receive_bytes, sizeof(receive_bytes)) == 0);
		client.set_recv_timeout(std::chrono::seconds{3});
	}
	REQUIRE(clients[0].send(request, MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
	REQUIRE(wait_until([&] { return server.metrics().static_files.splice_submits == 1; }, std::chrono::seconds{2}));
	REQUIRE(clients[0].read_headers().starts_with("HTTP/1.1 200"));
	REQUIRE(clients[1].send(request, MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
	REQUIRE(wait_until(
		[&] {
			auto const pressure = server.metrics().pressure;
			return pressure.response_sends_pending == 2 && pressure.ring_operations_pending >= 1;
		},
		std::chrono::seconds{2}));
	REQUIRE(clients[2].send(request, MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
	auto const rejected = clients[2].read_one_response();
	REQUIRE(rejected.starts_with("HTTP/1.1 503"));
	CHECK(extract_header(rejected, "Retry-After") == "1");
	CHECK(response_body(rejected) == "Static send capacity exhausted");
	CHECK(server.metrics().static_files.splice_submits == 1);
	if (action == "drain") {
		auto const report = server.drain(conflux::http::DrainOptions{.deadline = std::chrono::milliseconds{0}});
		CHECK(report.deadline_hit);
	} else if (action == "recover") {
		clients[0].close();
		int const larger_receive_bytes = 1024 * 1024;
		REQUIRE(
			::setsockopt(clients[1].fd(), SOL_SOCKET, SO_RCVBUF, &larger_receive_bytes, sizeof(larger_receive_bytes))
			== 0);
		auto const recovered = clients[1].read_one_response();
		REQUIRE(recovered.starts_with("HTTP/1.1 200"));
		CHECK(response_body(recovered) == payload);
		CHECK(server.metrics().static_files.splice_submits == 2);
	} else if (action == "expire") {
		LocalTcpClient traffic{server.port()};
		traffic.set_recv_timeout(std::chrono::seconds{2});
		std::string_view const ping = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
		for (std::size_t i = 0; i < 100; ++i) {
			REQUIRE(traffic.send(ping) == static_cast<ssize_t>(ping.size()));
			auto const ping_response = traffic.read_one_response();
			INFO(ping_response);
			REQUIRE(ping_response.ends_with("ok"));
			std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		auto const expired = clients[1].read_one_response();
		REQUIRE(expired.starts_with("HTTP/1.1 503"));
		CHECK(response_body(expired) == "Static send capacity exhausted");
		std::string_view const following = "GET /small.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
		REQUIRE(clients[1].send(following) == static_cast<ssize_t>(following.size()));
		auto const recovered = read_until_close_with_state(clients[1].fd());
		REQUIRE(recovered.closed());
		REQUIRE(recovered.bytes.starts_with("HTTP/1.1 200"));
		CHECK(response_body(recovered.bytes) == "recovered");
	} else {
		for (auto &client: clients) {
			client.close();
		}
	}
	REQUIRE(wait_until(
		[&] {
			auto const pressure = server.metrics().pressure;
			return pressure.response_sends_pending == 0 && pressure.ring_operations_pending == 0;
		},
		std::chrono::seconds{3}));
	if (!server.metrics().pressure.drain_started) {
		auto const response = http_get_on(server.port(), "/small.txt");
		REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
		CHECK(response_body(response) == "recovered");
	}
}

TEST_CASE(
	"streamed static EOF closes incomplete bodies and completes empty bodies",
	"[http][e2e][http.static]") {
	auto pattern = (std::filesystem::temp_directory_path() / "conflux_static_eof_XXXXXX").string();
	std::vector<char> directory_name{pattern.begin(), pattern.end()};
	directory_name.push_back('\0');
	REQUIRE(::mkdtemp(directory_name.data()) != nullptr);
	StaticDirectoryCleanup const cleanup{directory_name.data()};
	write_file(cleanup.path, "empty.bin", "");
	std::uint64_t declared_size = 77;
	SECTION("premature EOF") { }
	SECTION("empty body") {
		declared_size = 0;
	}
	auto result = std::make_shared<std::atomic<int>>(-1);
	conflux::http::Router router;
	router.get(
		"/file",
		[path = cleanup.path + "/empty.bin", declared_size, result](conflux::http::RequestView const &) {
			int const fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
			if (fd < 0) {
				return conflux::http::Response::internal_error();
			}
			auto file = std::make_shared<conflux::http::StreamedFile>();
			file->handle = conflux::http::StreamedFileHandle::from(
				std::make_shared<conflux::uring::FileHandle>(conflux::uring::FileHandle::from_fd(fd)));
			file->send_size = declared_size;
			file->total_size = declared_size;
			file->on_complete([result](conflux::http::StreamedFileResult value) {
				result->store(static_cast<int>(value), std::memory_order_release);
			});
			conflux::http::Response response;
			response.set_streamed_file(std::move(file));
			return response;
		});
	router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
	auto config = mw_config();
	config.fixed_buffer_slabs = 2;
	config.splice_pipe_pairs = declared_size == 0 ? 0 : 1;
	ScopedTestServer server{config, std::move(router)};
	LocalTcpClient client{server.port()};
	client.set_recv_timeout(std::chrono::seconds{2});
	std::string_view const request = "GET /file HTTP/1.1\r\nHost: localhost\r\n\r\n";
	REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
	if (declared_size != 0) {
		auto const response = read_until_close_with_state(client.fd());
		REQUIRE(response.closed());
		CHECK(response.bytes.starts_with("HTTP/1.1 200"));
		CHECK(response_body(response.bytes).empty());
	} else {
		CHECK(client.read_one_response().starts_with("HTTP/1.1 200"));
		std::string_view const ping = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
		REQUIRE(client.send(ping) == static_cast<ssize_t>(ping.size()));
		CHECK(response_body(client.read_one_response()) == "ok");
	}
	auto const expected =
		declared_size == 0 ? conflux::http::StreamedFileResult::completed : conflux::http::StreamedFileResult::failed;
	REQUIRE(wait_until(
		[&] { return result->load(std::memory_order_acquire) == static_cast<int>(expected); },
		std::chrono::seconds{2}));
	REQUIRE(wait_until([&] { return server.metrics().pressure.response_sends_pending == 0; }, std::chrono::seconds{2}));
}

TEST_CASE(
	"static file serving: percent-encoded filename in URL is decoded and served") {
	char tmpdir[] = "/tmp/conflux_enc_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "hello world.txt", "space file");

	conflux::http::Router router;
	router.serve_static("/s", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = conflux::tests::http_get_on(srv.port(), "/s/hello%20world.txt");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(response_body(resp) == "space file");

	srv.stop();
	::unlink((std::string{tmpdir} + "/hello world.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: If-Modified-Since matching the file mtime returns 304") {
	char tmpdir[] = "/tmp/conflux_ims_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "test.txt", "hello");

	conflux::http::Router router;
	router.serve_static("/s", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp1 = conflux::tests::http_get_on(srv.port(), "/s/test.txt");
	REQUIRE(resp1.starts_with("HTTP/1.1 200 OK"));
	auto last_modified = extract_header(resp1, "Last-Modified");
	REQUIRE(!last_modified.empty());

	auto resp2 =
		conflux::tests::http_get_on(srv.port(), "/s/test.txt", std::format("If-Modified-Since: {}\r\n", last_modified));
	REQUIRE(resp2.starts_with("HTTP/1.1 304"));

	srv.stop();
	::unlink((std::string{tmpdir} + "/test.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: directory request without listing returns 403") {
	char tmpdir[] = "/tmp/conflux_dirlist_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "file.txt", "hi");

	conflux::http::Router router;
	router.serve_static("/s", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = conflux::tests::http_get_on(srv.port(), "/s/");
	REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));

	srv.stop();
	::unlink((std::string{tmpdir} + "/file.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: directory request with listing returns HTML") {
	char tmpdir[] = "/tmp/conflux_dirlist2_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "alpha.txt", "a");
	write_file(tmpdir, "a&b<q\".txt", "escaped");
	write_file(tmpdir, "beta.html", "b");

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.directory_listing = true;
	router.serve_static("/s", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = conflux::tests::http_get_on(srv.port(), "/s/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto body = response_body(resp);
	REQUIRE(body.find("alpha.txt") != std::string_view::npos);
	REQUIRE(body.find("a&amp;b&lt;q&quot;.txt") != std::string_view::npos);
	REQUIRE(body.find("beta.html") != std::string_view::npos);
	REQUIRE(body.find("<ul>") != std::string_view::npos);

	srv.stop();
	::unlink((std::string{tmpdir} + "/alpha.txt").c_str());
	::unlink((std::string{tmpdir} + "/a&b<q\".txt").c_str());
	::unlink((std::string{tmpdir} + "/beta.html").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: directory listing entries are sorted") {
	char tmpdir[] = "/tmp/conflux_dirlist3_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "zebra.txt", "");
	write_file(tmpdir, "apple.txt", "");
	write_file(tmpdir, "mango.txt", "");

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.directory_listing = true;
	router.serve_static("/s", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = conflux::tests::http_get_on(srv.port(), "/s/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto body = response_body(resp);
	auto apple_pos = body.find("apple.txt");
	auto mango_pos = body.find("mango.txt");
	auto zebra_pos = body.find("zebra.txt");
	REQUIRE(apple_pos != std::string_view::npos);
	REQUIRE(mango_pos != std::string_view::npos);
	REQUIRE(zebra_pos != std::string_view::npos);
	REQUIRE(apple_pos < mango_pos);
	REQUIRE(mango_pos < zebra_pos);

	srv.stop();
	::unlink((std::string{tmpdir} + "/zebra.txt").c_str());
	::unlink((std::string{tmpdir} + "/apple.txt").c_str());
	::unlink((std::string{tmpdir} + "/mango.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: directory listing index.html takes precedence") {
	char tmpdir[] = "/tmp/conflux_dirlist4_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "index.html", "<h1>Index</h1>");

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.directory_listing = true;
	router.serve_static("/s", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = conflux::tests::http_get_on(srv.port(), "/s/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(response_body(resp) == "<h1>Index</h1>");

	srv.stop();
	::unlink((std::string{tmpdir} + "/index.html").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving") {
	char tmpdir[] = "/tmp/conflux_static_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "hello.txt", "Hello, static!");
	write_file(tmpdir, "page.html", "<h1>Static HTML</h1>");
	write_file(tmpdir, "data.json", R"({"key":"value"})");

	conflux::http::Router router;
	router.serve_static("/static", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const port = srv.port();

	SECTION("serves .txt file with correct MIME type") {
		auto resp = http_get_on(port, "/static/hello.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(resp.find("Content-Type: text/plain; charset=utf-8\r\n") != std::string::npos);
		REQUIRE(response_body(resp) == "Hello, static!");
	}

	SECTION("serves .html file with correct MIME type") {
		auto resp = http_get_on(port, "/static/page.html");
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(resp.find("Content-Type: text/html; charset=utf-8\r\n") != std::string::npos);
		REQUIRE(response_body(resp) == "<h1>Static HTML</h1>");
	}

	SECTION("serves .json file with correct MIME type") {
		auto resp = http_get_on(port, "/static/data.json");
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(resp.find("Content-Type: application/json\r\n") != std::string::npos);
	}

	SECTION("returns ETag header") {
		auto resp = http_get_on(port, "/static/hello.txt");
		REQUIRE(resp.find("ETag: \"") != std::string::npos);
	}

	SECTION("returns 304 when If-None-Match matches ETag") {
		auto resp1 = http_get_on(port, "/static/hello.txt");
		auto etag = extract_header(resp1, "ETag");
		REQUIRE(!etag.empty());

		auto resp2 = get_with_extra_header(port, "/static/hello.txt", std::format("If-None-Match: {}\r\n", etag));
		REQUIRE(resp2.starts_with("HTTP/1.1 304 Not Modified"));
	}

	SECTION("returns 304 for If-Modified-Since using GMT under non-UTC TZ") {
		struct TzGuard {
			std::optional<std::string> old_tz;
			TzGuard() {
				if (char const *tz = std::getenv("TZ"); tz != nullptr) {
					old_tz = tz;
				}
				::setenv("TZ", "Asia/Tokyo", 1);
				::tzset();
			}
			~TzGuard() {
				if (old_tz) {
					::setenv("TZ", old_tz->c_str(), 1);
				} else {
					::unsetenv("TZ");
				}
				::tzset();
			}
		} const tz_guard;

		auto resp1 = http_get_on(port, "/static/hello.txt");
		auto last_modified = extract_header(resp1, "Last-Modified");
		REQUIRE(!last_modified.empty());

		auto resp2 =
			get_with_extra_header(port, "/static/hello.txt", std::format("If-Modified-Since: {}\r\n", last_modified));
		REQUIRE(resp2.starts_with("HTTP/1.1 304 Not Modified"));
	}

	SECTION("returns 404 for missing file") {
		auto resp = http_get_on(port, "/static/missing.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
	}

	SECTION("rejects path traversal with 403") {
		auto resp = http_get_on(port, "/static/../etc/passwd");
		REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));
	}

	srv.stop();
	for (auto const &name: {"hello.txt", "page.html", "data.json"}) {
		::unlink((std::string{tmpdir} + "/" + name).c_str());
	}
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: root_dir with trailing slash works") {
	char tmpdir[] = "/tmp/conflux_static_slash_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);
	write_file(tmpdir, "hello.txt", "Hello, slash!");

	conflux::http::Router router;
	router.serve_static("/static", std::string{tmpdir} + "/");
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = http_get_on(srv.port(), "/static/hello.txt");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	CHECK(response_body(resp) == "Hello, slash!");

	srv.stop();
	::unlink((std::string{tmpdir} + "/hello.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: non-regular file is rejected") {
	char tmpdir[] = "/tmp/conflux_static_fifo_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	auto fifo_path = std::string{tmpdir} + "/pipe.txt";
	REQUIRE(::mkfifo(fifo_path.c_str(), 0600) == 0);

	conflux::http::Router router;
	router.serve_static("/static", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = http_get_on(srv.port(), "/static/pipe.txt");
	REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));

	srv.stop();
	::unlink(fifo_path.c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: trailing slash root_dir works for put and delete") {
	char tmpdir[] = "/tmp/conflux_static_slash_rw_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.allow_put = true;
	sopts.allow_delete = true;
	router.serve_static("/static", std::string{tmpdir} + "/", sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const port = srv.port();

	SECTION("PUT works with trailing-slash root_dir") {
		auto resp = raw_request_on(port, "PUT", "/static/new.txt", "hello");
		REQUIRE(resp.starts_with("HTTP/1.1 201 Created"));
		auto path = std::string{tmpdir} + "/new.txt";
		int const fd = ::open(path.c_str(), O_RDONLY);
		REQUIRE(fd >= 0);
		char buf[16]{};
		auto n = ::read(fd, buf, sizeof(buf));
		::close(fd);
		REQUIRE(n == 5);
		CHECK(std::string_view{buf, static_cast<std::size_t>(n)} == "hello");
		::unlink(path.c_str());
	}

	SECTION("DELETE works with trailing-slash root_dir") {
		auto path = std::string{tmpdir} + "/gone.txt";
		write_file(tmpdir, "gone.txt", "bye");

		auto resp = raw_request_on(port, "DELETE", "/static/gone.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 204 No Content"));
		CHECK(::access(path.c_str(), F_OK) != 0);
	}

	srv.stop();
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: offload_pool parity") {
	char tmpdir[] = "/tmp/conflux_static_off_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "hello.txt", "Hello, offloaded!");
	write_file(tmpdir, "empty.txt", "");

	auto pool = std::make_shared<conflux::work::WorkPool>();

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.offload_pool = pool;
	router.serve_static("/static", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const port = srv.port();

	SECTION("offloaded GET returns body via pool") {
		auto resp = http_get_on(port, "/static/hello.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(response_body(resp) == "Hello, offloaded!");
	}

	SECTION("offloaded 404 for missing") {
		auto resp = http_get_on(port, "/static/missing.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
	}

	SECTION("offloaded 403 for traversal") {
		auto resp = http_get_on(port, "/static/../etc/passwd");
		REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));
	}

	SECTION("offloaded 304 If-None-Match round-trip") {
		auto resp1 = http_get_on(port, "/static/hello.txt");
		auto etag = extract_header(resp1, "ETag");
		REQUIRE(!etag.empty());
		auto resp2 = get_with_extra_header(port, "/static/hello.txt", std::format("If-None-Match: {}\r\n", etag));
		REQUIRE(resp2.starts_with("HTTP/1.1 304 Not Modified"));
	}

	SECTION("offloaded zero-size file") {
		auto resp = http_get_on(port, "/static/empty.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(response_body(resp).empty());
	}

	SECTION("many concurrent offloaded requests") {
		constexpr int kClients = 32;
		std::vector<std::jthread> threads;
		std::atomic<int> ok{0};
		threads.reserve(kClients);
		for (int i = 0; i < kClients; ++i) {
			threads.emplace_back([&] {
				for (int attempt = 0; attempt < 3; ++attempt) {
					auto resp = http_get_on(port, "/static/hello.txt");
					if (resp.starts_with("HTTP/1.1 200 OK") && resp.find("Hello, offloaded!") != std::string::npos) {
						ok.fetch_add(1);
						return;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			});
		}
		threads.clear();
		REQUIRE(ok.load() == kClients);
	}

	srv.stop();
	pool->stop();
	pool->wait();
	for (auto const &name: {"hello.txt", "empty.txt"}) {
		::unlink((std::string{tmpdir} + "/" + name).c_str());
	}
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: allow_put creates and overwrites files") {
	char tmpdir[] = "/tmp/conflux_static_put_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.allow_put = true;
	router.serve_static("/static", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const port = srv.port();

	SECTION("PUT new file returns 201 Created") {
		auto resp = raw_request_on(port, "PUT", "/static/new.txt", "hello");
		REQUIRE(resp.starts_with("HTTP/1.1 201 Created"));
		auto path = std::string{tmpdir} + "/new.txt";
		int const fd = ::open(path.c_str(), O_RDONLY);
		REQUIRE(fd >= 0);
		char buf[16]{};
		auto n = ::read(fd, buf, sizeof(buf));
		::close(fd);
		REQUIRE(n == 5);
		CHECK(std::string_view{buf, static_cast<std::size_t>(n)} == "hello");
		::unlink(path.c_str());
	}

	SECTION("PUT existing file returns 204 No Content") {
		write_file(tmpdir, "existing.txt", "old");
		auto path = std::string{tmpdir} + "/existing.txt";

		auto resp = raw_request_on(port, "PUT", "/static/existing.txt", "new-content");
		REQUIRE(resp.starts_with("HTTP/1.1 204 No Content"));
		::unlink(path.c_str());
	}

	SECTION("PUT with path traversal returns 403") {
		auto resp = raw_request_on(port, "PUT", "/static/../escape.txt", "data");
		REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));
	}

	srv.stop();
	::rmdir(tmpdir);
}

TEST_CASE(
	"static core: normalize_static_path resolves dot segments and rejects escapes") {
	CHECK(conflux::http::detail::normalize_static_path("foo/bar") == std::optional<std::string>{"/foo/bar"});
	CHECK(conflux::http::detail::normalize_static_path("./foo/../bar") == std::optional<std::string>{"/bar"});
	CHECK_FALSE(conflux::http::detail::normalize_static_path("../escape").has_value());
	CHECK_FALSE(conflux::http::detail::normalize_static_path(std::string_view{"bad\0path", 8}).has_value());
}

TEST_CASE(
	"static file serving: allow_delete removes files") {
	char tmpdir[] = "/tmp/conflux_static_del_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	conflux::http::Router router;
	conflux::http::StaticOptions sopts{};
	sopts.allow_delete = true;
	router.serve_static("/static", std::string{tmpdir}, sopts);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const port = srv.port();

	SECTION("DELETE existing file returns 204 No Content") {
		write_file(tmpdir, "todelete.txt", "bye");
		auto path = std::string{tmpdir} + "/todelete.txt";

		auto resp = raw_request_on(port, "DELETE", "/static/todelete.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 204 No Content"));
		CHECK(::access(path.c_str(), F_OK) != 0);
	}

	SECTION("DELETE missing file returns 404") {
		auto resp = raw_request_on(port, "DELETE", "/static/nonexistent.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
	}

	SECTION("DELETE with path traversal returns 403") {
		auto resp = raw_request_on(port, "DELETE", "/static/../escape.txt");
		REQUIRE(resp.starts_with("HTTP/1.1 403 Forbidden"));
	}

	srv.stop();
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file: HEAD returns 200 with correct Content-Length but no body") {
	char tmpdir[] = "/tmp/conflux_head_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "hello.txt", "Hello, static!");

	conflux::http::Router router;
	router.serve_static("/f", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = head_static_on(srv.port(), "/f/hello.txt");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("\r\nContent-Length: 14\r\n") != std::string::npos);
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(resp.size() == hdr_end + 4);

	srv.stop();
	::unlink((std::string{tmpdir} + "/hello.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file: Range request returns 206 with partial body") {
	char tmpdir[] = "/tmp/conflux_range_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "data.txt", "0123456789");

	conflux::http::Router router;
	router.serve_static("/f", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = get_with_extra_header(srv.port(), "/f/data.txt", "Range: bytes=2-5\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 206 Partial Content"));
	REQUIRE(resp.find("Content-Range: bytes 2-5/10") != std::string::npos);
	REQUIRE(response_body(resp) == "2345");

	srv.stop();
	::unlink((std::string{tmpdir} + "/data.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file: Range beyond file size returns 416") {
	char tmpdir[] = "/tmp/conflux_range416_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "tiny.txt", "hi");

	conflux::http::Router router;
	router.serve_static("/f", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = get_with_extra_header(srv.port(), "/f/tiny.txt", "Range: bytes=100-200\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 416"));

	srv.stop();
	::unlink((std::string{tmpdir} + "/tiny.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file: suffix Range (bytes=-N) returns last N bytes") {
	char tmpdir[] = "/tmp/conflux_suffix_range_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);

	write_file(tmpdir, "data.txt", "0123456789");

	conflux::http::Router router;
	router.serve_static("/f", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};

	auto resp = get_with_extra_header(srv.port(), "/f/data.txt", "Range: bytes=-5\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 206 Partial Content"));
	REQUIRE(resp.find("Content-Range: bytes 5-9/10") != std::string::npos);
	REQUIRE(response_body(resp) == "56789");

	srv.stop();
	::unlink((std::string{tmpdir} + "/data.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file: ranges against an empty file return 416") {
	char tmpdir[] = "/tmp/conflux_empty_range_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);
	write_file(tmpdir, "empty.txt", "");

	conflux::http::Router router;
	router.serve_static("/f", std::string{tmpdir});
	ScopedTestServer srv{mw_config(), std::move(router)};
	for (auto const range: {"bytes=0-0", "bytes=0-", "bytes=-1"}) {
		auto resp = get_with_extra_header(srv.port(), "/f/empty.txt", std::format("Range: {}\r\n", range));
		REQUIRE(resp.starts_with("HTTP/1.1 416"));
		REQUIRE(resp.find("Content-Range: bytes */0") != std::string::npos);
		REQUIRE(response_body(resp).empty());
	}

	srv.stop();
	::unlink((std::string{tmpdir} + "/empty.txt").c_str());
	::rmdir(tmpdir);
}

TEST_CASE(
	"static file serving: conditional precedence and If-Range validators") {
	char tmpdir[] = "/tmp/conflux_conditional_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);
	struct Cleanup {
		std::string path;
		~Cleanup() { std::filesystem::remove_all(path); }
	} cleanup{tmpdir};
	write_file(tmpdir, "file.txt", "hello representation");
	conflux::http::Router router;
	router.serve_static("/s", tmpdir);
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto const original = http_get_on(srv.port(), "/s/file.txt");
	auto const etag = extract_header(original, "ETag");
	auto const modified = extract_header(original, "Last-Modified");
	REQUIRE(!etag.empty());
	for (auto const &condition: {"W/" + etag, "\"other\", " + etag, std::string{"*"}}) {
		auto const response = http_get_on(srv.port(), "/s/file.txt", std::format("If-None-Match: {}\r\n", condition));
		CHECK(response.starts_with("HTTP/1.1 304"));
		CHECK(extract_header(response, "ETag") == etag);
		CHECK(extract_header(response, "Cache-Control") == extract_header(original, "Cache-Control"));
		CHECK(response_body(response).empty());
	}
	auto const precedence = http_get_on(
		srv.port(),
		"/s/file.txt",
		std::format("If-None-Match: \"other\"\r\nIf-Modified-Since: {}\r\n", modified));
	CHECK(precedence.starts_with("HTTP/1.1 200"));
	for (auto const &validator:
		 {std::string{"\"wrong\""},
		  "W/" + etag,
		  std::string{"Thu, 01 Jan 1970 00:00:00 GMT"},
		  std::string{"invalid"}}) {
		auto const response =
			http_get_on(srv.port(), "/s/file.txt", std::format("Range: bytes=0-2\r\nIf-Range: {}\r\n", validator));
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(response_body(response) == "hello representation");
	}
	for (auto const &validator: {etag, modified}) {
		auto const response =
			http_get_on(srv.port(), "/s/file.txt", std::format("Range: bytes=0-2\r\nIf-Range: {}\r\n", validator));
		CHECK(response.starts_with("HTTP/1.1 206"));
		CHECK(response_body(response) == "hel");
	}
}

TEST_CASE(
	"static file serving: negotiated identity and sidecar responses retain Vary") {
	char tmpdir[] = "/tmp/conflux_static_vary_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);
	struct Cleanup {
		std::string path;
		~Cleanup() { std::filesystem::remove_all(path); }
	} cleanup{tmpdir};
	write_file(tmpdir, "asset.txt", "identity");
	write_file(tmpdir, "asset.txt.gz", "sidecar");
	write_file(tmpdir, "asset.txt.br", "brotli");
	conflux::http::Router router;
	router.serve_static("/s", tmpdir);
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const encoding: {"identity", "gzip", "br;q=0.1, gzip;q=1", "*;q=1, br;q=0"}) {
		auto const response =
			http_get_on(server.port(), "/s/asset.txt", std::format("Accept-Encoding: {}\r\n", encoding));
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(response, "Vary").find("Accept-Encoding") != std::string::npos);
		CHECK(response_body(response) == (encoding == "identity" ? "identity" : "sidecar"));
	}
}

TEST_CASE(
	"static file serving: same-second equal-size updates invalidate cached body and validators") {
	char tmpdir[] = "/tmp/conflux_static_fresh_XXXXXX";
	REQUIRE(::mkdtemp(tmpdir) != nullptr);
	struct Cleanup {
		std::string path;
		~Cleanup() { std::filesystem::remove_all(path); }
	} cleanup{tmpdir};
	auto const path = std::string{tmpdir} + "/file.txt";
	write_file(tmpdir, "file.txt", "old body");
	std::array<timespec, 2> times{
		{{1700000000, 100}, {1700000000, 100}}
    };
	REQUIRE(::utimensat(AT_FDCWD, path.c_str(), times.data(), 0) == 0);
	auto cfg = mw_config();
	cfg.static_file_cache.enabled = true;
	conflux::http::Router router;
	router.set_static_file_cache(cfg.static_file_cache);
	router.serve_static("/s", tmpdir);
	ScopedTestServer server{cfg, std::move(router)};
	auto const original = http_get_on(server.port(), "/s/file.txt");
	auto const etag = extract_header(original, "ETag");
	REQUIRE(response_body(original) == "old body");
	write_file(tmpdir, "file.txt", "new body");
	times[1].tv_nsec = 200;
	REQUIRE(::utimensat(AT_FDCWD, path.c_str(), times.data(), 0) == 0);
	auto const updated = http_get_on(server.port(), "/s/file.txt", std::format("If-None-Match: {}\r\n", etag));
	CHECK(updated.starts_with("HTTP/1.1 200"));
	CHECK(response_body(updated) == "new body");
	CHECK(extract_header(updated, "ETag") != etag);
	auto const ranged =
		http_get_on(server.port(), "/s/file.txt", std::format("Range: bytes=0-2\r\nIf-Range: {}\r\n", etag));
	CHECK(ranged.starts_with("HTTP/1.1 200"));
	CHECK(response_body(ranged) == "new body");
}

TEST_CASE(
	"static file serving: mutation preconditions and sidecar freshness") {
	char dir[] = "/tmp/conflux_static_conditions_XXXXXX";
	REQUIRE(::mkdtemp(dir) != nullptr);
	write_file(dir, "file.txt", "old");
	write_file(dir, "file.txt.gz", "old-gzip");
	conflux::http::StaticOptions options{};
	options.allow_put = true;
	options.allow_delete = true;
	conflux::http::Router router;
	router.serve_static("/s", std::string{dir}, options);
	ScopedTestServer server{mw_config(), std::move(router)};
	auto initial = http_get_on(server.port(), "/s/file.txt");
	auto etag = extract_header(initial, "ETag");
	REQUIRE(!etag.empty());
	for (std::string_view condition:
		 {"If-Match: \"stale\"\r\n",
		  "If-Match: W/",
		  "If-None-Match: *\r\n",
		  "If-Unmodified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n"}) {
		auto header = condition == "If-Match: W/" ? std::format("If-Match: W/{}\r\n", etag) : std::string{condition};
		auto response = raw_request_on(server.port(), "PUT", "/s/file.txt", "rejected", header);
		CHECK(response.starts_with("HTTP/1.1 412"));
	}
	auto changed = raw_request_on(
		server.port(),
		"PUT",
		"/s/file.txt",
		"new",
		std::format("If-Match: {}\r\nIf-Unmodified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n", etag));
	CHECK(changed.starts_with("HTTP/1.1 204"));
	auto gzip = http_get_on(server.port(), "/s/file.txt", "Accept-Encoding: gzip\r\n");
	CHECK(extract_header(gzip, "Content-Encoding").empty());
	CHECK(response_body(gzip) == "new");
	auto rejected_delete =
		raw_request_on(server.port(), "DELETE", "/s/file.txt", "", std::format("If-Match: {}\r\n", etag));
	CHECK(rejected_delete.starts_with("HTTP/1.1 412"));
	auto deleted = raw_request_on(server.port(), "DELETE", "/s/file.txt", "", "If-Match: *\r\n");
	CHECK(deleted.starts_with("HTTP/1.1 204"));
	auto absent = raw_request_on(server.port(), "PUT", "/s/file.txt", "absent", "If-Match: *\r\n");
	CHECK(absent.starts_with("HTTP/1.1 412"));
	auto created = raw_request_on(server.port(), "PUT", "/s/file.txt", "created", "If-None-Match: *\r\n");
	CHECK(created.starts_with("HTTP/1.1 201"));
	server.stop();
	CHECK(::unlink((std::string{dir} + "/file.txt").c_str()) == 0);
	CHECK(::unlink((std::string{dir} + "/file.txt.gz").c_str()) == 0);
	CHECK(::rmdir(dir) == 0);
}

TEST_CASE(
	"static file serving: read preconditions and repeated conditional fields") {
	char dir[] = "/tmp/conflux_static_read_conditions_XXXXXX";
	REQUIRE(::mkdtemp(dir) != nullptr);
	write_file(dir, "file.txt", "body");
	conflux::http::Router router;
	router.serve_static("/s", std::string{dir});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto initial = http_get_on(server.port(), "/s/file.txt");
	auto etag = extract_header(initial, "ETag");
	REQUIRE(!etag.empty());
	for (std::string_view method: {"GET", "HEAD"}) {
		for (std::string_view header:
			 {"If-Match: \"stale\"\r\n", "If-Unmodified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n"}) {
			auto response = raw_request_on(server.port(), method, "/s/file.txt", "", header);
			CHECK(response.starts_with("HTTP/1.1 412"));
		}
	}
	auto matched = http_get_on(
		server.port(),
		"/s/file.txt",
		std::format(
			"If-Match: \"other\"\r\nIf-Match: {}\r\nIf-Unmodified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n",
			etag));
	CHECK(matched.starts_with("HTTP/1.1 200"));
	auto unchanged = http_get_on(
		server.port(),
		"/s/file.txt",
		std::format("If-None-Match: \"other\"\r\nIf-None-Match: {}\r\n", etag));
	CHECK(unchanged.starts_with("HTTP/1.1 304"));
	server.stop();
	CHECK(::unlink((std::string{dir} + "/file.txt").c_str()) == 0);
	CHECK(::rmdir(dir) == 0);
}

TEST_CASE(
	"static file serving: identity exclusions and repeated encodings") {
	char dir[] = "/tmp/conflux_static_encodings_XXXXXX";
	REQUIRE(::mkdtemp(dir) != nullptr);
	write_file(dir, "file.txt", "body");
	write_file(dir, "file.txt.gz", "gzip-body");
	conflux::http::Router router;
	router.serve_static("/s", std::string{dir});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto rejected = http_get_on(server.port(), "/s/file.txt", "Accept-Encoding: *;q=0\r\n");
	CHECK(rejected.starts_with("HTTP/1.1 406"));
	auto coded =
		http_get_on(server.port(), "/s/file.txt", "Accept-Encoding: identity;q=0\r\nAccept-Encoding: gzip\r\n");
	CHECK(coded.starts_with("HTTP/1.1 200"));
	CHECK(extract_header(coded, "Content-Encoding") == "gzip");
	auto identity = http_get_on(server.port(), "/s/file.txt", "Accept-Encoding: identity;q=1, gzip;q=0.1\r\n");
	CHECK(extract_header(identity, "Content-Encoding").empty());
	server.stop();
	CHECK(::unlink((std::string{dir} + "/file.txt").c_str()) == 0);
	CHECK(::unlink((std::string{dir} + "/file.txt.gz").c_str()) == 0);
	CHECK(::rmdir(dir) == 0);
}

TEST_CASE(
	"static file serving: validators and payload retain the same file across atomic replacements") {
	for (bool const cached: {false, true}) {
		char dir[] = "/tmp/conflux_static_pinned_XXXXXX";
		REQUIRE(::mkdtemp(dir) != nullptr);
		std::string const first = std::string{dir} + "/file.txt";
		std::string const second = std::string{dir} + "/other.txt";
		write_file(dir, "file.txt", "first-body");
		write_file(dir, "other.txt", "other-body");
		struct ::stat first_stat{};
		struct ::stat second_stat{};
		REQUIRE(::stat(first.c_str(), &first_stat) == 0);
		REQUIRE(::stat(second.c_str(), &second_stat) == 0);
		conflux::http::StaticOptions options{};
		options.file_cache.enabled = cached;
		conflux::http::Router router;
		router.serve_static("/s", std::string{dir}, options);
		ScopedTestServer server{mw_config(), std::move(router)};
		std::atomic_bool failed{};
		std::jthread writer{[&](std::stop_token stop) {
			while (!stop.stop_requested()) {
				if (::syscall(SYS_renameat2, AT_FDCWD, first.c_str(), AT_FDCWD, second.c_str(), RENAME_EXCHANGE) != 0) {
					failed.store(true);
					break;
				}
			}
		}};
		for (int i = 0; i < 80; ++i) {
			auto response = http_get_on(server.port(), "/s/file.txt");
			REQUIRE(response.starts_with("HTTP/1.1 200"));
			auto body = response_body(response);
			bool const known = body == "first-body" || body == "other-body";
			REQUIRE(known);
			auto const inode = body == "first-body" ? first_stat.st_ino : second_stat.st_ino;
			CHECK(
				extract_header(response, "ETag").ends_with(std::format("-{:x}\"", static_cast<std::uint64_t>(inode))));
		}
		writer.request_stop();
		writer.join();
		CHECK_FALSE(failed.load());
		server.stop();
		CHECK(::unlink(first.c_str()) == 0);
		CHECK(::unlink(second.c_str()) == 0);
		CHECK(::rmdir(dir) == 0);
	}
}

TEST_CASE(
	"static file cache: empty entries stay within the memory budget") {
	conflux::http::detail::StaticCacheStore cache;
	cache.put("disabled", {}, {}, 0);
	CHECK(cache.entries.empty());
	for (int i = 0; i < 64; ++i) {
		cache.put(std::format("empty-{}", i), {}, {}, 1024);
		CHECK(cache.total_bytes <= 1024);
	}
	CHECK_FALSE(cache.entries.empty());
	CHECK(cache.entries.size() < 64);
}

TEST_CASE(
	"static file serving: directories redirect before serving index or listing") {
	for (bool const offload: {false, true}) {
		char dir[] = "/tmp/conflux_static_slash_XXXXXX";
		REQUIRE(::mkdtemp(dir) != nullptr);
		REQUIRE(::mkdir((std::string{dir} + "/nested").c_str(), 0700) == 0);
		write_file(std::string{dir} + "/nested", "index.html", "index body");
		conflux::http::StaticOptions options{};
		options.directory_listing = true;
		if (offload) {
			options.offload_pool = std::make_shared<conflux::work::WorkPool>();
		}
		conflux::http::Router router;
		router.serve_static("/s", std::string{dir}, options);
		ScopedTestServer server{mw_config(), std::move(router)};
		auto response = http_get_on(server.port(), "/s/nested?value=a%20b");
		CHECK(response.starts_with("HTTP/1.1 308"));
		CHECK(extract_header(response, "Location") == "/s/nested/?value=a%20b");
		for (std::string_view const query: {"", "?", "?flag&x=%2f&x=1+2&&"}) {
			response = http_get_on(server.port(), std::string{"/s/nested"} + std::string{query});
			CHECK(response.starts_with("HTTP/1.1 308"));
			CHECK(extract_header(response, "Location") == std::string{"/s/nested/"} + std::string{query});
		}
		CHECK(response_body(http_get_on(server.port(), "/s/nested/")) == "index body");
		REQUIRE(::unlink((std::string{dir} + "/nested/index.html").c_str()) == 0);
		response = http_get_on(server.port(), "/s/nested");
		CHECK(response.starts_with("HTTP/1.1 308"));
		CHECK(http_get_on(server.port(), "/s/nested/").starts_with("HTTP/1.1 200"));
		server.stop();
		CHECK(::rmdir((std::string{dir} + "/nested").c_str()) == 0);
		CHECK(::rmdir(dir) == 0);
	}
}

TEST_CASE(
	"static file serving: filesystem root remains a valid mount") {
	char dir[] = "/tmp/conflux_static_root_XXXXXX";
	REQUIRE(::mkdtemp(dir) != nullptr);
	write_file(dir, "file.txt", "root mount");
	conflux::http::Router router;
	router.serve_static("/s", "/");
	ScopedTestServer server{mw_config(), std::move(router)};
	auto response = http_get_on(server.port(), std::string{"/s"} + dir + "/file.txt");
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response_body(response) == "root mount");
	server.stop();
	CHECK(::unlink((std::string{dir} + "/file.txt").c_str()) == 0);
	CHECK(::rmdir(dir) == 0);
}

TEST_CASE(
	"static HEAD ignores Range and avoids reading the representation") {
	char directory[] = "/tmp/conflux_static_head_range_XXXXXX";
	REQUIRE(::mkdtemp(directory) != nullptr);
	write_file(directory, "data.txt", "representation");
	auto config = mw_config();
	config.static_file_cache.enabled = true;
	conflux::http::Router router{config};
	router.serve_static("/files", std::string{directory});
	ScopedTestServer server{config, std::move(router)};
	for (std::string_view const range: {"bytes=0-0", "bytes=100-200"}) {
		LocalTcpClient client{server.port()};
		REQUIRE(
			client.send(
				std::format(
					"HEAD /files/data.txt HTTP/1.1\r\nHost: localhost\r\nRange: {}\r\nConnection: close\r\n\r\n",
					range))
			> 0);
		auto const response = client.read_until_close();
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(response.find("Content-Length: 14\r\n") != std::string::npos);
		CHECK(response.find("Content-Range:") == std::string::npos);
		CHECK(response.ends_with("\r\n\r\n"));
	}
	CHECK(server.metrics().static_files.mapped_responses == 0);
	CHECK(server.metrics().static_files.streamed_responses == 0);
	server.stop();
	REQUIRE(::unlink((std::string{directory} + "/data.txt").c_str()) == 0);
	REQUIRE(::rmdir(directory) == 0);
}

TEST_CASE(
	"static file writes share admission across root and parent directory aliases") {
	char dir[] = "/tmp/conflux_static_alias_XXXXXX";
	REQUIRE(::mkdtemp(dir) != nullptr);
	auto const nested = std::string{dir} + "/nested";
	REQUIRE(::mkdir(nested.c_str(), 0700) == 0);
	REQUIRE(::symlink("nested", (std::string{dir} + "/alias").c_str()) == 0);
	for (std::string_view root_alias: {"/./nested", "/alias"}) {
		auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
		conflux::http::StaticOptions options{};
		options.allow_put = true;
		options.offload_pool = pool;
		conflux::http::Router router;
		router.serve_static("/first", std::string{dir}, options);
		router.serve_static("/second", std::string{dir} + std::string{root_alias}, options);
		std::promise<void> entered;
		auto started = entered.get_future();
		std::promise<void> release;
		auto gate = release.get_future().share();
		REQUIRE(pool->enqueue([&entered, gate] {
			entered.set_value();
			gate.wait();
		}));
		auto const blocking = started.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
		CHECK(blocking);
		conflux::http::OwnedRequest request;
		request.method = "PUT";
		request.path = "/first/nested/item.txt";
		request.body = "first";
		request.headers.set("If-None-Match", "*");
		auto first = router.dispatch(request);
		request.path = "/second/item.txt";
		request.body = "second";
		auto const second = router.dispatch(request);
		release.set_value();
		REQUIRE(first.is_deferred());
		CHECK(second.status == 503);
		CHECK(second.headers["Retry-After"] == "1");
		auto pending = first.deferred_response_ptr();
		REQUIRE(wait_until([&] { return pending->is_ready(); }, std::chrono::seconds{2}, std::chrono::milliseconds{1}));
		auto result = pending->take_ready();
		REQUIRE(result);
		CHECK(result->status == 201);
		request.path = "/second/item.txt";
		auto const stale = router.dispatch(request);
		CHECK(stale.status == 412);
		CHECK(::unlink((nested + "/item.txt").c_str()) == 0);
	}
	CHECK(::unlink((std::string{dir} + "/alias").c_str()) == 0);
	CHECK(::rmdir(nested.c_str()) == 0);
	CHECK(::rmdir(dir) == 0);
}

TEST_CASE(
	"static file cache evicts the least recently used entries when one admission needs many victims") {
	conflux::http::detail::StaticCacheStore cache;
	constexpr std::size_t budget = 32768;
	for (int i = 0; i < 24; ++i) {
		conflux::http::detail::StaticCacheEntry entry{.body = std::string(256, 'x')};
		cache.put(std::format("file-{}", i), {}, std::move(entry), budget);
	}
	REQUIRE(cache.entries.size() == 24);
	struct ::stat metadata{};
	REQUIRE(cache.get("file-0", {}, metadata));
	conflux::http::detail::StaticCacheEntry large{.body = std::string(24000, 'y')};
	cache.put("large", {}, std::move(large), budget);
	CHECK(cache.total_bytes <= budget);
	REQUIRE(cache.get("large", {}, metadata));
	CHECK(cache.get("file-0", {}, metadata));
	CHECK_FALSE(cache.get("file-1", {}, metadata));
	cache.evict("large", {});
	CHECK(cache.total_bytes <= budget);
}

TEST_CASE(
	"static jobs retain mount state after router destruction") {
	char directory[] = "/tmp/conflux_static_lifetime_XXXXXX";
	REQUIRE(::mkdtemp(directory) != nullptr);
	write_file(directory, "item.txt", "original");
	for (std::string_view method: {"GET", "PUT", "DELETE"}) {
		auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
		std::promise<void> entered;
		auto started = entered.get_future();
		std::promise<void> release;
		auto gate = release.get_future().share();
		REQUIRE(pool->enqueue([&entered, gate] {
			entered.set_value();
			gate.wait();
		}));
		auto const blocked = started.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
		CHECK(blocked);
		std::optional<conflux::http::Response> response;
		{
			conflux::http::StaticOptions options{};
			options.offload_pool = pool;
			options.allow_put = true;
			options.allow_delete = true;
			conflux::http::Router router;
			router.serve_static("/files", directory, options);
			conflux::http::OwnedRequest request;
			request.method = method;
			request.path = "/files/item.txt";
			request.body = "updated";
			response.emplace(router.dispatch(request));
		}
		release.set_value();
		REQUIRE(response->is_deferred());
		auto pending = response->deferred_response_ptr();
		REQUIRE(wait_until([&] { return pending->is_ready(); }, std::chrono::seconds{2}, std::chrono::milliseconds{1}));
		auto ready = pending->take_ready();
		REQUIRE(ready);
		CHECK(ready->status == (method == "GET" ? 200 : 204));
		pool->drain_and_stop();
	}
	REQUIRE(::rmdir(directory) == 0);
}

TEST_CASE(
	"static HEAD with compression preserves identity metadata at zero compression threshold") {
	auto directory = (std::filesystem::temp_directory_path() / "conflux_static_head_compress_XXXXXX").string();
	REQUIRE(::mkdtemp(directory.data()) != nullptr);
	struct DirectoryCleanup {
		std::string path;
		~DirectoryCleanup() noexcept {
			std::error_code error;
			auto const _ = std::filesystem::remove_all(path, error);
		}
	};
	DirectoryCleanup const cleanup{directory};
	write_file(directory, "data.txt", std::string(1024, 'A'));
	conflux::http::Router router;
	router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	router.serve_static("/files", directory, {.precompressed = false});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const identity = head_static_on(server.port(), "/files/data.txt", "Accept-Encoding: gzip\r\n");
	REQUIRE(identity.starts_with("HTTP/1.1 200"));
	CHECK(extract_header(identity, "Content-Length") == "1024");
	CHECK(extract_header(identity, "Content-Encoding").empty());
	CHECK(extract_header(identity, "ETag").starts_with('"'));
	CHECK(extract_header(identity, "Vary") == "Accept-Encoding");
	CHECK(response_body(identity).empty());
	auto const forced = head_static_on(server.port(), "/files/data.txt", "Accept-Encoding: gzip, identity;q=0\r\n");
	REQUIRE(forced.starts_with("HTTP/1.1 406"));
	CHECK(extract_header(forced, "Content-Encoding").empty());
	CHECK(extract_header(forced, "Content-Length") == "0");
	CHECK(response_body(forced).empty());
}

TEST_CASE(
	"static ranges ignore malformed syntax for empty and nonempty representations",
	"[http][static]") {
	auto directory = (std::filesystem::temp_directory_path() / "conflux_static_range_syntax_XXXXXX").string();
	REQUIRE(::mkdtemp(directory.data()) != nullptr);
	StaticDirectoryCleanup const cleanup{directory};
	write_file(directory, "empty.txt", "");
	write_file(directory, "data.txt", "0123456789");
	for (bool const offload: {false, true}) {
		conflux::http::StaticOptions options;
		if (offload) {
			options.offload_pool = std::make_shared<conflux::work::WorkPool>();
		}
		conflux::http::Router router;
		router.serve_static("/files", directory, options);
		ScopedTestServer server{mw_config(), std::move(router)};
		for (std::string_view const file: {"empty.txt", "data.txt"}) {
			for (std::string_view const range:
				 {"bytes=abc-def", "bytes=0-no", "bytes=-bad", "bytes=-", "bytes=3-2", "bytes=0-1,3-4"}) {
				CAPTURE(offload, file, range);
				auto const response = get_with_extra_header(
					server.port(),
					std::string{"/files/"} + std::string{file},
					std::format("Range: {}\r\n", range));
				CHECK(response.starts_with("HTTP/1.1 200"));
				CHECK(extract_header(response, "Content-Range").empty());
				CHECK(response_body(response) == (file == "empty.txt" ? "" : "0123456789"));
			}
		}
		for (std::string_view const range: {"bytes=0-0", "bytes=0-", "bytes=-1", "bytes=-0"}) {
			auto const response =
				get_with_extra_header(server.port(), "/files/empty.txt", std::format("Range: {}\r\n", range));
			CHECK(response.starts_with("HTTP/1.1 416"));
			CHECK(extract_header(response, "Content-Range") == "bytes */0");
			CHECK(response_body(response).empty());
		}
		auto const partial = get_with_extra_header(server.port(), "/files/data.txt", "Range: bytes=3-4\r\n");
		CHECK(partial.starts_with("HTTP/1.1 206"));
		CHECK(response_body(partial) == "34");
	}
}

TEST_CASE(
	"static directory listings negotiate identity and expose their Vary dimension",
	"[http][static]") {
	auto directory = (std::filesystem::temp_directory_path() / "conflux_static_listing_encoding_XXXXXX").string();
	REQUIRE(::mkdtemp(directory.data()) != nullptr);
	StaticDirectoryCleanup const cleanup{directory};
	write_file(directory, "entry.txt", "listing entry");
	for (bool const offload: {false, true}) {
		conflux::http::StaticOptions options;
		options.directory_listing = true;
		if (offload) {
			options.offload_pool = std::make_shared<conflux::work::WorkPool>();
		}
		conflux::http::Router router;
		router.serve_static("/files", directory, options);
		ScopedTestServer server{mw_config(), std::move(router)};
		for (std::string_view const method: {"GET", "HEAD"}) {
			for (std::string_view const encoding: {"identity;q=0, *;q=0", "identity;q=0, gzip", "*;q=0"}) {
				CAPTURE(offload, method, encoding);
				auto const response = raw_request_on(
					server.port(),
					method,
					"/files/",
					{},
					std::format("Accept-Encoding: {}\r\n", encoding));
				CHECK(response.starts_with("HTTP/1.1 406"));
				CHECK(extract_header(response, "Vary") == "Accept-Encoding");
				CHECK(extract_header(response, "Content-Length") == "0");
				CHECK(response_body(response).empty());
			}
			for (std::string_view const headers:
				 {"", "Accept-Encoding: gzip\r\n", "Accept-Encoding: identity;q=0.1, *;q=0\r\n"}) {
				auto const response = raw_request_on(server.port(), method, "/files/", {}, headers);
				CHECK(response.starts_with("HTTP/1.1 200"));
				CHECK(extract_header(response, "Vary") == "Accept-Encoding");
				CHECK(extract_header(response, "Content-Encoding").empty());
				if (method == "HEAD") {
					CHECK(response_body(response).empty());
				} else {
					CHECK(response_body(response).contains("entry.txt"));
				}
			}
		}
		auto const redirect = raw_request_on(server.port(), "GET", "/files", {}, "Accept-Encoding: identity;q=0\r\n");
		CHECK(redirect.starts_with("HTTP/1.1 308"));
	}
}

TEST_CASE(
	"static HTTP/1.0 responses preserve the version across streamed and offloaded mapped files",
	"[http.static][review-regression]") {
	char directory[] = "/tmp/conflux_http10_static_XXXXXX";
	REQUIRE(::mkdtemp(directory) != nullptr);
	StaticDirectoryCleanup const cleanup{directory};
	write_file(directory, "file.txt", "file-body");
	for (bool const offload: {false, true}) {
		CAPTURE(offload);
		conflux::http::StaticOptions options;
		if (offload) {
			options.offload_pool = std::make_shared<conflux::work::WorkPool>();
		}
		conflux::http::Router router;
		router.serve_static("/s", directory, options);
		ScopedTestServer server{mw_config(), std::move(router)};
		LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{2});
		constexpr std::string_view request{
			"GET /s/file.txt HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"
			"GET /s/file.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"};
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		auto const received = read_until_close_with_state(client.fd());
		REQUIRE(received.closed());
		CHECK(received.bytes.starts_with("HTTP/1.0 200"));
		CHECK(received.bytes.find("file-bodyHTTP/1.1 200") != std::string::npos);
		CHECK(received.bytes.ends_with("file-body"));
	}
}

TEST_CASE(
	"static asynchronous DELETE retains containment when the parent changes before submission",
	"[http.static][review-regression]") {
	char mounted[] = "/tmp/conflux_delete_root_XXXXXX";
	char outside[] = "/tmp/conflux_delete_outside_XXXXXX";
	REQUIRE(::mkdtemp(mounted) != nullptr);
	StaticDirectoryCleanup const mounted_cleanup{mounted};
	REQUIRE(::mkdtemp(outside) != nullptr);
	StaticDirectoryCleanup const outside_cleanup{outside};
	auto const nested = std::string{mounted} + "/nested";
	auto const moved = std::string{mounted} + "/moved";
	REQUIRE(std::filesystem::create_directory(nested));
	write_file(nested, "file.txt", "mounted-body");
	write_file(outside, "file.txt", "outside-body");
	std::atomic_bool deferred{};
	std::atomic_int mutation_error{};
	conflux::http::Router router;
	router.use([&](conflux::http::RequestView const &request, conflux::http::Router::Handler const &next) {
		auto response = next(request);
		if (request.method == "DELETE" && response.is_deferred()) {
			deferred.store(true);
			std::error_code error;
			std::filesystem::rename(nested, moved, error);
			if (!error) {
				std::filesystem::create_directory_symlink(outside, nested, error);
			}
			if (error) {
				std::cerr << "static delete parent mutation failed: " << error.message() << '\n';
				mutation_error.store(error.value());
			}
		}
		return response;
	});
	router.serve_static("/files", mounted, {.allow_delete = true});
	auto config = mw_config();
	config.fixed_buffer_slabs = 4;
	config.fixed_buffer_bytes = 64UZ * 1024UZ;
	config.splice_pipe_pairs = 4;
	config.rings = 1;
	config.sqpoll = false;
	ScopedTestServer server{config, std::move(router)};
	auto const response = raw_request_on(server.port(), "DELETE", "/files/nested/file.txt");
	CHECK(deferred.load());
	CHECK(mutation_error.load() == 0);
	CHECK(response.starts_with("HTTP/1.1 500"));
	CHECK(std::filesystem::exists(moved + "/file.txt"));
	std::ifstream preserved{std::string{outside} + "/file.txt"};
	CHECK(std::string{std::istreambuf_iterator<char>{preserved}, std::istreambuf_iterator<char>{}} == "outside-body");
}
