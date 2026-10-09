#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.async_client;
import conflux.net.http.client;
import conflux.net.http.server_types;
import conflux.net.router;
import conflux.tests.external_support;
import conflux.work;

TEST_CASE(
	"h3: ordinary and upload contexts report unavailable request rings to async_send") {
	auto client = std::make_shared<conflux::http::HttpClient>();
	auto handler = [client](conflux::http::RequestView const &, conflux::http::RequestContext const &context)
		-> conflux::work::root::Task<conflux::http::Response> {
		if (context.upload_body) {
			conflux::http::UploadBody upload{context.upload_body};
			auto discarded = co_await upload.discard();
			if (!discarded) {
				co_return conflux::http::upload_error_response(discarded.error());
			}
		}
		auto const request = conflux::http::ClientRequest::get("http://127.0.0.1:1/").build();
		auto result = co_await conflux::http::async_send(*client, context.ring, request);
		if (context.ring
			|| result
			|| result.error().kind != conflux::http::HttpErrorKind::protocol
			|| result.error().phase != conflux::http::HttpPhase::connect
			|| result.error().os_errno != 0) {
			co_return conflux::http::Response::internal_error("unexpected async client result");
		}
		co_return conflux::http::Response::text(
			std::format("{}|{}", context.upload_body ? "upload" : "ordinary", result.error().message));
	};
	conflux::http::Router router;
	router.get_context("/client", handler);
	router.add_upload_context_with_timeout("PUT", "/upload-client", nullptr, handler);
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	auto const [ordinary_code, ordinary_body] = server.curl_h3("/client");
	REQUIRE(ordinary_code == 0);
	CHECK(ordinary_body == "ordinary|async HTTP client request ring is unavailable");
	auto const [upload_code, upload_body] = conflux::tests::run_cmd(
		std::format(
			"curl -sk --http3-only --max-time 5 --resolve localhost:{}:127.0.0.1 "
			"-X PUT --data-binary abcdef https://localhost:{}/upload-client",
			server.port(),
			server.port()));
	REQUIRE(upload_code == 0);
	CHECK(upload_body == "upload|async HTTP client request ring is unavailable");
	auto const [repeated_code, repeated_body] = server.curl_h3("/client");
	REQUIRE(repeated_code == 0);
	CHECK(repeated_body == ordinary_body);
}
