// Plain TU — helper API behavior does not need an E2E server.
#include <catch2/catch_test_macros.hpp>
#include <locale.h>

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.server_types;
import conflux.net.http.parse_helpers;
import conflux.net.http.response;
import conflux.net.http.realtime;
import conflux.net.http_server_helpers;

TEST_CASE(
	"http_server_helpers: Content-Length parser validates decimal limits",
	"[http_server_helpers]") {
	auto exact = conflux::http::parse_content_length_limited("12", 12);
	REQUIRE(exact.has_value());
	CHECK(*exact == 12);

	auto malformed = conflux::http::parse_content_length_limited("12x", 99);
	REQUIRE_FALSE(malformed.has_value());
	CHECK(malformed.error() == conflux::http::ContentLengthParseError::malformed);

	auto empty = conflux::http::parse_content_length_limited("", 99);
	REQUIRE_FALSE(empty.has_value());
	CHECK(empty.error() == conflux::http::ContentLengthParseError::malformed);

	auto too_large = conflux::http::parse_content_length_limited("13", 12);
	REQUIRE_FALSE(too_large.has_value());
	CHECK(too_large.error() == conflux::http::ContentLengthParseError::too_large);
}

TEST_CASE(
	"http_server_helpers: header name validation follows HTTP token grammar",
	"[http_server_helpers]") {
	CHECK(conflux::http::is_valid_header_name("X-Request-ID"));
	CHECK(conflux::http::is_valid_header_name("!#$%&'*+-.^_`|~09AZaz"));
	CHECK_FALSE(conflux::http::is_valid_header_name(""));
	CHECK_FALSE(conflux::http::is_valid_header_name("Bad Header"));
	CHECK_FALSE(conflux::http::is_valid_header_name("Bad:Header"));
	CHECK_FALSE(conflux::http::is_valid_header_name(std::string_view{"\xC3\xA9", 2}));
}

TEST_CASE(
	"http_server_helpers: format_response filters invalid/framing headers and cookies",
	"[http_server_helpers]") {
	conflux::http::Response resp = conflux::http::Response::text("hello");
	resp.status_text = std::string{"OK\r\nInjected: bad"};
	resp.content_type = std::string{"text/plain\r\nSet-Cookie: session=attacker"};
	resp.headers["X-Good"] = "yes";
	resp.headers["Bad Header"] = "dropped";
	resp.headers["X-Bad-Value"] = std::string{"bad\x7F"};
	resp.headers["Content-Length"] = "999";
	resp.headers["Connection"] = "upgrade";
	resp.set_cookies.push_back("sid=1; Path=/");
	resp.set_cookies.push_back(std::string{"bad=1\x7F"});

	auto wire = conflux::http::format_response(resp, "h3=\":443\"", true);
	CHECK(wire.find("HTTP/1.1 200 \r\n") == 0);
	CHECK(wire.find("Content-Length: 5\r\n") != std::string::npos);
	CHECK(wire.find("X-Good: yes\r\n") != std::string::npos);
	CHECK(wire.find("Set-Cookie: sid=1; Path=/\r\n") != std::string::npos);
	CHECK(wire.find("Alt-Svc: h3=\":443\"\r\n") != std::string::npos);
	CHECK(wire.find("Connection: close\r\n\r\nhello") != std::string::npos);
	CHECK(wire.find("Bad Header") == std::string::npos);
	CHECK(wire.find("X-Bad-Value") == std::string::npos);
	CHECK(wire.find("Content-Length: 999") == std::string::npos);
	CHECK(wire.find("Content-Type: text/plain") == std::string::npos);
	CHECK(wire.find("Connection: upgrade") == std::string::npos);
	CHECK(wire.find("bad=1") == std::string::npos);
	CHECK(wire.find("Injected") == std::string::npos);
	CHECK(wire.find("session=attacker") == std::string::npos);
}

