#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.cookie_signing;
import conflux.net.request_id;
import conflux.net.router;
import conflux.net.tracing;
import conflux.tests.support;
import conflux.work;
#if CONFLUX_HAS_TLS
import conflux.net.jwt;
#endif

using namespace conflux::tests;

namespace {

std::uint16_t g_trace_port = 0;

std::string extract_header(
	std::string_view resp,
	std::string_view name) {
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

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

void ensure_trace_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::tracing_middleware({.propagate_in_response = true}));
		router.get("/", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["traceparent"]});
		});
		g_trace_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"tracing: generates traceparent when none in request") {
	ensure_trace_server();
	auto resp = http_get_on(g_trace_port, "/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto tp_header = extract_header(resp, "Traceparent");
	REQUIRE(!tp_header.empty());
	REQUIRE(tp_header.starts_with("00-"));
	REQUIRE(tp_header.size() == 55);
	REQUIRE(extract_body(resp) == tp_header);
}

TEST_CASE(
	"tracing: incoming traceparent preserves trace_id, generates new span_id") {
	ensure_trace_server();
	std::string_view incoming = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
	auto resp = http_get_on(g_trace_port, "/", std::format("traceparent: {}\r\n", incoming));
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto tp = extract_header(resp, "Traceparent");
	REQUIRE(!tp.empty());
	REQUIRE(tp.substr(3, 32) == "4bf92f3577b34da6a3ce929d0e0e4736");
	auto new_span = tp.substr(36, 16);
	REQUIRE(new_span != "00f067aa0ba902b7");
}

TEST_CASE(
	"tracing: malformed traceparent generates fresh trace_id") {
	ensure_trace_server();
	auto resp = http_get_on(g_trace_port, "/", "traceparent: bad-value\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto tp = extract_header(resp, "Traceparent");
	REQUIRE(!tp.empty());
	REQUIRE(tp.size() == 55);
	REQUIRE(tp.substr(0, 3) == "00-");
	REQUIRE(tp[35] == '-');
	REQUIRE(tp[52] == '-');
}

TEST_CASE(
	"tracing: non-hex chars in trace_id reject the incoming traceparent") {
	ensure_trace_server();
	auto resp =
		http_get_on(g_trace_port, "/", "traceparent: 00-ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ-0000000000000000-01\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto tp = extract_header(resp, "Traceparent");
	REQUIRE(!tp.empty());
	REQUIRE(tp.substr(3, 32) != "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ");
}

TEST_CASE(
	"tracing: propagate_in_response=false omits Traceparent response header") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(conflux::http::tracing_middleware({.propagate_in_response = false}));
		router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_header(resp, "Traceparent").empty());
}

TEST_CASE(
	"tracing: on_end callback can add response header") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::tracing_middleware({
				.on_end = [](conflux::http::OwnedRequest const &,
							 conflux::http::Response &res,
							 conflux::http::TracingContext const &ctx) { res.headers["X-Trace-Id"] = ctx.trace_id; },
				.propagate_in_response = false,
			}));
		router.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("ok"); });
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto trace_id = extract_header(resp, "X-Trace-Id");
	REQUIRE(trace_id.size() == 32);
}

TEST_CASE(
	"tracing: on_start callback receives TraceContext and can inject header") {
	static std::uint16_t port = 0;
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::tracing_middleware({
				.on_start =
					[](conflux::http::OwnedRequest &req, conflux::http::TracingContext const &ctx) {
						req.headers["x-injected-span"] = ctx.span_id;
					},
				.propagate_in_response = false,
			}));
		router.get("/", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["x-injected-span"]});
		});
		port = start_mw_server(mw_config(), std::move(router));
	});
	auto resp = http_get_on(port, "/");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto body = extract_body(resp);
	REQUIRE(body.size() == 16);
}

TEST_CASE(
	"tracing: invalid W3C contexts are replaced and valid sampling flags survive") {
	ensure_trace_server();
	for (std::string_view incoming:
		 {"ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
		  "gg-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
		  "00-00000000000000000000000000000000-00f067aa0ba902b7-01",
		  "00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01",
		  "00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01",
		  "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-zz",
		  "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0A",
		  "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-extra"}) {
		CAPTURE(incoming);
		auto const response = http_get_on(g_trace_port, "/", std::format("traceparent: {}\r\n", incoming));
		auto const context = extract_header(response, "Traceparent");
		REQUIRE(context.size() == 55);
		CHECK(context.substr(3, 32) != incoming.substr(3, 32));
		CHECK(context.substr(3, 32) != std::string(32, '0'));
		CHECK(context.substr(36, 16) != std::string(16, '0'));
	}
	auto const unsampled =
		http_get_on(g_trace_port, "/", "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00\r\n");
	CHECK(extract_header(unsampled, "Traceparent").ends_with("-00"));
}

