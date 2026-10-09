// Plain TU for consistency with the HTTP E2E test sources.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.http.extended;
import conflux.net.app;
import conflux.net.observability;
import conflux.json;
import conflux.net.config;
import conflux.net.http.realtime;
import conflux.net.http.static_files;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

namespace {
namespace chttp = conflux::http;

conflux::work::Task<void> short_async_test_delay() {
	auto task_source = conflux::work::root::make_task_source<int>();
	auto gate = std::move(std::get<0>(task_source));
	auto source = std::move(std::get<1>(task_source));
	std::thread([source = std::move(source)] mutable {
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
		auto _ = source.try_set_value(conflux::work::root::Success<int>{0});
	}).detach();
	auto _ = co_await std::move(gate);
}

conflux::work::Task<chttp::Response> async_body_text_echo(
	chttp::BodyText const &body) {
	co_await short_async_test_delay();
	co_return chttp::text(body.get());
}

conflux::work::Task<chttp::CreatedBody<std::string>> async_body_text_created(
	chttp::BodyText const &body) {
	co_await short_async_test_delay();
	co_return chttp::created(chttp::Json{std::string{body.get()}});
}

conflux::work::Task<chttp::Response> async_request_view_echo(
	chttp::RequestView const &req) {
	co_await short_async_test_delay();
	co_return chttp::text(std::format("{}:{}", req.header("x-check"), req.body));
}

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

struct TempTreeCleanup {
	std::filesystem::path root;

	~TempTreeCleanup() {
		std::error_code ec;
		auto _ = std::filesystem::remove_all(root, ec);
	}
};

[[nodiscard]] std::filesystem::path unique_upload_temp_root() {
	return std::filesystem::temp_directory_path()
		 / std::format("conflux-upload-save-{}", std::chrono::steady_clock::now().time_since_epoch().count());
}

[[nodiscard]] std::string read_text_file(
	std::filesystem::path const &path) {
	std::ifstream in{path};
	return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

[[nodiscard]] bool wait_for_http_app_ready(
	std::uint16_t port) {
	conflux::tests::wait_for_server(port);
	std::string_view const probe =
		"GET /__conflux_ready_probe__ HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	for (int i = 0; i < 20; ++i) {
		conflux::tests::LocalTcpClient client{port};
		client.set_recv_timeout(std::chrono::seconds{1});
		if (client.send(probe) == static_cast<ssize_t>(probe.size())) {
			auto response = client.read_headers();
			if (response.starts_with("HTTP/1.1 ")) {
				return true;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	return false;
}

} // namespace

TEST_CASE(
	"http app: try_server constructs server without throwing",
	"[http][app]") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
}

TEST_CASE(
	"http app: facade forwards websocket and static route registration",
	"[http][app]") {
	auto app = chttp::App::default_server();
	auto &ws_app = app.ws("/ws", [](conflux::http::RequestView const &, conflux::http::WsConn &) {});
	CHECK(&ws_app == &app);
	auto &sse_app =
		app.sse("/events", [](conflux::http::RequestView const &, std::shared_ptr<conflux::http::SseChannel> const &) {
		});
	CHECK(&sse_app == &app);
	auto &static_app = app.serve_static("/assets", std::filesystem::temp_directory_path().string());
	CHECK(&static_app == &app);

	auto routes = app.routes();
	REQUIRE(routes.size() == 2);
	CHECK(routes[0].method == "GET");
	CHECK(routes[0].path == "/ws");
	CHECK(routes[0].handler_kind == "ws");
	CHECK(routes[1].method == "GET");
	CHECK(routes[1].path == "/events");
	CHECK(routes[1].handler_kind == "sse");
}

TEST_CASE(
	"http app: generic route registration and introspection stay on facade",
	"[http][app]") {
	auto app = chttp::App::default_server();
	auto &added = app.add("REPORT", "/reports/{id}", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::string{req.params["id"]});
	});
	CHECK(&added == &app);

	auto &ctx_added = app.add_context(
		"POST",
		"/jobs/{id}",
		[](conflux::http::RequestView const &,
		   chttp::RequestContext const &) -> conflux::work::root::Task<conflux::http::Response> {
			auto [task, source] = conflux::work::root::make_task_source<conflux::http::Response>();
			(void)source.try_set_value(
				conflux::work::root::Success<conflux::http::Response>{conflux::http::Response::text("queued")});
			return std::move(task);
		});
	CHECK(&ctx_added == &app);
	CHECK(chttp::router(app).has_context_routes());

	auto infos = chttp::route_infos(app);
	REQUIRE(infos.size() == 2);
	CHECK(infos[0].method == "REPORT");
	CHECK(infos[0].path_pattern == "/reports/{id}");
	REQUIRE(infos[0].path_params.size() == 1);
	CHECK(infos[0].path_params[0] == "id");
	CHECK(infos[1].method == "POST");
	CHECK(infos[1].path_pattern == "/jobs/{id}");
	REQUIRE(infos[1].path_params.size() == 1);
	CHECK(infos[1].path_params[0] == "id");

	auto routes = app.routes();
	REQUIRE(routes.size() == 2);
	CHECK(routes[0].path == "/reports/{id}");
	CHECK(routes[0].handler_kind == "app");
	CHECK(routes[1].path == "/jobs/{id}");
	CHECK(routes[1].handler_kind == "context");
}

TEST_CASE(
	"async extracted body reference survives suspension") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/async-body-ref", async_body_text_echo);
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/async-body-ref", "text/plain", "borrowed-body");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "borrowed-body");
}

TEST_CASE(
	"async extracted non-response task keeps extractor references alive") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/async-created-ref", async_body_text_created);
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/async-created-ref", "text/plain", "created-body");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 201 Created"));
	REQUIRE(extract_body(resp) == "\"created-body\"");
}

TEST_CASE(
	"async request view handler survives suspension") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/async-request-view", async_request_view_echo);
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_request_on(
		(*server)->port(),
		"POST",
		"/async-request-view",
		"text/plain",
		"borrowed-body",
		"X-Check: alive\r\n"
		"Connection: close\r\n");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "alive:borrowed-body");
}

TEST_CASE(
	"upload body handlers see streaming body instead of buffered request body") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post(
		"/stream-upload",
		[](chttp::RequestView req, chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
			std::string payload;
			while (true) {
				auto read = co_await body.read();
				if (!read) {
					co_return chttp::upload_error_response(read.error());
				}
				if (!*read) {
					break;
				}
				payload += (*read)->text_view();
			}
			co_return chttp::text(
				std::format("{}:{}:{}:{}", req.body.empty(), req.form.size(), req.files.size(), payload));
		});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp =
		conflux::tests::http_post_on((*server)->port(), "/stream-upload", "application/x-www-form-urlencoded", "a=b");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "true:0:0:a=b");
}