TEST_CASE(
	"http_server_helpers: format_response emits WebSocket upgrade handshake",
	"[http_server_helpers]") {
	auto up = std::make_shared<conflux::http::WsUpgrade>();
	up->accept_key = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

	conflux::http::Response resp;
	resp.set_ws_upgrade(up);
	resp.headers["X-Handshake"] = "retained";
	resp.set_text_body("body ignored by upgrade");
	resp.set_ws_upgrade(up);

	auto wire = conflux::http::format_response(resp, "h3=\":443\"", true);
	CHECK(wire ==
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
		"X-Handshake: retained\r\n\r\n");
}

TEST_CASE(
	"http_server_helpers: format_response suppresses bodies where HTTP forbids them",
	"[http_server_helpers]") {
	conflux::http::Response no_content = conflux::http::Response::text("body");
	no_content.status = 204;
	no_content.status_text = "No Content";
	CHECK(conflux::http::format_response(no_content).find("body") == std::string::npos);
	CHECK(conflux::http::format_response(no_content).find("Content-Length") == std::string::npos);

	conflux::http::Response not_modified;
	not_modified.status = 304;
	not_modified.status_text = "Not Modified";
	not_modified.content_length_hint = 123;
	CHECK(conflux::http::format_response(not_modified).find("Content-Length: 123\r\n") != std::string::npos);

	conflux::http::Response head = conflux::http::Response::text("body");
	head.head_only = true;
	auto wire = conflux::http::format_response(head);
	CHECK(wire.find("Content-Length: 4\r\n") != std::string::npos);
	CHECK(wire.ends_with("\r\n\r\n"));
}

TEST_CASE(
	"http_server_helpers: small formatting helpers are deterministic",
	"[http_server_helpers]") {
	CHECK(conflux::http::format_sse_headers(false).find("Connection: keep-alive\r\n") != std::string::npos);
	CHECK(conflux::http::format_sse_headers(true).find("Connection: close\r\n") != std::string::npos);
	CHECK(conflux::http::format_http_chunk("hello") == "5\r\nhello\r\n");
	CHECK(conflux::http::format_http_chunk("") == "0\r\n\r\n");
}

TEST_CASE(
	"http_server_helpers: header parameter extraction handles quoted and token values",
	"[http_server_helpers]") {
	std::string decoded_value;
	std::string_view header = R"(form-data; name="upload"; filename="a b.txt")";
	CHECK(conflux::http::extract_param(header, "name", decoded_value) == "upload");
	CHECK(conflux::http::extract_param(header, "filename", decoded_value) == "a b.txt");
	CHECK(
		conflux::http::extract_param("attachment; filename=plain.txt; size=3", "filename", decoded_value)
		== "plain.txt");
	CHECK(
		conflux::http::extract_param("attachment; filename=unterminated", "filename", decoded_value) == "unterminated");
	CHECK(conflux::http::extract_param("attachment; filename", "filename", decoded_value).has_value() == false);
	CHECK(conflux::http::extract_param(header, "missing", decoded_value).has_value() == false);
	CHECK(conflux::http::extract_param("multipart/form-data; boundary=abc123", "boundary", decoded_value) == "abc123");
	CHECK(
		conflux::http::extract_param("form-data; filename=only-file.txt", "name", decoded_value).has_value() == false);
	CHECK(conflux::http::extract_param("form-data; x-name=wrong; name=right", "name", decoded_value) == "right");
	CHECK(conflux::http::extract_param("form-data; NAME=upper", "name", decoded_value) == "upper");
	CHECK(
		conflux::http::extract_param(R"(form-data; name="upload"; filename="a;b.txt")", "filename", decoded_value)
		== "a;b.txt");
	CHECK(
		conflux::http::extract_param(
			R"(multipart/form-data; boundary="abc;123"; charset=utf-8)",
			"boundary",
			decoded_value)
		== "abc;123");
}