TEST_CASE(
	"tracing: completion hooks see and can modify delayed terminal responses") {
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	std::atomic_int observed_status{};
	std::atomic_int calls{};
	std::atomic<std::int64_t> started{};
	std::atomic_bool too_early{};
	conflux::http::Router router;
	router.use(
		conflux::http::tracing_middleware(
			{.on_start =
				 [&](auto &, auto const &) {
					 started = std::chrono::duration_cast<std::chrono::nanoseconds>(
								   std::chrono::steady_clock::now().time_since_epoch())
								   .count();
				 },
			 .on_end =
				 [&](conflux::http::OwnedRequest const &request, conflux::http::Response &response, auto const &) {
					 observed_status = response.status;
					 ++calls;
					 auto const now = std::chrono::duration_cast<std::chrono::nanoseconds>(
										  std::chrono::steady_clock::now().time_since_epoch())
										  .count();
					 too_early = std::chrono::nanoseconds{now - started.load()} < std::chrono::milliseconds{20};
					 response.status = 202;
					 response.status_text = "Accepted";
					 response.set_text_body(std::string{request.query["q"]});
				 }}));
	router.get("/later", [pool](conflux::http::RequestView const &) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([pending] {
				std::this_thread::sleep_for(std::chrono::milliseconds{25});
				pending->complete(conflux::http::Response::text("unavailable", 503));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(std::move(pending));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/later?q=hooked");
	CHECK(response.starts_with("HTTP/1.1 202"));
	CHECK(extract_body(response) == "hooked");
	CHECK(observed_status == 503);
	CHECK(calls == 1);
	CHECK_FALSE(too_early.load());
}

TEST_CASE(
	"tracing: request mutations remain owned through deferred completion without an end hook") {
	auto returned = std::make_shared<std::atomic_bool>();
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	std::string const expected(512, 'm');
	conflux::http::Router router;
	router.use([returned](conflux::http::RequestView const &request, auto const &next) {
		auto response = next(request);
		returned->store(true);
		returned->notify_all();
		return response;
	});
	router.use(
		conflux::http::tracing_middleware({.on_start = [expected](conflux::http::OwnedRequest &request, auto const &) {
			request.body = expected;
			request.headers["x-hook-metadata"] = expected;
		}}));
	router.post("/hook", [returned, pool](conflux::http::RequestView const &request) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([returned, pending, request] {
				returned->wait(false);
				auto response = conflux::http::Response::text(std::string{request.body});
				response.headers["X-Hook-Metadata"] = request.headers.header_value("x-hook-metadata");
				pending->complete(std::move(response));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(std::move(pending));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_post_on(server.port(), "/hook", "text/plain", "original");
	REQUIRE(response.starts_with("HTTP/1.1 200"));
	CHECK(extract_body(response) == expected);
	CHECK(extract_header(response, "X-Hook-Metadata") == expected);
}

#if CONFLUX_HAS_TLS
TEST_CASE(
	"metadata middleware retains composed fields and borrows multipart payloads until deferred completion") {
	struct PayloadStorage {
		char const *body{};
		char const *form{};
		char const *upload{};
		char const *filename{};
		std::atomic_bool returned{};
	};
	auto storage = std::make_shared<PayloadStorage>();
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	std::string const secret = "metadata-middleware-secret-32bytes";
	conflux::http::Router router;
	router.use([storage](conflux::http::RequestView const &request, auto const &next) {
		storage->body = request.body.data();
		storage->form = request.form["field"].data();
		if (!request.files.empty()) {
			storage->upload = request.files.front().data.data();
			storage->filename = request.files.front().filename.data();
		}
		auto response = next(request);
		storage->returned.store(true);
		storage->returned.notify_all();
		return response;
	});
	router.use(conflux::http::request_id_middleware());
	router.use(conflux::http::cookie_signing_middleware({.secrets = conflux::http::single_secret_rotation(secret)}));
	router.use(conflux::http::jwt_middleware({.secrets = conflux::http::single_secret_rotation(secret)}));
	router.use(conflux::http::tracing_middleware());
	router.post("/inspect/{jwt_sub}", [storage, pool](conflux::http::RequestView const &request) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([storage, pending, request] {
				storage->returned.wait(false);
				bool const borrowed = request.body.data() == storage->body
								   && request.form["field"].data() == storage->form
								   && request.files.size() == 1
								   && request.files.front().data.data() == storage->upload
								   && request.files.front().filename.data() == storage->filename;
				bool const metadata = request.files.size() == 1
								   && request.headers.header_count("x-request-id") == 1
								   && request.headers.header_value("X-Request-ID").size() == 36
								   && request.headers.header_count("traceparent") == 1
								   && request.headers.header_value("Traceparent").size() == 55
								   && request.headers.header_count("x-unrelated") == 2
								   && request.params["jwt_sub"] == "authenticated-subject"
								   && request.cookies.count("session") == 2
								   && request.cookies["session"] == "signed-session-value"
								   && request.cookies["Session"] == "case-sensitive-cookie"
								   && request.form.count("field") == 2
								   && request.form["Field"] == "case-sensitive-form"
								   && request.files.front().data == "uploaded-content";
				pending->complete(conflux::http::Response::text(borrowed && metadata ? "retained" : "invalid", 200));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(std::move(pending));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const now =
		std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	auto const token = conflux::http::jwt_sign_unchecked(
		std::format(R"({{"sub":"authenticated-subject","iat":{},"exp":{}}})", now, now + 600),
		secret);
	auto const signed_cookie = conflux::http::sign_cookie_unchecked("session", "signed-session-value", secret);
	std::string const body =
		"--metadata-boundary\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nfirst\r\n"
		"--metadata-boundary\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nsecond\r\n"
		"--metadata-boundary\r\nContent-Disposition: form-data; name=\"Field\"\r\n\r\ncase-sensitive-form\r\n"
		"--metadata-boundary\r\nContent-Disposition: form-data; name=\"file\"; filename=\"upload.txt\"\r\n"
		"Content-Type: text/plain\r\n\r\nuploaded-content\r\n--metadata-boundary--\r\n";
	auto const response = http_post_on(
		server.port(),
		"/inspect/spoofed",
		"multipart/form-data; boundary=metadata-boundary",
		body,
		std::format(
			"Authorization: Bearer {}\r\nX-Request-ID: \r\nx-request-id: repeated-id\r\n"
			"Traceparent: bad-context\r\ntraceparent: repeated-context\r\n"
			"X-Unrelated: one\r\nx-unrelated: two\r\n"
			"Cookie: session={}; session=unsigned-repeat; Session=case-sensitive-cookie\r\n",
			token,
			signed_cookie));
	REQUIRE(response.starts_with("HTTP/1.1 200"));
	CHECK(extract_body(response) == "retained");
	CHECK(extract_header(response, "X-Request-ID").size() == 36);
	CHECK(extract_header(response, "Traceparent").size() == 55);
}
#endif

TEST_CASE(
	"tracing: duplicate incoming contexts regenerate one identity across two hops") {
	for (bool const callbacks: {false, true}) {
		CAPTURE(callbacks);
		conflux::http::TracingOptions options;
		if (callbacks) {
			options.on_start = [](conflux::http::OwnedRequest &, auto const &) {};
			options.on_end = [](conflux::http::OwnedRequest const &, conflux::http::Response &, auto const &) {};
		}
		conflux::http::Router router;
		router.use(conflux::http::tracing_middleware(std::move(options)));
		router.use([](conflux::http::RequestView const &request, auto const &next) {
			auto response = next(request);
			response.headers["X-First-Traceparent"] = request.headers.header_value("traceparent");
			return response;
		});
		router.use(conflux::http::tracing_middleware());
		router.get("/", [](conflux::http::RequestView const &request) {
			if (request.headers.header_count("traceparent") != 1 || request.headers.header_count("x-unrelated") != 2) {
				return conflux::http::Response::text("ambiguous");
			}
			auto response = conflux::http::Response::text(std::string{request.headers.header_value("traceparent")});
			response.headers = {
				{"traceparent", "stale-one"},
				{"Traceparent", "stale-two"}
            };
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const response = http_get_on(
			server.port(),
			"/",
			"Traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n"
			"traceparent: 00-0123456789abcdef0123456789abcdef-0123456789abcdef-00\r\n"
			"X-Unrelated: one\r\nx-unrelated: two\r\n");
		REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
		auto const first = extract_header(response, "X-First-Traceparent");
		auto const second = extract_body(response);
		REQUIRE(first.size() == 55);
		REQUIRE(second.size() == 55);
		CHECK(first.substr(3, 32) == second.substr(3, 32));
		CHECK(first.substr(36, 16) != second.substr(36, 16));
		CHECK(first.substr(3, 32) != "4bf92f3577b34da6a3ce929d0e0e4736");
		CHECK(first.substr(3, 32) != "0123456789abcdef0123456789abcdef");
		CHECK(extract_header(response, "Traceparent") == first);
		CHECK(response.find("stale-one") == std::string::npos);
		CHECK(response.find("stale-two") == std::string::npos);
	}
}