TEST_CASE(
	"upload body handler starts before HTTP/1 content-length body completes") {
	auto handler_started = std::make_shared<std::atomic_bool>(false);
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [handler_started](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		handler_started->store(true, std::memory_order_release);
		std::string payload;
		while (true) {
			auto read = co_await body.read();
			if (!read) {
				co_return chttp::upload_error_response(read.error());
			}
			if (!*read) {
				break;
			}
			payload += (*read)->text_view();
		}
		co_return chttp::text(payload);
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	auto sent = client.send(
		"POST /stream-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Length: 6\r\n"
		"Connection: close\r\n\r\n");
	REQUIRE(sent > 0);
	REQUIRE(
		conflux::tests::wait_until(
			[&] { return handler_started->load(std::memory_order_acquire); },
			std::chrono::seconds{2},
			std::chrono::milliseconds{5}));
	sent = client.send("abcdef");
	REQUIRE(sent == 6);
	auto resp = client.read_one_response();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "abcdef");
}

TEST_CASE(
	"multipart upload streams HTTP/1 parts before the request body completes") {
	auto handler_started = std::make_shared<std::atomic_bool>(false);
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post(
		"/multipart-upload",
		[handler_started](chttp::MultipartUpload upload) -> conflux::work::Task<chttp::Response> {
			handler_started->store(true, std::memory_order_release);
			std::string result;
			while (true) {
				auto next = co_await upload.read();
				if (!next) {
					co_return chttp::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				if (auto const *begin = std::get_if<chttp::MultipartPartBegin>(&**next)) {
					result += std::format("[{}:{}]", begin->name, begin->filename);
				} else if (auto const *data = std::get_if<chttp::MultipartPartData>(&**next)) {
					result += data->text_view();
				} else {
					result += "[/]";
				}
			}
			co_return chttp::text(result);
		});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	auto const body = std::string{
		"--live-boundary\r\n"
		"Content-Disposition: form-data; name=\"upload\"; filename=\"live.txt\"\r\n"
		"Content-Type: text/plain\r\n\r\n"
		"streamed-file\r\n"
		"--live-boundary--\r\n"};
	auto const prefix_size = std::size_t{7};
	auto const request_head = std::format(
		"POST /multipart-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Type: multipart/form-data; boundary=live-boundary\r\n"
		"Content-Length: {}\r\n"
		"Connection: close\r\n\r\n",
		body.size());
	REQUIRE(client.send(request_head + body.substr(0, prefix_size)) > 0);
	REQUIRE(
		conflux::tests::wait_until(
			[&] { return handler_started->load(std::memory_order_acquire); },
			std::chrono::seconds{2},
			std::chrono::milliseconds{5}));
	REQUIRE(client.send(body.substr(prefix_size)) > 0);
	auto resp = client.read_one_response();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	CHECK(extract_body(resp) == "[upload:live.txt]streamed-file[/]");
}

TEST_CASE(
	"multipart upload reports malformed HTTP/1 bodies in upload metrics") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/multipart-upload", [](chttp::MultipartUpload upload) -> conflux::work::Task<chttp::Response> {
		auto discarded = co_await upload.discard();
		if (!discarded) {
			co_return chttp::upload_error_response(discarded.error());
		}
		co_return chttp::text("unexpected");
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto const body = std::string{
		"--broken\r\n"
		"Content-Disposition: form-data; name=\"field\"\r\n\r\n"
		"value"};
	auto resp = conflux::tests::http_post_on(
		(*server)->port(),
		"/multipart-upload",
		"multipart/form-data; boundary=broken",
		body);
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto const metrics = (*server)->metrics();
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 400 Bad Request"));
	CHECK(metrics.uploads.multipart_parse_errors == 1);
}

TEST_CASE(
	"upload body handler streams HTTP/1 chunked request body") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		std::string payload;
		while (true) {
			auto read = co_await body.read();
			if (!read) {
				co_return chttp::upload_error_response(read.error());
			}
			if (!*read) {
				break;
			}
			payload += (*read)->text_view();
		}
		co_return chttp::text(payload);
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	auto sent = client.send(
		"POST /stream-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Transfer-Encoding: chunked\r\n"
		"Connection: close\r\n\r\n"
		"2\r\nab\r\n");
	REQUIRE(sent > 0);
	sent = client.send("4\r\ncdef\r\n0\r\n\r\n");
	REQUIRE(sent > 0);
	auto resp = client.read_until_close();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "abcdef");
}

TEST_CASE(
	"upload body handler early return cancels HTTP/1 upload and closes connection") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [](chttp::UploadBody) -> conflux::work::Task<chttp::Response> {
		co_return chttp::text("done");
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	auto sent = client.send(
		"POST /stream-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Length: 100\r\n"
		"Connection: keep-alive\r\n\r\n");
	REQUIRE(sent > 0);
	auto resp = client.read_until_close();
	auto metrics = (*server)->metrics();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Connection: close\r\n") != std::string::npos);
	REQUIRE(extract_body(resp) == "done");
	CHECK(metrics.uploads.canceled_by_handler == 1);
}

TEST_CASE(
	"upload body handler sends HTTP/1 100 Continue before streaming body") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		std::string payload;
		while (true) {
			auto read = co_await body.read();
			if (!read) {
				co_return chttp::upload_error_response(read.error());
			}
			if (!*read) {
				break;
			}
			payload += (*read)->text_view();
		}
		co_return chttp::text(payload);
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	REQUIRE(wait_for_http_app_ready((*server)->port()));
	conflux::tests::LocalTcpClient client{(*server)->port()};
	std::string_view const body = "abcdef";
	auto sent = client.send(
		std::format(
			"POST /stream-upload HTTP/1.1\r\n"
			"Host: localhost\r\n"
			"Content-Length: {}\r\n"
			"Expect: 100-continue\r\n"
			"Connection: close\r\n\r\n",
			body.size()));
	REQUIRE(sent > 0);
	auto interim = client.read_headers();
	REQUIRE(interim.starts_with("HTTP/1.1 100 Continue"));
	sent = client.send(body);
	REQUIRE(sent == static_cast<ssize_t>(body.size()));
	auto resp = client.read_until_close();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == body);
}

TEST_CASE(
	"upload body route-local chunked limit fails pending HTTP/1 read") {
	auto observed = std::make_shared<std::atomic<int>>(-1);
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.config().direct_accept = false;
	app.config().fixed_buffer_slabs = 0;
	app.config().send_buffer_slabs = 0;
	app.post(
		   "/stream-upload",
		   [observed](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
			   while (true) {
				   auto read = co_await body.read();
				   if (!read) {
					   observed->store(static_cast<int>(read.error().kind), std::memory_order_release);
					   co_return chttp::upload_error_response(read.error());
				   }
				   if (!*read) {
					   break;
				   }
			   }
			   co_return chttp::text("unexpected");
		   })
		.max_body_size(3);
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	client.set_recv_timeout(std::chrono::seconds{5});
	auto sent = client.send(
		"POST /stream-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Transfer-Encoding: chunked\r\n"
		"Connection: close\r\n\r\n"
		"2\r\nab\r\n");
	REQUIRE(sent > 0);
	sent = client.send("4\r\ncdef\r\n0\r\n\r\n");
	REQUIRE(sent > 0);
	bool const observed_before_drain = conflux::tests::wait_until(
		[&] {
			return observed->load(std::memory_order_acquire)
				== static_cast<int>(chttp::UploadErrorKind::body_too_large);
		},
		std::chrono::seconds{2},
		std::chrono::milliseconds{10});
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto metrics = (*server)->metrics();
	auto _ = report;
	REQUIRE(observed_before_drain);
	REQUIRE(observed->load(std::memory_order_acquire) == static_cast<int>(chttp::UploadErrorKind::body_too_large));
	CHECK(metrics.uploads.body_too_large == 1);
	CHECK(metrics.uploads.queue_backpressure_events == 0);
}

