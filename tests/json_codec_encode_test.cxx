// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.json;
import conflux.json.native_provider;

using namespace conflux::json;

enum class Color {
	red,
	green,
	blue,
};

template<>
struct conflux::json::JsonCodec<Color> {
	static std::expected<Color, JsonError> decode(
		NodeRef n) {
		auto s = n.as_string();
		if (!s) {
			return std::unexpected(std::move(s).error());
		}
		if (*s == "red") {
			return Color::red;
		}
		if (*s == "green") {
			return Color::green;
		}
		if (*s == "blue") {
			return Color::blue;
		}
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::invalid_value,
				.target_type = std::string{type_name()},
				.message = std::format("unknown Color spelling: {}", *s)});
	}

	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		Color c) {
		switch (c) {
		case Color::red  : return b.set_string("red");
		case Color::green: return b.set_string("green");
		case Color::blue : return b.set_string("blue");
		}
		return std::unexpected(
			JsonError{
				.stage = JsonStage::build,
				.code = JsonIssueCode::invalid_value,
				.target_type = std::string{type_name()},
				.message = "Color enum value outside declared range"});
	}

	static constexpr std::string_view type_name() { return "Color"; }
};

struct CodecArray {
	std::vector<std::int64_t> values;
};

template<>
struct conflux::json::JsonMembers<CodecArray> {
	static constexpr auto members() { return std::tuple{json_member("values", &CodecArray::values)}; }
};

template<>
struct conflux::json::JsonCodec<CodecArray> {
	static std::expected<CodecArray, JsonError> decode(
		NodeRef node) {
		return JsonCodec<std::vector<std::int64_t>>::decode(node).transform(
			[](auto values) { return CodecArray{.values = std::move(values)}; });
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &builder,
		CodecArray const &value) {
		return builder.set(value.values);
	}
};

TEST_CASE(
	"json: direct output honors custom codecs over member metadata",
	"[json][codec][dump]") {
	CodecArray const value{
		.values = {1, 2}
    };
	auto direct = dump_direct(value);
	REQUIRE(direct);
	CHECK(*direct == "[1,2]");
	auto native = conflux::json::boundary::NativeJsonProvider::dump_json(value);
	REQUIRE(native);
	CHECK(*native == "[1,2]");
	for (bool copy: {false, true}) {
		auto decoded =
			conflux::json::boundary::NativeJsonProvider::decode_json<CodecArray>("[1,2]", {.copy_input = copy});
		REQUIRE(decoded);
		CHECK(decoded->values == value.values);
	}
	auto nested = decode_full<std::map<std::string, CodecArray>>(R"({"array":[1,2]})");
	REQUIRE(nested);
	CHECK(nested->at("array").values == value.values);
}

TEST_CASE(
	"json: direct output preserves truncation and nested codec indentation",
	"[json][codec][dump]") {
	std::vector<CodecArray> const value{{.values = {1, 2}}, {.values = {3}}};
	ValueBuilder builder;
	REQUIRE(builder.set(value));
	auto document = std::move(builder).finish();
	REQUIRE(document);
	for (bool pretty: {false, true}) {
		for (char indent_char: {' ', '\t', '\n'}) {
			for (auto depth:
				 {std::optional<std::size_t>{},
				  std::optional<std::size_t>{0},
				  std::optional<std::size_t>{1},
				  std::optional<std::size_t>{2}}) {
				JsonDumpOptions const options{.pretty = pretty, .indent_char = indent_char, .truncate_depth = depth};
				auto expected = document->dump(options);
				auto direct = dump_direct(value, options);
				REQUIRE(expected);
				REQUIRE(direct);
				CHECK(*direct == *expected);
				std::string streamed;
				REQUIRE(write_json_direct_to(value, options, [&](std::string_view part) { streamed += part; }));
				CHECK(streamed == *expected);
			}
		}
	}
	std::vector<std::vector<std::int64_t>> const builtin{
		{1, 2}
    };
	auto truncated = dump_direct(builtin, {.truncate_depth = 0});
	REQUIRE(truncated);
	CHECK(*truncated == "[null]");
}

struct DuplicateMemberNames {
	std::optional<std::int64_t> first{1};
	std::optional<std::int64_t> second{2};
};

