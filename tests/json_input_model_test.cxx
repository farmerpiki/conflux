// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.json;
import conflux.json.native_provider;

using namespace conflux::json;

TEST_CASE(
	"json: parsers and checked builders reject non-scalar UTF-8",
	"[json][input][conformance]") {
	for (std::string_view const bytes:
		 {"\xE0\x80\x80",
		  "\xE0\x9F\xBF",
		  "\xED\xA0\x80",
		  "\xED\xBF\xBF",
		  "\xF0\x80\x80\x80",
		  "\xF0\x8F\xBF\xBF",
		  "\xF4\x90\x80\x80",
		  "\xF4\xBF\xBF\xBF"}) {
		for (auto const mode: {ParseMode::strict, ParseMode::json5}) {
			for (std::string_view const prefix: {"", "\\n"}) {
				auto const quoted = std::format("\"{}{}\"", prefix, bytes);
				for (auto const &input: {quoted, "{" + quoted + ":0}", "{\"k\":0,\"k\":" + quoted + "}"}) {
					auto const parsed = parse(input, {.duplicate_key = DuplicateKeyPolicy::first_wins, .mode = mode});
					REQUIRE_FALSE(parsed.has_value());
					CHECK(parsed.error().code == JsonIssueCode::invalid_utf8);
				}
				auto const decoded = decode_full<std::string>(quoted, {.mode = mode});
				REQUIRE_FALSE(decoded.has_value());
				CHECK(decoded.error().code == JsonIssueCode::invalid_utf8);
				if (mode == ParseMode::json5) {
					auto const single = std::format("'{}{}'", prefix, bytes);
					CHECK_FALSE(parse(single, {.mode = mode}).has_value());
					CHECK_FALSE(decode_full<std::string>(single, {.mode = mode}).has_value());
				}
			}
		}
		auto builder = value_builder();
		auto array = builder.begin_array();
		REQUIRE(array.has_value());
		auto const built = array->append_string_checked(bytes);
		REQUIRE_FALSE(built.has_value());
		CHECK(built.error().code == JsonIssueCode::invalid_utf8);
	}
}

TEST_CASE(
	"json: Unicode scalar boundary encodings remain valid",
	"[json][input][conformance]") {
	for (std::string_view const bytes:
		 {"\xDF\xBF", "\xE0\xA0\x80", "\xED\x9F\xBF", "\xEE\x80\x80", "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"}) {
		auto const input = std::format("\"{}\"", bytes);
		auto const parsed = parse(input);
		REQUIRE(parsed.has_value());
		CHECK(*parsed->root().as_string() == bytes);
		auto const decoded = decode_full<std::string>(input);
		REQUIRE(decoded.has_value());
		CHECK(*decoded == bytes);
		auto builder = value_builder();
		auto array = builder.begin_array();
		REQUIRE(array.has_value());
		CHECK(array->append_string_checked(bytes).has_value());
	}
}

TEST_CASE(
	"json: BOM at start is skipped",
	"[json][input]") {
	std::string_view bom_json = "\xEF\xBB\xBF\"hello\"";
	auto res = parse(bom_json);
	REQUIRE(res.has_value());
	CHECK(*res->root().as_string() == "hello");
}

TEST_CASE(
	"json: invalid UTF-8 is rejected",
	"[json][input]") {
	std::string_view bad = "\"\x80\"";
	auto res = parse(bad);
	REQUIRE_FALSE(res.has_value());
	CHECK(res.error().code == JsonIssueCode::invalid_utf8);
}