TEST_CASE(
	"upload body concurrent reads fail both HTTP/1 reads terminally") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		auto first = body.read();
		auto second = body.read();
		auto second_read = co_await std::move(second);
		auto first_read = co_await std::move(first);
		if (!first_read
			&& !second_read
			&& first_read.error().kind == chttp::UploadErrorKind::cancelled
			&& second_read.error().kind == chttp::UploadErrorKind::cancelled) {
			auto later = co_await body.read();
			if (!later && later.error().kind == chttp::UploadErrorKind::cancelled) {
				co_return chttp::text("cancelled");
			}
		}
		co_return chttp::text("unexpected");
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/stream-upload", "application/octet-stream", "abc");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "cancelled");
}

TEST_CASE(
	"upload body pending HTTP/1 read completes with timeout") {
	auto observed = std::make_shared<std::atomic<int>>(-1);
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.config().request_timeout_ms = 1000;
	app.config().tls_sniff_timeout_ms = 0;
	app.config().direct_accept = false;
	app.config().fixed_buffer_slabs = 0;
	app.config().send_buffer_slabs = 0;
	app.post("/stream-upload", [observed](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		auto read = co_await body.read();
		if (!read) {
			observed->store(static_cast<int>(read.error().kind), std::memory_order_release);
			co_return chttp::upload_error_response(read.error());
		}
		co_return chttp::text("unexpected");
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	conflux::tests::LocalTcpClient client{(*server)->port()};
	client.set_recv_timeout(std::chrono::seconds{5});
	auto sent = client.send(
		"POST /stream-upload HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Length: 6\r\n"
		"Connection: close\r\n\r\n");
	REQUIRE(sent > 0);
	bool const observed_before_drain = conflux::tests::wait_until(
		[&] { return observed->load(std::memory_order_acquire) == static_cast<int>(chttp::UploadErrorKind::timeout); },
		std::chrono::seconds{3},
		std::chrono::milliseconds{10});
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(observed_before_drain);
	REQUIRE(observed->load(std::memory_order_acquire) == static_cast<int>(chttp::UploadErrorKind::timeout));
}

TEST_CASE(
	"upload body save_to creates parent directories and writes bounded chunks") {
	TempTreeCleanup cleanup{.root = unique_upload_temp_root()};
	auto path = cleanup.root / "nested" / "payload.txt";
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/save", [path](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		auto saved = co_await body.save_to(
			path,
			chttp::UploadSaveOptions{.overwrite = false, .create_parent_dirs = true, .buffer_size = 2});
		if (!saved) {
			co_return chttp::upload_error_response(saved.error());
		}
		co_return chttp::text(std::format("{}", saved->bytes_written));
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/save", "application/octet-stream", "abcdef");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "6");
	REQUIRE(std::filesystem::exists(path));
	REQUIRE(read_text_file(path) == "abcdef");
}

TEST_CASE(
	"upload body save_to refuses overwrite without touching existing file") {
	TempTreeCleanup cleanup{.root = unique_upload_temp_root()};
	REQUIRE(std::filesystem::create_directories(cleanup.root));
	auto path = cleanup.root / "payload.txt";
	{
		std::ofstream out{path};
		out << "original";
	}
	REQUIRE(read_text_file(path) == "original");

	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/save", [path](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		auto saved = co_await body.save_to(path, chttp::UploadSaveOptions{.overwrite = false});
		if (!saved) {
			co_return chttp::upload_error_response(saved.error());
		}
		co_return chttp::text(std::format("{}", saved->bytes_written));
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/save", "application/octet-stream", "new");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 500 Internal Server Error"));
	REQUIRE(read_text_file(path) == "original");
}

TEST_CASE(
	"upload body save_to max_bytes removes partial file") {
	TempTreeCleanup cleanup{.root = unique_upload_temp_root()};
	auto path = cleanup.root / "nested" / "payload.txt";

	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/save", [path](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		auto saved = co_await body.save_to(
			path,
			chttp::UploadSaveOptions{.create_parent_dirs = true, .max_bytes = 3, .buffer_size = 2});
		if (!saved) {
			co_return chttp::upload_error_response(saved.error());
		}
		co_return chttp::text(std::format("{}", saved->bytes_written));
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/save", "application/octet-stream", "abcdef");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 413 "));
	REQUIRE_FALSE(std::filesystem::exists(path));
}

TEST_CASE(
	"upload body metrics track HTTP/1 streaming lifecycle") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.post("/stream-upload", [](chttp::UploadBody body) -> conflux::work::Task<chttp::Response> {
		std::uint64_t total{};
		while (true) {
			auto read = co_await body.read();
			if (!read) {
				co_return chttp::upload_error_response(read.error());
			}
			if (!*read) {
				break;
			}
			total += (*read)->bytes().size();
		}
		co_return chttp::text(std::format("{}", total));
	});
	REQUIRE(app.validate().ok());
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/stream-upload", "application/octet-stream", "abcdef");
	auto metrics = (*server)->metrics();
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	auto _ = report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "6");
	CHECK(metrics.uploads.streams_started == 1);
	CHECK(metrics.uploads.bytes_received == 6);
	CHECK(metrics.uploads.bytes_consumed == 6);
}

TEST_CASE(
	"async context route timeout returns gateway timeout and cancels handler with deadline") {
	namespace root = conflux::work::root;

	std::atomic<int> observed_reason{-1};
	auto cfg = chttp::Config::public_server();
	cfg.port = 0;
	cfg.rings = 1;
	cfg.ring_entries = 64;
	cfg.startup_banner = false;
	conflux::http::Router router;
	auto timeout = std::make_shared<std::chrono::milliseconds>(25);
	router.add_context_with_timeout(
		"POST",
		"/async-timeout",
		timeout,
		[&observed_reason](conflux::http::RequestView const &, chttp::RequestContext const &)
			-> conflux::work::Task<chttp::Response> {
			auto source_slot = std::make_shared<std::optional<root::TaskSource<chttp::Response>>>();
			auto [task, source] = root::make_cancellable_task_source<chttp::Response>(
				[&observed_reason, source_slot](root::CancelReason reason) noexcept {
					observed_reason.store(static_cast<int>(reason), std::memory_order_release);
					if (*source_slot) {
						auto source = std::move(**source_slot);
						source_slot->reset();
						(void)source.try_set_cancelled(reason);
					}
				});
			source_slot->emplace(std::move(source));
			return std::move(task);
		});
	auto port = conflux::tests::test_servers().start(cfg, std::move(router));
	auto resp = conflux::tests::http_post_on(port, "/async-timeout", "text/plain", "body");
	REQUIRE(resp.starts_with("HTTP/1.1 504 Gateway Timeout"));
	REQUIRE(
		conflux::tests::wait_until(
			[&] {
				return observed_reason.load(std::memory_order_acquire)
					== static_cast<int>(root::CancelReason::deadline);
			},
			std::chrono::milliseconds{500},
			std::chrono::milliseconds{10}));
}

