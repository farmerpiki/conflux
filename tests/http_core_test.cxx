#include <catch2/catch_test_macros.hpp>

import std;
import conflux.crypto;
import conflux.tests.assert_probe_support;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.request;
import conflux.net.http.server_types;

namespace chttp = conflux::http;

TEST_CASE(
	"http core: malformed URL hosts fail during parsing and fallible setup",
	"[http.core][uri]") {
	for (std::string_view const input:
		 {"http://::1/",
		  "http://2001:db8::1/",
		  "http://[]/",
		  "http://[::1/",
		  "http://[not-an-ip]/",
		  "http://[1:2:3]/",
		  "http://exa[mple.com/",
		  "http://example.com]/",
		  "http://exa|mple.com/",
		  "http://exa\\mple.com/",
		  "http://user@example.com/",
		  "http://exa%7cmple.com/"}) {
		CAPTURE(input);
		auto const parsed = chttp::Url::parse(input);
		REQUIRE_FALSE(parsed);
		CHECK(parsed.error().kind == chttp::UrlErrorKind::invalid_host);
		auto const builder = chttp::try_get(input);
		REQUIRE_FALSE(builder);
		CHECK(builder.error().kind == chttp::UrlErrorKind::invalid_host);
		auto mutable_builder = chttp::ClientRequest::get("http://example.com/original");
		auto const changed = mutable_builder.try_url(input);
		REQUIRE_FALSE(changed);
		CHECK(changed.error().kind == chttp::UrlErrorKind::invalid_host);
		CHECK(std::move(mutable_builder).build().url().str() == "http://example.com/original");
		CHECK_THROWS_AS(chttp::ClientRequest::get(input), std::invalid_argument);
	}
	for (std::string_view const input:
		 {"http://[::1]/",
		  "https://[2001:db8::1]:/path?",
		  "http://%65xample.com:/path?",
		  "http://xn--bcher-kva.example/"}) {
		CAPTURE(input);
		REQUIRE(chttp::try_get(input));
	}
	for (std::string_view const input: {"http://example.com:bad/", "http://[::1]:bad/"}) {
		auto const parsed = chttp::Url::parse(input);
		REQUIRE_FALSE(parsed);
		CHECK(parsed.error().kind == chttp::UrlErrorKind::invalid_port);
	}
}

TEST_CASE(
	"http core: qvalues require the HTTP decimal grammar",
	"[http.core][qvalue]") {
	for (auto const &[parameters, expected]: std::array<std::pair<std::string_view, float>, 10>{
			 {{"q=0", 0.0F},
			  {"q=0.", 0.0F},
			  {"q=0.000", 0.0F},
			  {"q=0.001", 0.001F},
			  {"Q= 0.5 ", 0.5F},
			  {"q=0.999", 0.999F},
			  {"q=1", 1.0F},
			  {"q=1.", 1.0F},
			  {"q=1.0", 1.0F},
			  {"q=1.000", 1.0F}}
    }) {
		CAPTURE(parameters);
		auto const q = chttp::parse_http_q(chttp::header_params(parameters));
		REQUIRE(q);
		CHECK(*q == expected);
	}
	for (std::string_view const parameters:
		 {"q=1e0",
		  "q=0e0",
		  "q=.5",
		  "q=0.1234",
		  "q=1.0000",
		  "q=1.001",
		  "q=+0.5",
		  "q=-0",
		  "q=00",
		  "q=01",
		  "q=0..1",
		  "q=",
		  "q=\"0.5\"",
		  "q=nan",
		  "q=inf",
		  "q=0.5 x"}) {
		CAPTURE(parameters);
		CHECK_FALSE(chttp::parse_http_q(chttp::header_params(parameters)));
		CHECK(chttp::parse_accept_encoding_qs(std::format("gzip;{}", parameters)).gzip == 0.0F);
	}
	CHECK_FALSE(chttp::parse_http_q(chttp::header_params("level=1")));
	CHECK(chttp::parse_accept_encoding_qs("gzip").gzip == 1.0F);
}