template<>
struct conflux::json::JsonMembers<DuplicateMemberNames> {
	static constexpr auto members() {
		return std::tuple{
			json_member("same", &DuplicateMemberNames::first),
			json_member("same", &DuplicateMemberNames::second)};
	}
};

TEST_CASE(
	"json: direct output rejects duplicate member metadata",
	"[json][codec][dump]") {
	auto result = dump_direct(DuplicateMemberNames{});
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().code == JsonIssueCode::duplicate_member);
}

TEST_CASE(
	"json: decoders reject duplicate member metadata consistently",
	"[json][codec]") {
	for (bool copy: {false, true}) {
		auto result = conflux::json::boundary::NativeJsonProvider::decode_json<DuplicateMemberNames>(
			R"({"same":1})",
			{.copy_input = copy});
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().code == conflux::json::boundary::ErrorCode::duplicate_member);
	}
}

TEST_CASE(
	"json: sorted native streaming emits one complete document",
	"[json][codec][dump]") {
	std::vector<std::map<std::string, std::int64_t>> const value{
		{{"b", 1}, {"a", 2}}
    };
	std::string output;
	auto result = conflux::json::boundary::NativeJsonProvider::write_json(
		value,
		{.sort_object_keys = true},
		[&](std::string_view part) { output += part; });
	REQUIRE(result);
	CHECK(output == R"([{"a":2,"b":1}])");
	CHECK(parse(output).has_value());
}

TEST_CASE(
	"json: ValueBuilder::set<T> encodes via codec",
	"[json][builder][codec]") {
	auto b = value_builder();
	auto ok = b.set<std::int64_t>(42LL);
	REQUIRE(ok.has_value());
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::int64_t>(doc->root());
	REQUIRE(r.has_value());
	CHECK(*r == 42LL);
}

TEST_CASE(
	"json: streaming maps decode custom codec values",
	"[json][codec][reader]") {
	for (auto const mode: {ParseMode::strict, ParseMode::json5}) {
		auto result =
			decode_full<std::map<std::string, Color>>(R"({"primary":"red","secondary":"blue"})", {.mode = mode});
		REQUIRE(result);
		CHECK(result->at("primary") == Color::red);
		CHECK(result->at("secondary") == Color::blue);
	}
}

TEST_CASE(
	"json: encode std::vector<std::int64_t> via set<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	std::vector<std::int64_t> const v{1LL, 2LL, 3LL};
	auto ok = b.set<std::vector<std::int64_t>>(v);
	REQUIRE(ok.has_value());
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::vector<std::int64_t>>(doc->root());
	REQUIRE(r.has_value());
	REQUIRE(r->size() == 3UZ);
	CHECK((*r)[0] == 1LL);
	CHECK((*r)[1] == 2LL);
	CHECK((*r)[2] == 3LL);
}

TEST_CASE(
	"json: encode std::pair<std::string,i64> via set<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	auto ok = b.set<std::pair<std::string, std::int64_t>>({"hello", 7LL});
	REQUIRE(ok.has_value());
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::pair<std::string, std::int64_t>>(doc->root());
	REQUIRE(r.has_value());
	CHECK(r->first == "hello");
	CHECK(r->second == 7LL);
}

TEST_CASE(
	"json: encode std::tuple<bool,i64> via set<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	auto ok = b.set<std::tuple<bool, std::int64_t>>(std::tuple{true, 99LL});
	REQUIRE(ok.has_value());
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::tuple<bool, std::int64_t>>(doc->root());
	REQUIRE(r.has_value());
	CHECK(get<0>(*r) == true);
	CHECK(get<1>(*r) == 99LL);
}

TEST_CASE(
	"json: encode std::map<std::string,i64> via set<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	std::map<std::string, std::int64_t> const m{
		{"a", 1LL},
		{"b", 2LL}
    };
	auto ok = b.set<std::map<std::string, std::int64_t>>(m);
	REQUIRE(ok.has_value());
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::map<std::string, std::int64_t>>(doc->root());
	REQUIRE(r.has_value());
	REQUIRE(r->size() == 2UZ);
	CHECK((*r)["a"] == 1LL);
	CHECK((*r)["b"] == 2LL);
}