TEST_CASE(
	"async middleware request view survives suspension") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.use(
		[](chttp::RequestView const &req,
		   chttp::RequestContext const &ctx,
		   auto const &next) -> conflux::work::Task<chttp::Response> {
			auto task_source = conflux::work::root::make_task_source<int>();
			auto gate = std::move(std::get<0>(task_source));
			auto source = std::move(std::get<1>(task_source));
			std::thread([source = std::move(source)] mutable {
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
				(void)source.try_set_value(conflux::work::root::Success<int>{0});
			}).detach();
			(void)co_await std::move(gate);
			auto response = co_await next(req, ctx);
			response.headers.set("x-async-middleware-view", std::string{req.header("x-check")});
			co_return response;
		});
	app.post("/async-middleware-view", [](chttp::BodyText const &body) { return chttp::text(body.get()); });
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_request_on(
		(*server)->port(),
		"POST",
		"/async-middleware-view",
		"text/plain",
		"borrowed-body",
		"X-Check: alive\r\n"
		"Connection: close\r\n");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("x-async-middleware-view: alive") != std::string::npos);
	REQUIRE(extract_body(resp) == "borrowed-body");
}

TEST_CASE(
	"async middleware keeps its downstream synchronous route after router destruction") {
	namespace root = conflux::work::root;

	auto [gate, source] = root::make_task_source<int>();
	auto gate_slot = std::make_shared<std::optional<root::Task<int>>>(std::move(gate));
	auto marker = std::make_shared<std::string>("retained");
	std::weak_ptr<std::string> const weak_marker{marker};
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	std::weak_ptr<conflux::work::WorkPool> const weak_pool{pool};
	auto router = std::make_unique<chttp::Router>();
	router->set_work_pool(std::move(pool));
	router->use_async(
		[gate_slot, marker](
			chttp::RequestView const &req,
			chttp::RequestContext const &ctx,
			chttp::Router::ContextHandler const &next) -> conflux::work::Task<chttp::Response> {
			auto pending = std::move(**gate_slot);
			gate_slot->reset();
			auto _ = co_await std::move(pending);
			auto rewritten = req;
			rewritten.path = "/retained";
			auto response = co_await next(rewritten, ctx);
			response.headers.set("x-marker", *marker);
			co_return response;
		});
	router->use_async(
		[](chttp::RequestView const &req,
		   chttp::RequestContext const &ctx,
		   chttp::Router::ContextHandler const &next) -> conflux::work::Task<chttp::Response> {
			auto response = co_await next(req, ctx);
			response.headers.set("x-downstream", "retained");
			co_return response;
		});
	router->get("/retained", [](chttp::RequestView const &req) {
		return chttp::Response::text(std::format("{}:{}", req.header("x-check"), req.body));
	});
	marker.reset();
	chttp::OwnedRequest req;
	req.method = "GET";
	req.path = "/original";
	req.headers.set("x-check", "alive");
	req.body = "owned-body";
	auto dispatched = router->dispatch_context(req, chttp::RequestContext{});
	REQUIRE(dispatched.has_value());
	REQUIRE(dispatched->is_deferred());
	auto deferred = dispatched->deferred_response_ptr();
	REQUIRE_FALSE(deferred->is_ready());
	router.reset();
	req = {};
	CHECK_FALSE(weak_marker.expired());
	CHECK(weak_pool.expired());
	REQUIRE(source.try_set_value(root::Success<int>{0}));
	REQUIRE(deferred->is_ready());
	auto completed = deferred->take_ready();
	REQUIRE(completed.has_value());
	CHECK(completed->status == chttp::kHttpOk);
	CHECK(completed->text_body() == "alive:owned-body");
	CHECK(completed->headers.header_value("x-marker") == "retained");
	CHECK(completed->headers.header_value("x-downstream") == "retained");
	CHECK(weak_marker.expired());
}

TEST_CASE(
	"async middleware keeps its downstream context route after router move assignment") {
	namespace root = conflux::work::root;

	auto [gate, source] = root::make_task_source<int>();
	auto [route_gate, route_source] = root::make_task_source<int>();
	auto route_gate_slot = std::make_shared<std::optional<root::Task<int>>>(std::move(route_gate));
	auto route_started = std::make_shared<std::atomic_bool>(false);
	auto gate_slot = std::make_shared<std::optional<root::Task<int>>>(std::move(gate));
	auto marker = std::make_shared<std::string>("old-router");
	std::weak_ptr<std::string> const weak_marker{marker};
	chttp::Router router;
	router.use([](chttp::RequestView const &req, chttp::Router::Handler const &next) {
		auto enriched = req.to_owned();
		enriched.headers.set("x-enriched", "alive");
		return next(enriched);
	});
	router.use_async(
		[gate_slot, marker](
			chttp::RequestView const &req,
			chttp::RequestContext const &ctx,
			chttp::Router::ContextHandler const &next) -> conflux::work::Task<chttp::Response> {
			auto pending = std::move(**gate_slot);
			gate_slot->reset();
			auto _ = co_await std::move(pending);
			auto response = co_await next(req, ctx);
			response.headers.set("x-marker", *marker);
			co_return response;
		});
	router.get_context(
		"/retained/{id}",
		[route_gate_slot, route_started](chttp::RequestView const &req, chttp::RequestContext const &)
			-> conflux::work::Task<chttp::Response> {
			auto pending = std::move(**route_gate_slot);
			route_gate_slot->reset();
			route_started->store(true, std::memory_order_release);
			auto _ = co_await std::move(pending);
			co_return chttp::Response::text(std::format("{}:{}", req.params["id"], req.header("x-enriched")));
		});
	marker.reset();
	chttp::OwnedRequest req;
	req.method = "GET";
	req.path = "/retained/42";
	auto dispatched = router.dispatch_context(req, chttp::RequestContext{});
	REQUIRE(dispatched.has_value());
	REQUIRE(dispatched->is_deferred());
	auto deferred = dispatched->deferred_response_ptr();
	REQUIRE_FALSE(deferred->is_ready());
	chttp::Router replacement;
	replacement.get("/retained/{id}", [](chttp::RequestView const &) { return chttp::Response::text("replacement"); });
	router = std::move(replacement);
	CHECK(router.dispatch(req).text_body() == "replacement");
	req = {};
	CHECK_FALSE(weak_marker.expired());
	conflux::work::WorkPool completion_pool{conflux::work::WorkPoolOptions{.threads = 1}};
	REQUIRE(completion_pool.enqueue(
		[source = std::move(source)]() mutable { auto _ = source.try_set_value(root::Success<int>{0}); }));
	REQUIRE(
		conflux::tests::wait_until(
			[&] { return route_started->load(std::memory_order_acquire); },
			std::chrono::milliseconds{500}));
	completion_pool.drain_and_stop();
	CHECK_FALSE(deferred->is_ready());
	CHECK_FALSE(weak_marker.expired());
	REQUIRE(route_source.try_set_value(root::Success<int>{0}));
	REQUIRE(deferred->is_ready());
	auto completed = deferred->take_ready();
	REQUIRE(completed.has_value());
	CHECK(completed->status == chttp::kHttpOk);
	CHECK(completed->text_body() == "42:alive");
	CHECK(completed->headers.header_value("x-marker") == "old-router");
	CHECK(weak_marker.expired());
}