TEST_CASE(
	"http core: URI parsing preserves empty query presence and default empty ports",
	"[http.core][uri]") {
	for (std::string_view const target: {"/path", "/path?", "/?", "/path?x=1"}) {
		auto const url = chttp::Url::parse(std::format("http://example.com{}", target));
		REQUIRE(url);
		auto const parts = chttp::split_path_query(target);
		CHECK(url->query_present == parts.has_query());
		CHECK(url->has_query() == parts.has_query());
		CHECK(url->str() == std::format("http://example.com{}", target));
		std::string rendered;
		url->append_origin_form_target(rendered);
		CHECK(rendered == target);
		CHECK(url->origin_form_target_size() == rendered.size());
	}
	for (std::string_view const scheme: {"http", "https"}) {
		for (std::string_view const host: {"example.com", "[::1]"}) {
			auto const url = chttp::Url::parse(std::format("{}://{}:/path?", scheme, host));
			REQUIRE(url);
			CHECK(url->port == (scheme == "http" ? 80 : 443));
			CHECK(url->str() == std::format("{}://{}/path?", scheme, host));
		}
	}
	auto const base = chttp::Url::parse("https://example.com/a/b?old=1");
	REQUIRE(base);
	for (auto const &[reference, expected]: std::array<std::pair<std::string_view, std::string_view>, 6>{
			 {{"?", "https://example.com/a/b?"},
			  {"c?", "https://example.com/a/c?"},
			  {"c", "https://example.com/a/c"},
			  {"#fragment", "https://example.com/a/b?old=1"},
			  {"//example.com:/c?", "https://example.com/c?"},
			  {"http://example.com:/c?", "http://example.com/c?"}}
    }) {
		auto const resolved = chttp::resolve_url_reference(*base, reference);
		REQUIRE(resolved);
		CHECK(resolved->str() == expected);
	}
}

TEST_CASE(
	"http core: URI host escapes normalize ASCII and reject unsupported encodings",
	"[http.core][uri]") {
	for (auto const &[input, host]: std::array<std::pair<std::string_view, std::string_view>, 3>{
			 {{"http://%65xample%2ecom/", "example.com"},
			  {"https://%6cocalhost/", "localhost"},
			  {"http://xn--bcher-kva.example/", "xn--bcher-kva.example"}}
    }) {
		auto const url = chttp::Url::parse(input);
		REQUIRE(url);
		CHECK(url->host == host);
	}
	for (std::string_view const input:
		 {"http://%/",
		  "http://%GG/",
		  "http://%00example.com/",
		  "http://%20example.com/",
		  "http://%7fexample.com/",
		  "http://exa%2fmple.com/",
		  "http://exa%3ample.com/",
		  "http://%2541.example/",
		  "http://b%C3%BCcher.example/",
		  "http://b\xc3\xbc"
		  "cher.example/"}) {
		auto const url = chttp::Url::parse(input);
		REQUIRE_FALSE(url);
		CHECK(url.error().kind == chttp::UrlErrorKind::invalid_host);
	}
}

#ifndef ASSERT_PROBE_BIN
	#error "ASSERT_PROBE_BIN must be defined by CMake"
#endif

TEST_CASE(
	"http core: Url::parse normalizes scheme and preserves authority/path/query",
	"[http.core]") {
	auto url = chttp::Url::parse("HTTPS://example.com:8443/api/v1?q=one");
	REQUIRE(url.has_value());
	CHECK(url->scheme == "https");
	CHECK(url->host == "example.com");
	CHECK(url->port == 8443);
	CHECK(url->path == "/api/v1");
	CHECK(url->query == "q=one");
	CHECK(url->str() == "https://example.com:8443/api/v1?q=one");
}

TEST_CASE(
	"http core: Url::parse handles default ports, bare query, and IPv6 literals",
	"[http.core]") {
	{
		auto url = chttp::Url::parse("http://example.com?x=1");
		REQUIRE(url.has_value());
		CHECK(url->port == 80);
		CHECK(url->path == "/");
		CHECK(url->query == "x=1");
		CHECK(url->str() == "http://example.com/?x=1");
	}
	{
		auto url = chttp::Url::parse("https://[2001:db8::1]:444/path");
		REQUIRE(url.has_value());
		CHECK(url->host == "[2001:db8::1]");
		CHECK(url->port == 444);
		CHECK(url->path == "/path");
		CHECK(url->str() == "https://[2001:db8::1]:444/path");
	}
}