TEST_CASE(
	"http_server_helpers: header parameters decode quoted-pairs and retain presence",
	"[http_server_helpers]") {
	std::string decoded_value;
	std::string_view const header = R"(form-data; name="up\"load\\slot"; filename="")";
	auto name = conflux::http::extract_param(header, "name", decoded_value);
	REQUIRE(name.has_value());
	CHECK(*name == "up\"load\\slot");
	CHECK(decoded_value == *name);
	auto filename = conflux::http::extract_param(header, "filename", decoded_value);
	REQUIRE(filename.has_value());
	CHECK(filename->empty());
	CHECK(decoded_value.empty());
	CHECK_FALSE(conflux::http::extract_param(header, "missing", decoded_value).has_value());
	CHECK_FALSE(conflux::http::extract_param(R"(form-data; name="unterminated)", "name", decoded_value).has_value());
	CHECK_FALSE(conflux::http::extract_param(R"(form-data; name="closed"junk)", "name", decoded_value).has_value());
	std::string_view const plain = R"(form-data; name="plain")";
	auto const borrowed = conflux::http::extract_param(plain, "name", decoded_value);
	REQUIRE(borrowed.has_value());
	CHECK(borrowed->data() == plain.data() + plain.find('"') + 1);
	CHECK(decoded_value.empty());
}

TEST_CASE(
	"http types: header_items split item params with quoted semicolon support",
	"[http_server_helpers]") {
	auto items = conflux::http::header_items(R"(gzip;q=0.5; note="a;b", br; q=1)");
	auto it = items.begin();
	REQUIRE(it != items.end());
	auto gzip = *it;
	CHECK(gzip.name == "gzip");
	CHECK_FALSE(gzip.has_value);
	CHECK(conflux::http::parse_http_q(gzip.params) == 0.5F);

	++it;
	REQUIRE(it != items.end());
	auto br = *it;
	CHECK(br.name == "br");
	CHECK_FALSE(br.has_value);
	CHECK(conflux::http::parse_http_q(br.params) == 1.0F);

	++it;
	CHECK(it == items.end());

	auto directives = conflux::http::header_items("max-age=60, no-cache");
	auto directive_it = directives.begin();
	REQUIRE(directive_it != directives.end());
	auto max_age = *directive_it;
	CHECK(max_age.name == "max-age");
	CHECK(max_age.has_value);
	CHECK(max_age.value == "60");

	++directive_it;
	REQUIRE(directive_it != directives.end());
	auto no_cache = *directive_it;
	CHECK(no_cache.name == "no-cache");
	CHECK_FALSE(no_cache.has_value);
}

TEST_CASE(
	"http types: Accept-Encoding q parser separates grammar from merge policy",
	"[http_server_helpers]") {
	auto max_qs = conflux::http::parse_accept_encoding_qs("gzip;q=0.2, GZip;q=0.8, br;q=0, *;q=0.1");
	CHECK(max_qs.gzip == 0.8F);
	CHECK(max_qs.br == 0.0F);
	CHECK(max_qs.zstd == -1.0F);
	CHECK(max_qs.wildcard == 0.1F);

	auto first_qs =
		conflux::http::parse_accept_encoding_qs("gzip;q=0.2, GZip;q=0.8", conflux::http::AcceptEncodingMerge::first);
	CHECK(first_qs.gzip == 0.2F);
}

TEST_CASE(
	"http_server_helpers: cookies parse repeated and valueless entries",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView cookies;
	conflux::http::parse_cookies("a=1; b=two words ; flag; a=2", cookies);

	REQUIRE(cookies.size() == 4);
	CHECK(cookies.values("a").size() == 2);
	CHECK(cookies.values("a")[0] == "1");
	CHECK(cookies.values("a")[1] == "2");
	CHECK(cookies["b"] == "two words");
	CHECK(cookies["flag"].empty());
}

TEST_CASE(
	"http_server_helpers: cookie parser trims RFC optional whitespace",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView cookies;
	conflux::http::parse_cookies("\t sid = abc \t;\t csrf_token = tok \t; ;\tflag\t", cookies);

	REQUIRE(cookies.size() == 3);
	CHECK(cookies["sid"] == "abc");
	CHECK(cookies["csrf_token"] == "tok");
	CHECK(cookies["flag"].empty());
	CHECK(cookies["\tsid"].empty());
}