TEST_CASE(
	"async middleware rejects SSE submission after router destruction") {
	namespace root = conflux::work::root;

	auto [gate, source] = root::make_task_source<int>();
	auto gate_slot = std::make_shared<std::optional<root::Task<int>>>(std::move(gate));
	auto invoked = std::make_shared<std::atomic_bool>(false);
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	auto router = std::make_unique<chttp::Router>();
	router->set_work_pool(pool);
	router->use_async(
		[gate_slot](
			chttp::RequestView const &req,
			chttp::RequestContext const &ctx,
			chttp::Router::ContextHandler const &next) -> conflux::work::Task<chttp::Response> {
			auto pending = std::move(**gate_slot);
			gate_slot->reset();
			auto _ = co_await std::move(pending);
			co_return co_await next(req, ctx);
		});
	router->sse("/events", [invoked](chttp::RequestView const &, std::shared_ptr<chttp::SseChannel> const &) {
		invoked->store(true, std::memory_order_release);
	});
	chttp::OwnedRequest req;
	req.method = "GET";
	req.path = "/events";
	auto dispatched = router->dispatch_context(req, chttp::RequestContext{});
	REQUIRE(dispatched.has_value());
	REQUIRE(dispatched->is_deferred());
	auto deferred = dispatched->deferred_response_ptr();
	REQUIRE_FALSE(deferred->is_ready());
	router.reset();
	REQUIRE(source.try_set_value(root::Success<int>{0}));
	REQUIRE(deferred->is_ready());
	auto completed = deferred->take_ready();
	REQUIRE(completed.has_value());
	REQUIRE(completed->is_sse());
	REQUIRE(completed->sse_channel_ptr());
	CHECK(completed->sse_channel_ptr()->is_closed());
	pool->drain_and_stop();
	CHECK_FALSE(invoked->load(std::memory_order_acquire));
}

TEST_CASE(
	"sync middleware enriched request survives async route suspension") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.use([](chttp::RequestView const &req, auto const &next) {
		auto enriched = req.to_owned();
		enriched.headers.set("x-enriched", "alive");
		return next(enriched);
	});
	app.get("/sync-enriched-async", [](chttp::RequestView const &req) -> conflux::work::Task<chttp::Response> {
		co_await short_async_test_delay();
		co_return chttp::text(std::string{req.header("x-enriched")});
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { auto _ = srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_get_on((*server)->port(), "/sync-enriched-async");
	auto _ = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "alive");
}

TEST_CASE(
	"sync middleware protects ordinary routes when async middleware is installed") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.use([](chttp::RequestView const &req, auto const &next) {
		if (req.header("authorization") != "Bearer ok") {
			return chttp::Response::unauthorized("Bearer");
		}
		return next(req);
	});
	app.use(
		[](chttp::RequestView const &req,
		   chttp::RequestContext const &ctx,
		   auto const &next) -> conflux::work::Task<chttp::Response> { co_return co_await next(req, ctx); });
	app.get("/sync-secret", [] { return chttp::text("secret"); });
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto denied = conflux::tests::http_get_on((*server)->port(), "/sync-secret");
	auto allowed = conflux::tests::http_request_on(
		(*server)->port(),
		"GET",
		"/sync-secret",
		"text/plain",
		"",
		"Authorization: Bearer ok\r\n"
		"Connection: close\r\n");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(denied.starts_with("HTTP/1.1 401 Unauthorized"));
	REQUIRE(allowed.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(allowed) == "secret");
}

