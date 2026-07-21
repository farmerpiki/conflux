// HTTP/3 external tests. Spawns a real HTTPS server with h3 enabled,
// drives it with system curl --http3-only.
// Plain TU — see TRICKS.md.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.types;
import conflux.http.extended;
import conflux.net.app;
import conflux.net.config;
import conflux.net.router;
import conflux.tests.external_support;
import conflux.work;
namespace {

conflux::http::Router make_router() {
	return conflux::tests::make_external_test_router();
}

} // namespace
TEST_CASE(
	"h3: curl --http3-only GET /ping returns 200 JSON") {
	conflux::tests::Http3ServerFixture const fx{make_router()};
	auto [code, out] = fx.curl_h3("/ping");
	REQUIRE(code == 0);
	REQUIRE(out == R"({"ok":true})");
}
TEST_CASE(
	"h3: curl --http3-only GET with path param") {
	conflux::tests::Http3ServerFixture const fx{make_router()};
	auto [code, out] = fx.curl_h3("/hello/quic");
	REQUIRE(code == 0);
	REQUIRE(out == "hello quic");
}
TEST_CASE(
	"h3: curl --http3-only POST echoes body") {
	conflux::tests::Http3ServerFixture const fx{make_router()};
	auto [code, out] = conflux::tests::run_cmd(
		std::format(
			"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
			"-d 'hello h3' https://localhost:{}/echo",
			fx.port(),
			fx.port()));
	REQUIRE(code == 0);
	REQUIRE(out == "hello h3");
}
TEST_CASE(
	"h3: curl --http3-only POST streams stdin upload body") {
	conflux::http::Router r;
	r.post("/size", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::to_string(req.body.size()));
	});
	conflux::tests::Http3ServerFixture const fx{std::move(r)};
	auto [code, out] = conflux::tests::run_cmd(
		std::format(
			"dd if=/dev/zero bs=4096 count=1 2>/dev/null | tr '\\000' h | "
			"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
			"--data-binary @- https://localhost:{}/size",
			fx.port(),
			fx.port()));
	REQUIRE(code == 0);
	REQUIRE(out == "4096");
}
TEST_CASE(
	"h3: UploadBody handler starts before the request body completes") {
	auto handler_started = std::make_shared<std::atomic_bool>(false);
	auto app = conflux::http::app();
	app.put(
		"/stream-upload",
		[handler_started](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
			handler_started->store(true, std::memory_order_release);
			std::string payload;
			while (true) {
				auto read = co_await body.read();
				if (!read) {
					co_return conflux::http::upload_error_response(read.error());
				}
				if (!*read) {
					break;
				}
				payload += (*read)->text_view();
			}
			co_return conflux::http::text(std::move(payload));
		});
	conflux::tests::Http3ServerFixture const fx{std::move(conflux::http::router(app))};
	auto request = std::async(std::launch::async, [&fx] {
		return conflux::tests::run_cmd(
			std::format(
				"(printf abc; sleep 2; printf def) | "
				"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
				"-T - https://localhost:{}/stream-upload",
				fx.port(),
				fx.port()));
	});
	auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{1200};
	while (!handler_started->load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	REQUIRE(handler_started->load(std::memory_order_acquire));
	auto [code, out] = request.get();
	REQUIRE(code == 0);
	REQUIRE(out == "abcdef");
}
TEST_CASE(
	"h3: UploadBody route-local limit returns 413") {
	auto app = conflux::http::app();
	app.post(
		   "/stream-upload",
		   [](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
			   auto discarded = co_await body.discard();
			   if (!discarded) {
				   co_return conflux::http::upload_error_response(discarded.error());
			   }
			   co_return conflux::http::text("unexpected");
		   })
		.max_body_size(4);
	conflux::tests::Http3ServerFixture const fx{std::move(conflux::http::router(app))};
	auto [code, out] = conflux::tests::run_cmd(
		std::format(
			"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
			"-d abcdef -o /dev/null -w '%{{http_code}}' https://localhost:{}/stream-upload",
			fx.port(),
			fx.port()));
	REQUIRE(code == 0);
	REQUIRE(out == "413");
}
TEST_CASE(
	"h3: MultipartUpload streams curl form data") {
	auto app = conflux::http::app();
	app.post(
		"/multipart-upload",
		[](conflux::http::MultipartUpload upload) -> conflux::work::Task<conflux::http::Response> {
			std::string result;
			while (true) {
				auto next = co_await upload.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				if (auto const *begin = std::get_if<conflux::http::MultipartPartBegin>(&**next)) {
					result += std::format("[{}:{}]", begin->name, begin->filename);
				} else if (auto const *data = std::get_if<conflux::http::MultipartPartData>(&**next)) {
					result += data->text_view();
				} else {
					result += "[/]";
				}
			}
			co_return conflux::http::text(result);
		});
	conflux::tests::Http3ServerFixture const fx{std::move(conflux::http::router(app))};
	auto [code, out] = conflux::tests::run_cmd(
		std::format(
			"printf h3-file | curl -sk --http3-only --max-time 5 "
			"--resolve localhost:{}:127.0.0.1 "
			"-F 'upload=@-;filename=h3.txt;type=text/plain' "
			"https://localhost:{}/multipart-upload",
			fx.port(),
			fx.port()));
	REQUIRE(code == 0);
	REQUIRE(out == "[upload:h3.txt]h3-file[/]");
}
TEST_CASE(
	"h3: DATA over max body is rejected") {
	conflux::http::Config cfg{};
	cfg.max_body_size = 8;
	cfg.http3.max_body_size = 8;
	conflux::tests::Http3ServerFixture const fx{cfg, make_router()};
	auto [code, out] = conflux::tests::run_cmd(
		std::format(
			"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
			"-d 012345678 -o /dev/null -w '%{{http_code}}' https://localhost:{}/echo",
			fx.port(),
			fx.port()));
	bool const rejected = code != 0 || out != "200";
	REQUIRE(rejected);
}
TEST_CASE(
	"h3: unknown route returns 404") {
	conflux::tests::Http3ServerFixture const fx{make_router()};
	auto [code, out] = fx.curl_h3_status("/does-not-exist");
	REQUIRE(code == 0);
	REQUIRE(out == "404");
}
TEST_CASE(
	"h3: large body delivered fully") {
	std::size_t const kSize = 128 * 1024;
	std::string big(kSize, 'Q');
	conflux::http::Router r;
	r.get("/big", [&](conflux::http::OwnedRequest const &) { return conflux::http::Response::text(big); });
	conflux::tests::Http3ServerFixture const fx{std::move(r)};
	auto [code, out] = fx.curl_h3("/big");
	REQUIRE(code == 0);
	REQUIRE(out.size() == kSize);
	REQUIRE(out == big);
}