TEST_CASE(
	"http_server_helpers: connection tokens are comma split and case-insensitive",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView headers{true};
	headers.emplace_back("Connection", "keep-alive, Upgrade");
	headers.emplace_back("connection", "x-custom");

	CHECK(conflux::http::has_connection_token(headers, "upgrade"));
	CHECK(conflux::http::has_connection_token(headers, "KEEP-ALIVE"));
	CHECK(conflux::http::has_connection_token(headers, "x-custom"));
	CHECK_FALSE(conflux::http::has_connection_token(headers, "close"));
}

TEST_CASE(
	"http_server_helpers: expect and transfer-encoding validation reject ambiguous framing",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView headers{true};
	CHECK(conflux::http::parse_expect_header(headers) == conflux::http::ExpectState::none);

	CHECK(conflux::http::parse_expect_value("") == conflux::http::ExpectState::none);
	CHECK(conflux::http::parse_expect_value("100-continue, 100-continue") == conflux::http::ExpectState::continue_100);
	CHECK(conflux::http::parse_expect_value("100-continue, other-token") == conflux::http::ExpectState::unsupported);

	headers.emplace_back("Expect", "100-continue");
	CHECK(conflux::http::parse_expect_header(headers) == conflux::http::ExpectState::continue_100);
	headers.emplace_back("Expect", "other-token");
	CHECK(conflux::http::parse_expect_header(headers) == conflux::http::ExpectState::unsupported);

	conflux::http::HttpFieldsView chunked{true};
	chunked.emplace_back("Transfer-Encoding", "chunked");
	CHECK(conflux::http::has_valid_chunked_transfer_encoding(chunked));

	conflux::http::HttpFieldsView double_chunked{true};
	double_chunked.emplace_back("Transfer-Encoding", "chunked, chunked");
	CHECK_FALSE(conflux::http::has_valid_chunked_transfer_encoding(double_chunked));

	conflux::http::HttpFieldsView identity{true};
	identity.emplace_back("Transfer-Encoding", "identity");
	CHECK_FALSE(conflux::http::has_valid_chunked_transfer_encoding(identity));

	conflux::http::HttpFieldsView empty_token{true};
	empty_token.emplace_back("Transfer-Encoding", "chunked,");
	CHECK_FALSE(conflux::http::has_valid_chunked_transfer_encoding(empty_token));
}

TEST_CASE(
	"http_server_helpers: urlencoded parsing borrows plain fields and owns decoded fields",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView fields;
	conflux::http::parse_urlencoded("plain=value&spaced=a+b&encoded=%7Bok%7D&flag", fields);

	REQUIRE(fields.size() == 4);
	CHECK(fields["plain"] == "value");
	CHECK(fields["spaced"] == "a b");
	CHECK(fields["encoded"] == "{ok}");
	CHECK(fields["flag"].empty());
}

TEST_CASE(
	"http_server_helpers: urlencoded parsing skips empty delimiter components",
	"[http_server_helpers]") {
	conflux::http::HttpFieldsView fields;
	conflux::http::parse_urlencoded("&&plain=value&&flag&&", fields);

	REQUIRE(fields.size() == 2);
	CHECK(fields["plain"] == "value");
	CHECK(fields["flag"].empty());
}

TEST_CASE(
	"http_server_helpers: multipart parser captures text fields and uploaded files",
	"[http_server_helpers]") {
	static constexpr std::string_view body =
		"--AaB03x\r\n"
		"Content-Disposition: form-data; name=\"title\"\r\n"
		"\r\n"
		"Report\r\n"
		"--AaB03x\r\n"
		"Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\n"
		"Content-Type: text/plain\r\n"
		"\r\n"
		"file-body\r\n"
		"--AaB03x--\r\n";

	conflux::http::HttpFieldsView form;
	std::vector<conflux::http::UploadedFile> files;
	conflux::http::parse_multipart(body, "AaB03x", form, files);

	REQUIRE(form.size() == 1);
	CHECK(form["title"] == "Report");
	REQUIRE(files.size() == 1);
	CHECK(files[0].name == "upload");
	CHECK(files[0].filename == "a.txt");
	CHECK(files[0].content_type == "text/plain");
	CHECK(files[0].data == "file-body");
}