TEST_CASE(
	"sync middleware protects async fixed typed routes") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.use([](chttp::RequestView const &, auto const &) { return chttp::Response::unauthorized("Bearer"); });
	app.get<"/async-fixed-secret">([]() -> conflux::work::Task<chttp::Response> { co_return chttp::text("secret"); });
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_get_on((*server)->port(), "/async-fixed-secret");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"async group middleware protects sync group routes") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.group("/admin", [](auto &group) {
		group.use(
			[](chttp::RequestView const &, chttp::RequestContext const &, auto const &)
				-> conflux::work::Task<chttp::Response> { co_return chttp::Response::unauthorized("Bearer"); });
		group.get("/stats", [] { return chttp::text("secret"); });
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_get_on((*server)->port(), "/admin/stats");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"async group middleware protects sync extracted group routes") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.group("/admin", [](auto &group) {
		group.use(
			[](chttp::RequestView const &, chttp::RequestContext const &, auto const &)
				-> conflux::work::Task<chttp::Response> { co_return chttp::Response::unauthorized("Bearer"); });
		group.post("/echo", [](chttp::BodyText const &body) { return chttp::text(body.get()); });
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/admin/echo", "text/plain", "secret");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"sync group middleware protects async context group routes") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.group("/admin", [](auto &group) {
		group.use([](chttp::RequestView const &, auto const &) { return chttp::Response::unauthorized("Bearer"); });
		group.get(
			"/context",
			[](chttp::RequestView const &, chttp::RequestContext const &) -> conflux::work::Task<chttp::Response> {
				co_return chttp::text("secret");
			});
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_get_on((*server)->port(), "/admin/context");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"sync group middleware next preserves async context route failures") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.group("/admin", [](auto &group) {
		group.use([](chttp::RequestView const &req, auto const &next) { return next(req); });
		group
			.get(
				"/context",
				[](chttp::RequestView const &, chttp::RequestContext const &) -> conflux::work::Task<chttp::Response> {
					co_return chttp::text("secret");
				})
			.require_bearer_token("secret-token");
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_get_on((*server)->port(), "/admin/context");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"sync group middleware protects async extracted group routes") {
	auto app = chttp::App::default_server();
	app.config().rings = 1;
	app.config().ring_entries = 64;
	app.config().startup_banner = false;
	app.group("/admin", [](auto &group) {
		group.use([](chttp::RequestView const &, auto const &) { return chttp::Response::unauthorized("Bearer"); });
		group.post("/echo", [](chttp::BodyText const &body) -> conflux::work::Task<chttp::Response> {
			co_return chttp::text(body.get());
		});
	});
	auto server = std::move(app).try_server({.port = 0});
	REQUIRE(server.has_value());
	std::thread thread{[srv = server->get()] { (void)srv->run(); }};
	conflux::tests::wait_for_server((*server)->port());
	auto resp = conflux::tests::http_post_on((*server)->port(), "/admin/echo", "text/plain", "secret");
	auto report = (*server)->drain();
	if (thread.joinable()) {
		thread.join();
	}
	(void)report;
	REQUIRE(resp.starts_with("HTTP/1.1 401 Unauthorized"));
}

TEST_CASE(
	"group sync middleware owns rewritten request and context across suspension") {
	chttp::Router router;
	router.group("/group", [](chttp::Router::Group &group) {
		group.use([](chttp::RequestView const &request, chttp::Router::Handler const &next) {
			auto owned = request.to_owned();
			owned.headers["X-Rewritten"] = std::string(2048, 'r');
			return next(chttp::RequestView{owned});
		});
		group.get_context(
			"/context",
			[](chttp::RequestView const &request,
			   chttp::RequestContext const &ctx) -> conflux::work::Task<chttp::Response> {
				co_await short_async_test_delay();
				co_return chttp::Response::text(
					std::format(
						"{}|{}|{}",
						request.header("x-rewritten"),
						request.query["q"],
						static_cast<bool>(ctx.ring)));
			});
	});
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(router)};
	auto const response = conflux::tests::http_get_on(server.port(), "/group/context?q=kept");
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(response.ends_with(std::string(2048, 'r') + "|kept|true"));
}

TEST_CASE(
	"HTTP observability records terminal status latency bytes route and optional query") {
	for (bool const include_query: {false, true}) {
		std::mutex log_mutex;
		std::vector<std::string> logs;
		chttp::ObservabilityOptions options;
		options.service_name = "review";
		options.log_query_string = include_query;
		options.access_log_sink = [&](std::string const &line) {
			std::scoped_lock lock{log_mutex};
			logs.push_back(line);
		};
		auto app = chttp::app();
		app.use(chttp::observability(std::move(options)));
		app.post("/observed/{id}", [](chttp::RequestView const &) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::Response::text("failed", 500);
		});
		conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
		auto const response =
			conflux::tests::http_post_on(server.port(), "/observed/42?term=example", "text/plain", "payload");
		CHECK(response.starts_with("HTTP/1.1 500"));
		CHECK(response.find("__conflux-route-pattern") == std::string::npos);
		std::string log;
		{
			std::scoped_lock lock{log_mutex};
			REQUIRE(logs.size() == 1);
			log = logs.front();
		}
		auto doc = conflux::json::parse_copy(log);
		REQUIRE(doc.has_value());
		auto object = doc->root().as_object();
		REQUIRE(object.has_value());
		CHECK(
			object->required<std::string>("path").value()
			== (include_query ? "/observed/42?term=example" : "/observed/42"));
		CHECK(object->required<std::string>("route").value() == "/observed/{id}");
		CHECK(object->required<std::int64_t>("status").value() == 500);
		CHECK(object->required<std::int64_t>("bytes_in").value() == 7);
		CHECK(object->required<std::int64_t>("bytes_out").value() == 6);
		CHECK(object->required<double>("duration_ms").value() >= 5.0);
		auto const metrics = conflux::tests::http_get_on(server.port(), "/metrics");
		CHECK(metrics.contains(
			R"(http_requests_total{service="review",route="/observed/{id}",method="POST",status_class="5xx",status="500"} 1)"));
	}
}

TEST_CASE(
	"app route maximal deadline permits deferred completion") {
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	auto app = chttp::App::default_server();
	app.route(
		   "GET",
		   "/huge",
		   [pool] {
			   auto pending = std::make_shared<chttp::DeferredResponse>();
			   auto const accepted = pool->enqueue([pending] {
				   std::this_thread::sleep_for(std::chrono::milliseconds{20});
				   pending->complete(chttp::Response::text("finished"));
			   });
			   if (!accepted) {
				   return chttp::Response::internal_error();
			   }
			   return chttp::Response::deferred(pending);
		   })
		.timeout(std::chrono::milliseconds::max());
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	auto const response = conflux::tests::http_get_on(server.port(), "/huge");
	CHECK(response.starts_with("HTTP/1.1 200"));
	CHECK(extract_body(response) == "finished");
}

TEST_CASE(
	"app auth extractors reject ambiguous Authorization fields over HTTP") {
	auto app = chttp::app();
	app.group("/sync", [](auto &group) {
		group.get("/required-bearer", [](chttp::RequiredBearerToken bearer) { return chttp::text(bearer.get()); });
		group.get("/optional-bearer", [](chttp::OptionalBearerToken bearer) {
			return chttp::text(bearer.get().value_or("none"));
		});
		group.get("/plain-bearer", [](chttp::BearerToken bearer) { return chttp::text(bearer.get()); });
		group.get("/required-basic", [](chttp::RequiredBasicAuth auth) {
			return chttp::text(std::format("{}:{}", auth->username, auth->password));
		});
		group.get("/optional-basic", [](chttp::OptionalBasicAuth auth) {
			return chttp::text(auth.get() ? std::format("{}:{}", auth.get()->username, auth.get()->password) : "none");
		});
		group.get("/plain-basic", [](chttp::BasicAuth auth) {
			return chttp::text(std::format("{}:{}", auth.username, auth.password));
		});
	});
	app.group("/async", [](auto &group) {
		group.get("/required-bearer", [](chttp::RequiredBearerToken bearer) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(bearer.get());
		});
		group.get("/optional-bearer", [](chttp::OptionalBearerToken bearer) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(bearer.get().value_or("none"));
		});
		group.get("/plain-bearer", [](chttp::BearerToken bearer) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(bearer.get());
		});
		group.get("/required-basic", [](chttp::RequiredBasicAuth auth) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(std::format("{}:{}", auth->username, auth->password));
		});
		group.get("/optional-basic", [](chttp::OptionalBasicAuth auth) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(
				auth.get() ? std::format("{}:{}", auth.get()->username, auth.get()->password) : "none");
		});
		group.get("/plain-basic", [](chttp::BasicAuth auth) -> conflux::work::Task<chttp::Response> {
			co_await short_async_test_delay();
			co_return chttp::text(std::format("{}:{}", auth.username, auth.password));
		});
	});
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	struct AuthRoute {
		std::string_view path;
		std::string_view credential;
		std::string_view different;
		std::string_view other_scheme;
		std::string_view present_body;
		std::string_view absent_body;
		std::string_view challenge;
	};
	constexpr std::array routes{
		AuthRoute{
				  .path = "/required-bearer",
				  .credential = "bEaReR secret",
				  .different = "Bearer other",
				  .other_scheme = "Basic YWxpY2U6czNjcmV0",
				  .present_body = "secret",
				  .absent_body = "",
				  .challenge = "Bearer"                    },
		AuthRoute{
				  .path = "/optional-bearer",
				  .credential = "bEaReR secret",
				  .different = "Bearer other",
				  .other_scheme = "Basic YWxpY2U6czNjcmV0",
				  .present_body = "secret",
				  .absent_body = "none",
				  .challenge = ""                          },
		AuthRoute{
				  .path = "/plain-bearer",
				  .credential = "bEaReR secret",
				  .different = "Bearer other",
				  .other_scheme = "Basic YWxpY2U6czNjcmV0",
				  .present_body = "secret",
				  .absent_body = "",
				  .challenge = ""                          },
		AuthRoute{
				  .path = "/required-basic",
				  .credential = "bAsIc YWxpY2U6czNjcmV0",
				  .different = "Basic Ym9iOnBhc3M=",
				  .other_scheme = "Bearer other",
				  .present_body = "alice:s3cret",
				  .absent_body = "",
				  .challenge = "Basic realm=\"Restricted\""},
		AuthRoute{
				  .path = "/optional-basic",
				  .credential = "bAsIc YWxpY2U6czNjcmV0",
				  .different = "Basic Ym9iOnBhc3M=",
				  .other_scheme = "Bearer other",
				  .present_body = "alice:s3cret",
				  .absent_body = "none",
				  .challenge = ""                          },
		AuthRoute{
				  .path = "/plain-basic",
				  .credential = "bAsIc YWxpY2U6czNjcmV0",
				  .different = "Basic Ym9iOnBhc3M=",
				  .other_scheme = "Bearer other",
				  .present_body = "alice:s3cret",
				  .absent_body = ":",
				  .challenge = ""                          }
    };
	for (auto const prefix: {"/sync", "/async"}) {
		for (auto const &route: routes) {
			auto const path = std::format("{}{}", prefix, route.path);
			CAPTURE(path);
			auto const singular = conflux::tests::http_get_on(
				server.port(),
				path,
				std::format("aUtHoRiZaTiOn: {}\r\n", route.credential));
			REQUIRE(singular.starts_with("HTTP/1.1 200"));
			CHECK(extract_body(singular) == route.present_body);
			std::array const ambiguous{
				std::format("Authorization: {}\r\nAuthorization: {}\r\n", route.credential, route.credential),
				std::format("Authorization: {}\r\nAuthorization: {}\r\n", route.credential, route.different),
				std::format("Authorization: {}\r\naUtHoRiZaTiOn: {}\r\n", route.credential, route.credential),
				std::format("Authorization: {}\r\nAUTHORIZATION: {}\r\n", route.credential, route.other_scheme),
				std::format("Authorization: {}\r\nAuthorization: {}\r\n", route.other_scheme, route.credential),
				std::string{}};
			for (auto const &headers: ambiguous) {
				CAPTURE(headers);
				auto const response = conflux::tests::http_get_on(server.port(), path, headers);
				if (route.challenge.empty()) {
					REQUIRE(response.starts_with("HTTP/1.1 200"));
					CHECK(extract_body(response) == route.absent_body);
				} else {
					REQUIRE(response.starts_with("HTTP/1.1 401"));
					CHECK(response.contains(std::format("WWW-Authenticate: {}\r\n", route.challenge)));
				}
			}
		}
	}
}