TEST_CASE(
	"http core: Url::parse reports distinct URL error kinds",
	"[http.core]") {
	auto empty = chttp::Url::parse("");
	REQUIRE_FALSE(empty.has_value());
	CHECK(empty.error().kind == chttp::UrlErrorKind::empty);

	auto missing_scheme = chttp::Url::parse("example.com/path");
	REQUIRE_FALSE(missing_scheme.has_value());
	CHECK(missing_scheme.error().kind == chttp::UrlErrorKind::missing_scheme);

	auto unsupported = chttp::Url::parse("ftp://example.com/");
	REQUIRE_FALSE(unsupported.has_value());
	CHECK(unsupported.error().kind == chttp::UrlErrorKind::unsupported_scheme);

	auto missing_host = chttp::Url::parse("http://");
	REQUIRE_FALSE(missing_host.has_value());
	CHECK(missing_host.error().kind == chttp::UrlErrorKind::missing_host);

	std::string nul_host{"http://metadata.internal"};
	nul_host.push_back('\0');
	nul_host += ".attacker.example/";
	auto invalid_host = chttp::Url::parse(nul_host);
	REQUIRE_FALSE(invalid_host.has_value());
	CHECK(invalid_host.error().kind == chttp::UrlErrorKind::invalid_host);

	auto crlf_query = chttp::Url::parse("http://example.com/safe?q=1\r\nX-Injected: yes");
	REQUIRE_FALSE(crlf_query.has_value());
	CHECK(crlf_query.error().kind == chttp::UrlErrorKind::invalid_target);

	auto space_path = chttp::Url::parse("http://example.com/a path");
	REQUIRE_FALSE(space_path.has_value());
	CHECK(space_path.error().kind == chttp::UrlErrorKind::invalid_target);

	auto bad_port = chttp::Url::parse("http://example.com:0/");
	REQUIRE_FALSE(bad_port.has_value());
	CHECK(bad_port.error().kind == chttp::UrlErrorKind::invalid_port);

	std::string too_long(8193, 'x');
	too_long.replace(0, 7, "http://");
	auto long_url = chttp::Url::parse(too_long);
	REQUIRE_FALSE(long_url.has_value());
	CHECK(long_url.error().kind == chttp::UrlErrorKind::too_long);
}

TEST_CASE(
	"http core: Url::set_query_param percent-encodes and appends",
	"[http.core]") {
	auto url = chttp::Url::parse("http://example.com/search?old=1");
	REQUIRE(url.has_value());
	url->set_query_param("a b", "x/y?z");
	url->set_query_param("plus+key", "one two");
	CHECK(url->query == "old=1&a%20b=x%2Fy%3Fz&plus%2Bkey=one%20two");
	CHECK(url->str() == "http://example.com/search?old=1&a%20b=x%2Fy%3Fz&plus%2Bkey=one%20two");
}

TEST_CASE(
	"http core: Url::set_query_param accepts views into existing query",
	"[http.core]") {
	auto url = chttp::Url::parse("http://example.com/search");
	REQUIRE(url.has_value());
	auto const name = std::string(96, 'n');
	auto const value = std::string(96, 'v');
	url->query = name + "=" + value;
	std::string_view name_view{url->query.data(), name.size()};
	std::string_view value_view{url->query.data() + name.size() + 1UZ, value.size()};

	url->set_query_param(name_view, value_view);

	CHECK(url->query == name + "=" + value + "&" + name + "=" + value);
}

TEST_CASE(
	"http core: Url renders origin-form targets and Host header values",
	"[http.core]") {
	auto url = chttp::Url::parse("https://example.com:8443/api/v1?q=one");
	REQUIRE(url.has_value());
	CHECK_FALSE(url->uses_default_port());
	CHECK(url->origin_form_target_size() == std::string_view{"/api/v1?q=one"}.size());
	std::string target;
	url->append_origin_form_target(target);
	CHECK(target == "/api/v1?q=one");
	CHECK(url->host_header_value_size() == std::string_view{"example.com:8443"}.size());
	std::string host;
	url->append_host_header_value(host);
	CHECK(host == "example.com:8443");

	auto default_port = chttp::Url::parse("http://example.com/");
	REQUIRE(default_port.has_value());
	CHECK(default_port->uses_default_port());
	CHECK(default_port->host_header_value_size("override.test") == std::string_view{"override.test"}.size());
	std::string overridden_host;
	default_port->append_host_header_value(overridden_host, "override.test");
	CHECK(overridden_host == "override.test");
}

TEST_CASE(
	"http core: fallible request builders report URL errors without throwing",
	"[http.core]") {
	auto bad = chttp::try_get("example.com/path");
	REQUIRE_FALSE(bad.has_value());
	CHECK(bad.error().kind == chttp::UrlErrorKind::missing_scheme);

	auto builder = chttp::try_post("https://example.com/submit");
	REQUIRE(builder.has_value());
	auto req = std::move(*builder).body_view("payload").build();
	CHECK(req.method() == "POST");
	CHECK(req.url().host == "example.com");
	CHECK(req.body() == "payload");

	auto dynamic = chttp::try_request("PROPFIND", "https://example.com/root");
	REQUIRE(dynamic.has_value());
	CHECK(dynamic->method() == "PROPFIND");
	CHECK(dynamic->url().path == "/root");

	auto mutable_builder = chttp::ClientRequest::get("https://example.com/");
	auto changed = mutable_builder.try_url("http://example.org/next");
	REQUIRE(changed.has_value());
	CHECK(std::move(mutable_builder).build().url().host == "example.org");
}

