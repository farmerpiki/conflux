#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.http1_parser;

using conflux::http::ParserLimits;

TEST_CASE(
	"http1_parser: valid GET request parses correctly") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET /path HTTP/1.1\r\nHost: localhost\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::Ok);
	REQUIRE(out.method == "GET");
	REQUIRE(out.target == "/path");
	REQUIRE(out.version == "HTTP/1.1");
	REQUIRE(out.headers.size() == 1);
	REQUIRE(out.headers[0].first == "Host");
	REQUIRE(out.headers[0].second == "localhost");
}

TEST_CASE(
	"http1_parser: incomplete request returns Incomplete") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET /path HTTP/1.1\r\nHost: localhost\r\n", limits, out);
	REQUIRE(status == ParseStatus::Incomplete);
}

TEST_CASE(
	"http1_parser: missing HTTP version returns BadRequest") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET /path NOTHTTP\r\nHost: x\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: request with no headers parses correctly") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::Ok);
	REQUIRE(out.method == "GET");
	REQUIRE(out.target == "/");
	REQUIRE(out.headers.empty());
}

TEST_CASE(
	"http1_parser: incomplete request line over limit returns UriTooLong") {
	using namespace conflux::http1;
	ParserLimits limits{};
	limits.max_request_line_size = 12;
	ParsedRequest out;
	auto status = parse_request("GET /still-growing", limits, out);
	REQUIRE(status == ParseStatus::UriTooLong);
}

TEST_CASE(
	"http1_parser: URI too long returns UriTooLong") {
	using namespace conflux::http1;
	ParserLimits limits{};
	limits.max_request_line_size = 10;
	ParsedRequest out;
	auto status = parse_request("GET /very-long-path-here HTTP/1.1\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::UriTooLong);
}

TEST_CASE(
	"http1_parser: header with null std::byte returns BadRequest") {
	using namespace conflux::http1;
	using namespace std::string_literals;
	ParserLimits const limits{};
	ParsedRequest out;
	std::string raw = "GET / HTTP/1.1\r\nX-Bad: val\x00ue\r\n\r\n"s;
	auto status = parse_request(raw, limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: request target with control byte returns BadRequest") {
	using namespace conflux::http1;
	using namespace std::string_literals;
	ParserLimits const limits{};

	for (std::string const &raw: {
			 "GET /slow/\nforged HTTP/1.1\r\n\r\n"s,
			 "GET /slow/\rforged HTTP/1.1\r\n\r\n"s,
			 "GET /slow/\x1b[31m HTTP/1.1\r\n\r\n"s,
			 "GET /slow/\x7f HTTP/1.1\r\n\r\n"s,
		 }) {
		ParsedRequest out;
		auto status = parse_request(raw, limits, out);
		REQUIRE(status == ParseStatus::BadRequest);
	}
}

TEST_CASE(
	"http1_parser: incomplete header line over limit returns HeaderLineTooLarge") {
	using namespace conflux::http1;
	ParserLimits limits{};
	limits.max_header_line_size = 8;
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nX-Long: still-growing", limits, out);
	REQUIRE(status == ParseStatus::HeaderLineTooLarge);
}

TEST_CASE(
	"http1_parser: incomplete header count over limit returns TooManyHeaders") {
	using namespace conflux::http1;
	ParserLimits limits{};
	limits.max_headers = 2;
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\n", limits, out);
	REQUIRE(status == ParseStatus::TooManyHeaders);
}

TEST_CASE(
	"http1_parser: too many headers returns TooManyHeaders") {
	using namespace conflux::http1;
	ParserLimits limits{};
	limits.max_headers = 2;
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::TooManyHeaders);
}

TEST_CASE(
	"http1_parser: header value leading/trailing whitespace is stripped") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nX-Foo:   bar  \r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::Ok);
	REQUIRE(out.headers.size() == 1);
	REQUIRE(out.headers[0].second == "bar");
}

TEST_CASE(
	"http1_parser: HTTP/1.0 version is accepted") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.0\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::Ok);
	REQUIRE(out.version == "HTTP/1.0");
}

TEST_CASE(
	"http1_parser: empty method returns BadRequest") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request(" /path HTTP/1.1\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: invalid tchar in header name returns BadRequest") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nX Bad: value\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: folded header line returns BadRequest") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\nX-Foo: bar\r\n  continuation\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: header with empty name (bare colon) returns BadRequest") {
	using namespace conflux::http1;
	ParserLimits const limits{};
	ParsedRequest out;
	auto status = parse_request("GET / HTTP/1.1\r\n: value\r\n\r\n", limits, out);
	REQUIRE(status == ParseStatus::BadRequest);
}