TEST_CASE(
	"app bearer policies reject ambiguous Authorization across route dispatch paths") {
	auto app = chttp::app();
	app.get("/sync", [] { return chttp::text("secret"); }).require_bearer_token("user");
	app.get(
		   "/async",
		   [](chttp::RequestView const &) -> conflux::work::Task<chttp::Response> {
			   co_await short_async_test_delay();
			   co_return chttp::text("secret");
		   })
		.require_bearer_token("user");
	app.get(
		   "/context",
		   [](chttp::RequestView const &, chttp::RequestContext const &) -> conflux::work::Task<chttp::Response> {
			   co_await short_async_test_delay();
			   co_return chttp::text("secret");
		   })
		.require_bearer_token("user");
	app.group("/group", [](auto &group) {
		group.require_bearer_token("user");
		group.use([](chttp::RequestView const &request, auto const &next) { return next(request); });
		group.get(
			"/context",
			[](chttp::RequestView const &, chttp::RequestContext const &) -> conflux::work::Task<chttp::Response> {
				co_await short_async_test_delay();
				co_return chttp::text("secret");
			});
	});
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	constexpr std::array<std::string_view, 6> ambiguous{
		"Authorization: Bearer secret\r\nAuthorization: Bearer secret\r\n",
		"Authorization: Bearer secret\r\nAuthorization: Bearer other\r\n",
		"Authorization: Bearer secret\r\naUtHoRiZaTiOn: Bearer secret\r\n",
		"Authorization: Bearer secret\r\nAuthorization: Basic YWxpY2U6czNjcmV0\r\n",
		"Authorization: Basic YWxpY2U6czNjcmV0\r\nAuthorization: Bearer secret\r\n",
		""};
	for (auto const path: {"/sync", "/async", "/context", "/group/context"}) {
		CAPTURE(path);
		for (auto const headers: ambiguous) {
			CAPTURE(headers);
			auto const response = conflux::tests::http_get_on(server.port(), path, headers);
			REQUIRE(response.starts_with("HTTP/1.1 401"));
			CHECK(response.contains("WWW-Authenticate: Bearer\r\n"));
		}
		auto const singular = conflux::tests::http_get_on(server.port(), path, "aUtHoRiZaTiOn: bEaReR secret\r\n");
		REQUIRE(singular.starts_with("HTTP/1.1 200"));
		CHECK(extract_body(singular) == "secret");
	}
}

TEST_CASE(
	"app response helpers send mandatory authentication and Allow fields",
	"[http][app]") {
	auto app = chttp::app();
	app.get("/response-unauthorized", [] { return chttp::Response::unauthorized("Bearer"); });
	app.get("/facade-unauthorized", [] { return chttp::unauthorized(R"(Basic realm="example")"); });
	app.get("/problem-unauthorized", [] {
		return chttp::problem::unauthorized(R"(Bearer error="invalid_token")", "login_required", "sign in");
	});
	app.get("/response-methods", [] { return chttp::Response::method_not_allowed(); });
	app.get("/facade-methods", [] { return chttp::method_not_allowed(); });
	app.get("/allowed-methods", [] { return chttp::method_not_allowed({"GET", "HEAD"}); });
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	for (auto const &[path, challenge]: std::array<std::pair<std::string_view, std::string_view>, 3>{
			 {{"/response-unauthorized", "Bearer"},
			  {"/facade-unauthorized", R"(Basic realm="example")"},
			  {"/problem-unauthorized", R"(Bearer error="invalid_token")"}}
    }) {
		auto const response = conflux::tests::http_get_on(server.port(), path);
		REQUIRE(response.starts_with("HTTP/1.1 401 Unauthorized"));
		CHECK(response.contains(std::format("\r\nWWW-Authenticate: {}\r\n", challenge)));
		if (path == "/problem-unauthorized") {
			CHECK(response.contains("\r\nContent-Type: application/problem+json\r\n"));
			CHECK(
				extract_body(response)
				== R"({"type":"about:blank","title":"Unauthorized","status":401,"detail":"sign in","code":"login_required"})");
		}
	}
	for (std::string_view const path: {"/response-methods", "/facade-methods"}) {
		auto const response = conflux::tests::http_get_on(server.port(), path);
		REQUIRE(response.starts_with("HTTP/1.1 405 Method Not Allowed"));
		CHECK(response.contains("\r\nAllow: \r\n"));
	}
	auto const allowed = conflux::tests::http_get_on(server.port(), "/allowed-methods");
	REQUIRE(allowed.starts_with("HTTP/1.1 405 Method Not Allowed"));
	CHECK(allowed.contains("\r\nAllow: GET, HEAD\r\n"));
}