TEST_CASE(
	"http core: server request aliases expose first-contact namespace names",
	"[http.core]") {
	static_assert(std::same_as<chttp::RunStatus, conflux::http::RunStatus>);
	static_assert(std::same_as<chttp::HttpRejectReason, conflux::http::HttpRejectReason>);
	static_assert(std::same_as<chttp::HttpRejectionMetrics, conflux::http::HttpRejectionMetrics>);
	static_assert(std::same_as<chttp::HttpServerMetrics, conflux::http::HttpServerMetrics>);
	static_assert(std::same_as<chttp::RequestView, conflux::http::RequestView>);
	static_assert(std::same_as<chttp::Request, conflux::http::RequestView>);
	static_assert(std::same_as<chttp::OwnedRequest, conflux::http::OwnedRequest>);
	static_assert(std::same_as<chttp::UploadedFile, conflux::http::UploadedFile>);
	static_assert(std::same_as<chttp::CloneableFunction<void()>, conflux::http::CloneableFunction<void()>>);
}

TEST_CASE(
	"http core: cloneable function supports common 32-byte captures",
	"[http.core]") {
	struct CommonHandlerCapture {
		std::shared_ptr<int> calls;
		std::string_view prefix;

		int operator ()(
			int increment) const {
			*calls += increment;
			return static_cast<int>(prefix.size()) + *calls;
		}
	};
	static_assert(sizeof(CommonHandlerCapture) == 32);

	auto calls = std::make_shared<int>(0);
	chttp::CloneableFunction<int(int)> handler{
		CommonHandlerCapture{.calls = calls, .prefix = "items"}
    };
	auto copy = handler;
	CHECK(handler(2) == 7);
	CHECK(copy(3) == 10);

	auto moved = std::move(copy);
	CHECK_FALSE(copy);
	CHECK(moved(1) == 11);

	chttp::CloneableFunction<int(int)> empty;
	CHECK_THROWS_AS(empty(1), std::bad_function_call);
}

TEST_CASE(
	"http core: controlled header classification is shared",
	"[http.core]") {
	CHECK(chttp::is_hop_by_hop_header("Connection"));
	CHECK(chttp::is_hop_by_hop_header("Trailer"));
	CHECK(chttp::is_hop_by_hop_header("Trailers"));
	CHECK(chttp::is_request_controlled_header("Host"));
	CHECK(chttp::is_request_controlled_header("Content-Length"));
	CHECK(chttp::is_request_controlled_header("CoNtEnT-LeNgTh"));
	CHECK(chttp::is_request_controlled_header("Transfer-Encoding"));
	CHECK_FALSE(chttp::is_request_controlled_header("Content-Type"));
	CHECK(chttp::is_response_framing_header("Content-Length"));
	CHECK(chttp::is_response_framing_header("Trailer"));
	CHECK_FALSE(chttp::is_response_framing_header("ETag"));
}

TEST_CASE(
	"http core: rejection reason helpers expose stable codes and statuses",
	"[http.core]") {
	CHECK(chttp::reject_reason_code(chttp::HttpRejectReason::duplicate_content_length) == "duplicate_content_length");
	CHECK(chttp::reject_reason_code(chttp::HttpRejectReason::header_block_too_large) == "header_block_too_large");
	CHECK(
		chttp::reject_reason_diagnostic_code(chttp::HttpRejectReason::header_block_too_large)
		== "http.reject.header_block_too_large");
	CHECK(
		chttp::reject_reason_diagnostic_code(chttp::HttpRejectReason::content_length_with_transfer_encoding)
		== "http.reject.content_length_with_transfer_encoding");
	CHECK(chttp::reject_reason_status(chttp::HttpRejectReason::duplicate_content_length) == 400);
	CHECK(chttp::reject_reason_status(chttp::HttpRejectReason::header_block_too_large) == 431);
	CHECK(chttp::reject_reason_status(chttp::HttpRejectReason::body_too_large) == 413);
	CHECK(chttp::reject_reason_status(chttp::HttpRejectReason::body_timeout) == 408);
	CHECK(chttp::reject_reason_code(chttp::HttpRejectReason::body_timeout) == "body_timeout");
	CHECK(
		chttp::reject_reason_detail(chttp::HttpRejectReason::content_length_with_transfer_encoding)
			.find("Content-Length")
		!= std::string_view::npos);
}