TEST_CASE(
	"json: encode Color via ObjectBuilder::insert<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	auto obj_res = b.begin_object();
	REQUIRE(obj_res.has_value());
	auto &obj = *obj_res;
	auto ok = obj.insert<Color>("color", Color::blue);
	REQUIRE(ok.has_value());
	std::move(obj).commit();
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = doc->root().as_object();
	REQUIRE(r.has_value());
	auto m = r->member("color");
	REQUIRE(m.has_value());
	auto s = m->as_string();
	REQUIRE(s.has_value());
	CHECK(*s == "blue");
}

TEST_CASE(
	"json: encode V via ArrayBuilder::append<T>",
	"[json][builder][codec]") {
	auto b = value_builder();
	auto arr_res = b.begin_array();
	REQUIRE(arr_res.has_value());
	auto &arr = *arr_res;
	REQUIRE(arr.append<std::int64_t>(10LL).has_value());
	REQUIRE(arr.append<std::int64_t>(20LL).has_value());
	std::move(arr).commit();
	auto doc = std::move(b).finish();
	REQUIRE(doc.has_value());
	auto r = decode<std::vector<std::int64_t>>(doc->root());
	REQUIRE(r.has_value());
	REQUIRE(r->size() == 2UZ);
	CHECK((*r)[0] == 10LL);
	CHECK((*r)[1] == 20LL);
}

struct RecursiveTree {
	std::vector<RecursiveTree> children;
};
template<>
struct conflux::json::JsonMembers<RecursiveTree> {
	static constexpr auto members() { return std::tuple{json_member("children", &RecursiveTree::children)}; }
};
TEST_CASE(
	"json: typed output bounds recursive member encoding",
	"[json][codec][limits]") {
	RecursiveTree tree;
	auto *leaf = &tree;
	for (std::size_t i = 0; i < 130; ++i) {
		leaf->children.emplace_back();
		leaf = &leaf->children.back();
	}
	auto dumped = dump_direct(tree);
	REQUIRE_FALSE(dumped);
	CHECK(dumped.error().code == JsonIssueCode::nesting_too_deep);
	auto truncated = dump_direct(tree, {.truncate_depth = 2});
	REQUIRE(truncated);
	CHECK(parse(*truncated).has_value());
	ValueBuilder builder;
	auto encoded = builder.set(tree);
	REQUIRE_FALSE(encoded);
	CHECK(encoded.error().code == JsonIssueCode::nesting_too_deep);
	REQUIRE(builder.set_null());
	auto recovered = std::move(builder).finish();
	REQUIRE(recovered);
	CHECK(recovered->root().is_null());
}

TEST_CASE(
	"json: DOM member decoding bounds recursion in builder documents",
	"[json][codec][limits]") {
	ValueBuilder builder;
	auto root = builder.begin_object();
	REQUIRE(root);
	std::vector<ObjectBuilder> objects;
	std::vector<ArrayBuilder> arrays;
	objects.reserve(132);
	arrays.reserve(132);
	objects.push_back(std::move(*root));
	for (std::size_t i = 0; i < 131; ++i) {
		auto children = objects.back().insert_array("children");
		REQUIRE(children);
		arrays.push_back(std::move(*children));
		auto child = arrays.back().append_object();
		REQUIRE(child);
		objects.push_back(std::move(*child));
	}
	auto empty = objects.back().insert_array("children");
	REQUIRE(empty);
	std::move(*empty).commit();
	while (!arrays.empty()) {
		std::move(objects.back()).commit();
		objects.pop_back();
		std::move(arrays.back()).commit();
		arrays.pop_back();
	}
	std::move(objects.back()).commit();
	auto doc = std::move(builder).finish();
	REQUIRE(doc);
	auto decoded = decode<RecursiveTree>(*doc);
	REQUIRE_FALSE(decoded);
	CHECK(decoded.error().code == JsonIssueCode::nesting_too_deep);
	auto shallow = parse(R"({"children":[]})");
	REQUIRE(shallow);
	CHECK(decode<std::optional<RecursiveTree>>(*shallow).has_value());
}