TEST_CASE(
	"app problem setters preserve HTTP and JSON metadata through finalization",
	"[http][app]") {
	auto app = chttp::app();
	app.get("/problem", [] {
		return chttp::problem::bad_request("original", "original detail")
			.status(chttp::kHttpUnprocessableEntity)
			.code("invalid_item")
			.type_uri("https://example.test/problems/invalid-item")
			.title_text("Invalid item")
			.detail_text("name is required")
			.instance_uri("/items/42")
			.extension("trace_id", "trace-42")
			.field("name", "required")
			.header("X-Problem", "changed");
	});
	app.get("/observed-problem", [] {
		auto problem = chttp::problem::bad_request("original", "original detail");
		auto const initial_body = std::string{problem.response().text_body()};
		auto &changed = problem.status(chttp::kHttpForbidden)
							.code("access_denied")
							.title_text("Access denied")
							.detail_text("access denied");
		auto const observed_body = std::string{changed.response().text_body()};
		auto &prepared =
			changed.header("X-Original-Code", initial_body.contains("original") ? "original" : "missing")
				.header("X-Observed-Code", observed_body.contains("access_denied") ? "access_denied" : "stale");
		return std::move(prepared).take_response();
	});
	app.get("/custom-title", [] {
		return chttp::Problem{chttp::kHttpForbidden, "Denied\nby policy", "access_denied", "access denied"};
	});
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	auto const response = conflux::tests::http_get_on(server.port(), "/problem");
	REQUIRE(response.starts_with("HTTP/1.1 422 Unprocessable Entity"));
	CHECK(response.contains("\r\nContent-Type: application/problem+json\r\n"));
	CHECK(response.contains("\r\nX-Problem: changed\r\n"));
	CHECK(
		extract_body(response)
		== R"({"type":"https://example.test/problems/invalid-item","title":"Invalid item","status":422,"detail":"name is required","instance":"/items/42","code":"invalid_item","trace_id":"trace-42","fields":{"name":"required"}})");
	auto const observed = conflux::tests::http_get_on(server.port(), "/observed-problem");
	REQUIRE(observed.starts_with("HTTP/1.1 403 Forbidden"));
	CHECK(observed.contains("\r\nX-Original-Code: original\r\n"));
	CHECK(observed.contains("\r\nX-Observed-Code: access_denied\r\n"));
	CHECK(
		extract_body(observed)
		== R"({"type":"about:blank","title":"Access denied","status":403,"detail":"access denied","code":"access_denied"})");
	auto const custom_title = conflux::tests::http_get_on(server.port(), "/custom-title");
	REQUIRE(custom_title.starts_with("HTTP/1.1 403 Forbidden\r\n"));
	CHECK(
		extract_body(custom_title)
		== R"({"type":"about:blank","title":"Denied\nby policy","status":403,"detail":"access denied","code":"access_denied"})");
}

TEST_CASE(
	"synchronous upload rejection advertises closure before receiving the body",
	"[http][app][upload]") {
	auto called = std::make_shared<std::atomic_bool>(false);
	auto app = chttp::app();
	app.use([](chttp::RequestView const &request, auto const &next) {
		return request.path == "/upload" ? chttp::Response::unauthorized("Bearer") : next(request);
	});
	app.post("/upload", [called](chttp::UploadBody) -> conflux::work::Task<chttp::Response> {
		called->store(true, std::memory_order_release);
		co_return chttp::text("unexpected");
	});
	conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
	for (std::string_view const framing: {"Content-Length: 100\r\n", "Transfer-Encoding: chunked\r\n"}) {
		conflux::tests::LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{2});
		auto const request = std::format(
			"POST /upload HTTP/1.1\r\nHost: localhost\r\n{}Expect: 100-continue\r\nConnection: keep-alive\r\n\r\n",
			framing);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		auto const result = conflux::tests::read_until_close_with_state(client.fd());
		CHECK(result.end == conflux::tests::SocketReadEnd::eof);
		CHECK(result.bytes.starts_with("HTTP/1.1 401 Unauthorized\r\n"));
		CHECK(result.bytes.contains("\r\nConnection: close\r\n"));
		CHECK_FALSE(result.bytes.contains("100 Continue"));
	}
	CHECK_FALSE(called->load(std::memory_order_acquire));
	CHECK(server.metrics().uploads.canceled_by_handler == 2);
}

TEST_CASE(
	"empty streaming uploads preserve persistence and following pipelined requests",
	"[http][app][upload]") {
	for (bool const reject: {false, true}) {
		auto app = chttp::app();
		app.use([reject](chttp::RequestView const &request, auto const &next) {
			return reject && request.path == "/upload" ? chttp::Response::unauthorized("Bearer") : next(request);
		});
		app.post("/upload", [](chttp::UploadBody) -> conflux::work::Task<chttp::Response> {
			co_return chttp::text("done");
		});
		app.get("/healthy", [] { return chttp::text("healthy"); });
		conflux::tests::ScopedTestServer server{conflux::tests::mw_config(), std::move(chttp::router(app))};
		for (std::string_view const framing:
			 {"", "Content-Length: 0\r\n", "Content-Length: 0\r\nExpect: 100-continue\r\n"}) {
			for (bool const pipeline: {false, true}) {
				CAPTURE(reject, framing, pipeline);
				conflux::tests::LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{2});
				auto request = std::format(
					"POST /upload HTTP/1.1\r\nHost: localhost\r\n{}Connection: keep-alive\r\n\r\n",
					framing);
				std::string_view const following =
					"GET /healthy HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
				if (pipeline) {
					request += following;
				}
				REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
				std::string first;
				if (!pipeline) {
					first = client.read_one_response();
					REQUIRE(client.send(following) == static_cast<ssize_t>(following.size()));
				}
				auto const result = conflux::tests::read_until_close_with_state(client.fd());
				CHECK(result.end == conflux::tests::SocketReadEnd::eof);
				auto const response = first + result.bytes;
				CHECK(response.starts_with(reject ? "HTTP/1.1 401 Unauthorized\r\n" : "HTTP/1.1 200 OK\r\n"));
				auto const header_end = response.find("\r\n\r\n");
				REQUIRE(header_end != std::string::npos);
				CHECK(response.substr(0, header_end).contains("\r\nConnection: keep-alive"));
				CHECK_FALSE(response.contains("100 Continue"));
				auto const next_response = response.find("HTTP/1.1 200 OK\r\n", header_end + 4);
				REQUIRE(next_response != std::string::npos);
				CHECK(response.substr(next_response).contains("\r\nConnection: close\r\n"));
				CHECK(response.ends_with("healthy"));
			}
		}
		CHECK(server.metrics().uploads.canceled_by_handler == 0);
	}
}