TEST_CASE(
	"http_server_helpers: multipart decoded field names survive append and view copies",
	"[http_server_helpers]") {
	std::string_view const body = "--b\r\nContent-Disposition: form-data; name=\"fi\\;eld\"\r\n\r\nvalue\r\n--b--\r\n";
	conflux::http::HttpFieldsView form;
	form.emplace_back_owned("existing", "retained");
	std::vector<conflux::http::UploadedFile> files;
	REQUIRE(conflux::http::parse_multipart(body, "b", form, files));
	auto copied = form;
	form.clear();
	CHECK(copied["existing"] == "retained");
	CHECK(copied["fi;eld"] == "value");
}

TEST_CASE(
	"http_server_helpers: multipart parser ignores malformed part header names",
	"[http_server_helpers]") {
	auto parse = [](std::string_view part_headers) {
		std::string body;
		body.reserve(part_headers.size() + 64);
		body += "--b\r\n";
		body += part_headers;
		body += "\r\n\r\nvalue\r\n--b--\r\n";
		conflux::http::HttpFieldsView form;
		std::vector<conflux::http::UploadedFile> files;
		conflux::http::parse_multipart(body, "b", form, files);
		return std::pair{std::move(form), std::move(files)};
	};

	auto leading = parse(" Content-Disposition: form-data; name=\"field\"");
	CHECK(leading.first.empty());
	CHECK(leading.second.empty());

	auto trailing = parse("Content-Disposition : form-data; name=\"field\"");
	CHECK(trailing.first.empty());
	CHECK(trailing.second.empty());

	auto folded =
		parse(" Content-Disposition: form-data; name=\"upload\"; filename=\"x.txt\"\r\n Content-Type: text/plain");
	CHECK(folded.first.empty());
	CHECK(folded.second.empty());
}

TEST_CASE(
	"http_server_helpers: complete and incremental chunked decoders agree",
	"[http_server_helpers]") {
	std::string body;
	auto consumed =
		conflux::http::decode_chunked("4;ext=1\r\nWiki\r\n5\r\npedia\r\n0\r\nX-Trailer: ok\r\n\r\nextra", 64, 8, body);
	REQUIRE(consumed > 0);
	CHECK(body == "Wikipedia");

	std::string raw = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nWiki\r\n";
	std::size_t const start = raw.find("4\r\n");
	REQUIRE(start != std::string::npos);
	conflux::http::ChunkedDecodeState st;
	CHECK(conflux::http::decode_chunked_incremental(raw, start, 64, 8, st) == 0);
	CHECK(st.body == "Wiki");
	CHECK(st.body_bytes == 4UZ);
	raw += "5\r\npedia\r\n0\r\n\r\n";
	auto inc_consumed = conflux::http::decode_chunked_incremental(raw, start, 64, 8, st);
	REQUIRE(inc_consumed > 0);
	CHECK(st.body == "Wikipedia");
	CHECK(st.body_bytes == 9UZ);
	CHECK(static_cast<std::size_t>(inc_consumed) == raw.size() - start);
}

TEST_CASE(
	"http_server_helpers: chunked decoder reports incomplete, malformed, and too-large bodies",
	"[http_server_helpers]") {
	std::string body;
	CHECK(conflux::http::decode_chunked("4\r\nWi", 64, 8, body) == 0);
	CHECK(conflux::http::decode_chunked("x\r\nnope\r\n", 64, 8, body) == -1);
	CHECK(conflux::http::decode_chunked("5\r\nhello\r\n0\r\n\r\n", 4, 8, body) == -2);

	conflux::http::ChunkedDecodeState st;
	CHECK(conflux::http::decode_chunked_incremental("5\r\nhello\r\n0\r\n\r\n", 0, 4, 8, st) == -2);

	std::string oversized_size_line(conflux::http::kMaxChunkSizeLineBytes + 1, '1');
	conflux::http::ChunkedDecodeState size_line_state;
	CHECK(conflux::http::decode_chunked_incremental(oversized_size_line, 0, 64, 8, size_line_state) == -1);

	std::string oversized_trailer = "0\r\n";
	oversized_trailer.append(conflux::http::kMaxChunkTrailerBytes + 1, 'x');
	conflux::http::ChunkedDecodeState trailer_state;
	CHECK(conflux::http::decode_chunked_incremental(oversized_trailer, 0, 64, 8, trailer_state) == -1);
}