TEST_CASE(
	"http core: typed server request field extractors parse common values",
	"[http.core]") {
	conflux::http::HttpFieldsView params;
	params.emplace_back("id", "42");
	conflux::http::HttpFieldsView headers{true};
	headers.emplace_back("X-Limit", "128");
	conflux::http::HttpFieldsView query;
	query.emplace_back("page", "3");
	query.emplace_back("enabled", "yes");
	query.emplace_back("bad", "12x");
	conflux::http::HttpFieldsView form;
	form.emplace_back("price", "19.5");
	conflux::http::HttpFieldsView cookies;
	cookies.emplace_back("sid", "abc-123");

	conflux::http::RequestView req{
		"GET",
		"/items/42",
		{},
		"HTTP/1.1",
		"127.0.0.1",
		false,
		params,
		headers,
		query,
		form,
		cookies,
		std::span<conflux::http::UploadedFile const>{},
		{}};

	auto id = req.param_as<std::uint32_t>("id");
	REQUIRE(id.has_value());
	CHECK(*id == 42);

	auto limit = req.header_as<std::uint32_t>("x-limit");
	REQUIRE(limit.has_value());
	CHECK(*limit == 128);

	auto enabled = req.query_as<bool>("enabled");
	REQUIRE(enabled.has_value());
	CHECK(*enabled);

	auto price = req.form_as<double>("price");
	REQUIRE(price.has_value());
	CHECK(*price == 19.5);

	auto sid = req.cookie_as<std::string_view>("sid");
	REQUIRE(sid.has_value());
	CHECK(*sid == "abc-123");

	auto missing = req.optional_query_as<std::int32_t>("missing");
	REQUIRE(missing.has_value());
	CHECK_FALSE(missing->has_value());

	auto bad = req.query_as<std::int32_t>("bad");
	REQUIRE_FALSE(bad.has_value());
	CHECK(bad.error().kind == chttp::HttpFieldErrorKind::invalid);
	CHECK(bad.error().source == chttp::HttpFieldSource::query);
	CHECK(bad.error().name == "bad");
}

TEST_CASE(
	"http core: typed owned request field extractors preserve owned lifetimes",
	"[http.core]") {
	conflux::http::OwnedRequest req;
	req.headers.set("Content-Length", "512");
	req.query.emplace_back("debug", "off");
	req.cookies.emplace_back("theme", "dark");

	auto len = req.header_as<std::uint64_t>("content-length");
	REQUIRE(len.has_value());
	CHECK(*len == 512);

	auto debug = req.query_as<bool>("debug");
	REQUIRE(debug.has_value());
	CHECK_FALSE(*debug);

	auto theme = req.cookie_as<std::string>("theme");
	REQUIRE(theme.has_value());
	CHECK(*theme == "dark");

	auto missing = req.param_as<std::uint32_t>("id");
	REQUIRE_FALSE(missing.has_value());
	CHECK(missing.error().kind == chttp::HttpFieldErrorKind::missing);
	CHECK(missing.error().source == chttp::HttpFieldSource::params);
}

TEST_CASE(
	"http core: ClientRequest builder encodes auth and form bodies",
	"[http.core]") {
	conflux::http::HttpFields form{true};
	form.emplace_back("a b", "c+d");
	form.emplace_back("slash", "/=");

	auto req =
		chttp::ClientRequest::post("https://example.com/submit").basic("testuser", "testpass").body_form(form).build();

	CHECK(req.method() == "POST");
	constexpr std::string_view scheme = "Basic ";
	std::string_view const authorization = req.headers()["authorization"];
	REQUIRE(authorization.starts_with(scheme));
	CHECK(conflux::crypto::base64_decode(authorization.substr(scheme.size())) == "testuser:testpass");
	CHECK(req.headers()["content-type"] == "application/x-www-form-urlencoded");
	CHECK(req.body() == "a+b=c%2Bd&slash=%2F%3D");
}