TEST_CASE(
	"http1_parser: incremental headers retain syntax and limit validation across fragments") {
	using conflux::http1::ParseStatus;
	conflux::http1::HeaderScanState scan;
	conflux::http1::ParsedRequest incremental;
	for (std::string_view request:
		 {"GET / HTTP/1.1\r\n\r\n",
		  "GET /query?key=value HTTP/1.1\r\nHost: localhost\r\nX-Long: abcdefghijklmnopqrstuvwxyz\r\nX-Repeat: "
		  "one\r\nX-Repeat: two\r\n\r\n",
		  "POST /body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody",
		  "GET / HTTP/1.1\r\nBad Header: value\r\n\r\n"}) {
		for (std::size_t fragment_size: {std::size_t{1}, std::size_t{7}, std::size_t{32}}) {
			scan = {};
			conflux::http::ParserLimits limits;
			for (std::size_t end = std::min(fragment_size, request.size());;
				 end = std::min(end + fragment_size, request.size())) {
				auto const raw = request.substr(0, end);
				conflux::http1::ParsedRequest expected;
				auto const status = conflux::http1::parse_request(raw, limits, incremental, scan);
				auto const expected_status = conflux::http1::parse_request(raw, limits, expected);
				CHECK(status == expected_status);
				if (status == ParseStatus::Ok) {
					CHECK(incremental.method == expected.method);
					CHECK(incremental.target == expected.target);
					CHECK(incremental.version == expected.version);
					CHECK(incremental.headers == expected.headers);
					CHECK(incremental.header_end_offset == expected.header_end_offset);
				}
				if (status != ParseStatus::Incomplete || end == request.size()) {
					break;
				}
			}
		}
	}
	for (int limit_kind = 0; limit_kind < 4; ++limit_kind) {
		CAPTURE(limit_kind);
		scan = {};
		conflux::http::ParserLimits limits;
		if (limit_kind == 0) {
			limits.max_request_line_size = 8;
		}
		if (limit_kind == 1) {
			limits.max_header_line_size = 8;
		}
		if (limit_kind == 2) {
			limits.max_header_block_size = 30;
		}
		if (limit_kind == 3) {
			limits.max_headers = 1;
		}
		std::string_view const request = "GET / HTTP/1.1\r\nHost: localhost\r\nX-One: value\r\nX-Two: value\r\n\r\n";
		for (std::size_t end = 1; end <= request.size(); ++end) {
			auto const raw = request.substr(0, end);
			conflux::http1::ParsedRequest expected;
			auto const status = conflux::http1::parse_request(raw, limits, incremental, scan);
			CHECK(status == conflux::http1::parse_request(raw, limits, expected));
			if (status != ParseStatus::Incomplete) {
				break;
			}
		}
	}
}

TEST_CASE(
	"http1_parser: exact byte limits are invariant under every fragment boundary") {
	conflux::http::ParserLimits limits;
	limits.max_request_line_size = 14;
	limits.max_header_line_size = 7;
	limits.max_header_block_size = 7;
	limits.max_headers = 1;
	std::string_view const request = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
	conflux::http1::ParsedRequest whole;
	REQUIRE(conflux::http1::parse_request(request, limits, whole) == conflux::http1::ParseStatus::Ok);
	for (std::size_t split = 1; split < request.size(); ++split) {
		CAPTURE(split);
		conflux::http1::HeaderScanState scan;
		conflux::http1::ParsedRequest parsed;
		auto const prefix = request.substr(0, split);
		CHECK(conflux::http1::parse_request(prefix, limits, parsed) == conflux::http1::ParseStatus::Incomplete);
		CHECK(conflux::http1::parse_request(prefix, limits, parsed, scan) == conflux::http1::ParseStatus::Incomplete);
		CHECK(conflux::http1::parse_request(request, limits, parsed, scan) == conflux::http1::ParseStatus::Ok);
		CHECK(parsed.headers == whole.headers);
	}
}

TEST_CASE(
	"http1_parser: request-target forms match their methods") {
	using namespace conflux::http1;
	for (auto const line:
		 {"GET foo",
		  "GET /a#b",
		  "GET *",
		  "POST *",
		  "CONNECT /a",
		  "CONNECT example.com",
		  "CONNECT example.com:abc",
		  "GET http:///a",
		  "GET http://:443/a",
		  "CONNECT :443",
		  "GET http://user@example.com/a"}) {
		INFO(line);
		ParsedRequest parsed;
		REQUIRE(
			parse_request(std::format("{} HTTP/1.1\r\nHost: x\r\n\r\n", line), ParserLimits{}, parsed)
			== ParseStatus::BadRequest);
	}
	for (auto const line:
		 {"GET /a?b=c",
		  "OPTIONS *",
		  "CONNECT example.com:443",
		  "CONNECT [::1]:443",
		  "GET http://example.com/a?b=c",
		  "GET https://example.com",
		  "GET HTTP://example.com/a",
		  "GET hTtPs://example.com"}) {
		INFO(line);
		ParsedRequest parsed;
		REQUIRE(
			parse_request(std::format("{} HTTP/1.1\r\nHost: x\r\n\r\n", line), ParserLimits{}, parsed)
			== ParseStatus::Ok);
	}
}

TEST_CASE(
	"http1_parser publishes completed request-line versions before header completion and rejection") {
	using namespace conflux::http1;
	for (std::string_view const version: {"HTTP/1.0", "HTTP/1.1"}) {
		for (bool const malformed: {false, true}) {
			auto const line = std::format("GET / {}\r\n", version);
			auto const wire = line + (malformed ? "Bad Header: value\r\n\r\n" : "X-Test: value\r\n\r\n");
			HeaderScanState scan;
			for (std::size_t const size: std::views::iota(std::size_t{1}, wire.size() + 1)) {
				CAPTURE(version, malformed, size);
				ParsedRequest parsed;
				auto const status = parse_request(std::string_view{wire}.substr(0, size), ParserLimits{}, parsed, scan);
				CHECK(
					status
					== (size == wire.size() ? (malformed ? ParseStatus::BadRequest : ParseStatus::Ok) :
											  ParseStatus::Incomplete));
				CHECK(parsed.version == (size >= line.size() ? version : std::string_view{}));
			}
		}
		for (bool const incremental: {false, true}) {
			ParserLimits limits;
			limits.max_header_line_size = 4;
			HeaderScanState scan;
			ParsedRequest parsed;
			auto const prefix = std::format("GET / {}\r\n", version);
			if (incremental) {
				REQUIRE(parse_request(prefix, limits, parsed, scan) == ParseStatus::Incomplete);
			}
			auto const wire = prefix + "X-Test: too-long\r\n\r\n";
			auto const status = parse_request(wire, limits, parsed, scan);
			CHECK(status == ParseStatus::HeaderLineTooLarge);
			CHECK(parsed.version == version);
		}
	}
}