TEST_CASE(
	"http_server_helpers: SSE includes Date") {
	auto const headers = conflux::http::format_sse_headers(true);
	CHECK(headers.find("\r\nDate: ") != std::string::npos);
	CHECK(headers.ends_with("Connection: close\r\n\r\n"));
}

TEST_CASE(
	"http_server_helpers: chunk extensions and trailers require valid field syntax") {
	for (std::string_view const line: {"1;name=token", "1 \t; name = \"a\\\"b\" ; flag", "1;name=\"\""}) {
		std::string body;
		CHECK(
			conflux::http::decode_chunked(std::format("{}\r\nx\r\n0\r\nX-Trailer: value\r\n\r\n", line), 64, 8, body)
			> 0);
		CHECK(body == "x");
	}
	for (std::string_view const line:
		 {"1;",
		  "1;=value",
		  "1;name=",
		  "1;name=\"unterminated",
		  "1;bad:name=value",
		  "1;name=\"bad\x01\"",
		  "1;name=\"ok\"junk"}) {
		std::string body;
		CHECK(conflux::http::decode_chunked(std::format("{}\r\nx\r\n0\r\n\r\n", line), 64, 8, body) == -1);
	}
	for (std::string_view const trailer:
		 {"missing-colon",
		  "Bad Name: value",
		  "X-Trailer: bad\x01",
		  "Content-Length: 1",
		  "Transfer-Encoding: chunked"}) {
		std::string body;
		CHECK(conflux::http::decode_chunked(std::format("0\r\n{}\r\n\r\n", trailer), 64, 8, body) == -1);
	}
}

TEST_CASE(
	"http_server_helpers: HTTP dates ignore process time locale and apply the relative RFC850 year") {
	auto const original = std::string{::setlocale(LC_TIME, nullptr)};
	auto const changed = ::setlocale(LC_TIME, "de_DE.UTF-8");
	INFO("German LC_TIME available: " << (changed != nullptr));
	auto const formatted = conflux::http::http_date(time_t{784111777});
	auto const modern = conflux::http::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT");
	auto const obsolete = conflux::http::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT");
	auto const ascii = conflux::http::parse_http_date("Sun Nov  6 08:49:37 1994");
	CHECK(::setlocale(LC_TIME, original.c_str()) != nullptr);
	CHECK(formatted == "Sun, 06 Nov 1994 08:49:37 GMT");
	CHECK(modern == time_t{784111777});
	CHECK(obsolete.has_value());
	CHECK(ascii == modern);
	auto const current =
		std::chrono::year_month_day{std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
	auto const current_year = static_cast<int>(current.year());
	for (auto const delta: {49, 51}) {
		auto const supplied_year = current_year + delta;
		auto const expected_year = delta > 50 ? supplied_year - 100 : supplied_year;
		auto const value = std::format("Sunday, 06-Nov-{:02} 08:49:37 GMT", supplied_year % 100);
		auto const expected = std::chrono::sys_days{std::chrono::year{expected_year} / std::chrono::November / 6}
							+ std::chrono::hours{8}
							+ std::chrono::minutes{49}
							+ std::chrono::seconds{37};
		CHECK(conflux::http::parse_http_date(value) == std::chrono::system_clock::to_time_t(expected));
	}
	CHECK_FALSE(conflux::http::parse_http_date("Fri, 30 Feb 2024 08:49:37 GMT").has_value());
}