TEST_CASE(
	"http core: ClientRequest builder exposes policy knobs and clear_body reset",
	"[http.core]") {
	chttp::HttpTimeouts timeouts{};
	timeouts.connect = std::chrono::milliseconds{1234};
	timeouts.first_byte = std::chrono::milliseconds{5678};

	auto req = chttp::ClientRequest::method("PROPFIND", "http://example.com/root")
				   .query("name", "a b")
				   .bearer("token-123")
				   .accept_json()
				   .if_none_match("\"abc\"")
				   .body("discard me")
				   .clear_body()
				   .body_json_raw("{\"ok\":true}")
				   .timeouts(timeouts)
				   .follow_redirects(3)
				   .verify_peer(false)
				   .server_name("sni.example")
				   .build();

	CHECK(req.method() == "PROPFIND");
	CHECK(req.url().str() == "http://example.com/root?name=a%20b");
	CHECK(req.headers()["authorization"] == "Bearer token-123");
	CHECK(req.headers()["accept"] == "application/json");
	CHECK(req.headers()["if-none-match"] == "\"abc\"");
	CHECK(req.headers()["content-type"] == "application/json");
	CHECK(req.body() == "{\"ok\":true}");
	CHECK(req.timeouts().connect == std::chrono::milliseconds{1234});
	CHECK(req.timeouts().first_byte == std::chrono::milliseconds{5678});
	CHECK(req.max_redirects() == 3);
	CHECK(req.follows_redirects());
	CHECK_FALSE(req.verify_peer());
	CHECK(req.server_name() == "sni.example");
}

TEST_CASE(
	"http core: ClientRequest builder formats conditional dates in HTTP-date form",
	"[http.core]") {
	auto epoch = std::chrono::system_clock::time_point{};
	auto req =
		chttp::ClientRequest::get("http://example.com/").if_modified_since(epoch).if_unmodified_since(epoch).build();

	CHECK(req.headers()["if-modified-since"] == "Thu, 01 Jan 1970 00:00:00 GMT");
	CHECK(req.headers()["if-unmodified-since"] == "Thu, 01 Jan 1970 00:00:00 GMT");
}

TEST_CASE(
	"http core: ClientRequest builder debug-asserts on double body setters",
	"[http.core][death]") {
#ifdef NDEBUG
	SKIP("assert inactive in release build");
#else
	REQUIRE(conflux::tests::run_assert_probe(ASSERT_PROBE_BIN, "body_after_body") == 42);
	REQUIRE(conflux::tests::run_assert_probe(ASSERT_PROBE_BIN, "json_after_body") == 42);
	REQUIRE(conflux::tests::run_assert_probe(ASSERT_PROBE_BIN, "form_after_body") == 42);
#endif
}

TEST_CASE(
	"http core: request views own uploaded files when converted",
	"[http.core]") {
	conflux::http::OwnedRequest req;
	req.method = "POST";
	req.path = "/upload";
	req.version = "HTTP/1.1";
	req.remote_addr = "127.0.0.1";
	req.files.push_back(conflux::http::UploadedFile::borrowed("file", "a.txt", "text/plain", "payload"));
	req.body = "body";

	conflux::http::RequestView view{req};
	auto owned = view.to_owned();
	REQUIRE(owned.files.size() == 1);
	CHECK(owned.files[0].owns_metadata);
	CHECK(owned.files[0].owns_data);
	CHECK(owned.files[0].name == "file");
	CHECK(owned.files[0].filename == "a.txt");
	CHECK(owned.files[0].content_type == "text/plain");
	CHECK(owned.files[0].data == "payload");

	req.files[0] = conflux::http::UploadedFile::borrowed("mutated", "b.txt", "text/html", "changed");
	req.body = "changed body";
	CHECK(owned.files[0].name == "file");
	CHECK(owned.files[0].data == "payload");
	CHECK(owned.body == "body");
}

TEST_CASE(
	"http core: entity-tag lists support quoted commas and weak comparison") {
	CHECK(conflux::http::entity_tag_matches("\"other\", W/\"a,b\"", "\"a,b\""));
	CHECK(conflux::http::entity_tag_matches("\"a,b\", \"tag\"", "W/\"tag\""));
	CHECK_FALSE(conflux::http::entity_tag_matches("W/\"tag\"", "\"tag\"", false));
	CHECK_FALSE(conflux::http::entity_tag_matches("W/\"tag\"", "W/\"tag\"", false));
	CHECK(conflux::http::entity_tag_matches("*", "W/\"tag\"", false));
	CHECK(conflux::http::entity_tag_matches("\"tag\"", "\"tag\"", false));
	CHECK_FALSE(conflux::http::entity_tag_matches("\"wrong\"", "\"tag\""));
}
