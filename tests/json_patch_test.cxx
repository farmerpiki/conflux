// Plain TU - not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.json;

using namespace conflux::json;

TEST_CASE(
	"json: patch source errors retain both operation pointers",
	"[json][patch]") {
	auto target = parse(R"({"items":[1]})");
	REQUIRE(target);
	for (std::string_view operation: {"move", "copy"}) {
		for (auto const &[from, path]: std::array{
				 std::pair{     "invalid",   "/destination"},
				 std::pair{"/bad~2escape",   "/destination"},
				 std::pair{    "/missing",   "/destination"},
				 std::pair{    "/items/2",               ""},
				 std::pair{    "/items/0", "/missing/child"}
        }) {
			CAPTURE(operation, from, path);
			auto patch = parse_copy(std::format(R"([{{"op":"{}","from":"{}","path":"{}"}}])", operation, from, path));
			REQUIRE(patch);
			auto result = conflux::json::apply_patch(*target, *patch);
			REQUIRE_FALSE(result);
			CHECK(result.error().stage == JsonStage::json_patch);
			CHECK(result.error().operation_index == 0UZ);
			CHECK(result.error().operation == operation);
			CHECK(result.error().pointer == path);
			CHECK(result.error().from_pointer == from);
		}
	}
}

TEST_CASE(
	"json: patch rejects builder inputs beyond the recursive depth ceiling",
	"[json][patch][limits]") {
	constexpr std::size_t kDepthCeiling = 256;
	ValueBuilder builder;
	auto root = builder.begin_array();
	REQUIRE(root);
	std::vector<ArrayBuilder> arrays;
	arrays.reserve(kDepthCeiling + 2);
	arrays.push_back(std::move(*root));
	for (std::size_t i = 0; i <= kDepthCeiling; ++i) {
		auto child = arrays.back().append_array();
		REQUIRE(child);
		arrays.push_back(std::move(*child));
	}
	while (!arrays.empty()) {
		std::move(arrays.back()).commit();
		arrays.pop_back();
	}
	auto target = std::move(builder).finish();
	auto patch = parse("[]");
	REQUIRE(target);
	REQUIRE(patch);
	auto result = conflux::json::apply_patch(*target, *patch);
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().stage == JsonStage::json_patch);
	CHECK(result.error().code == JsonIssueCode::nesting_too_deep);
}

TEST_CASE(
	"json: patch copies cannot grow beyond the recursive depth ceiling",
	"[json][patch][limits]") {
	auto target = parse(R"({"a":null})");
	std::string operations = "[";
	constexpr std::size_t kDepthCeiling = 256;
	constexpr std::string_view kCopyOperation = R"({"op":"copy","from":"","path":"/a"})";
	for (std::size_t i = 0; i < kDepthCeiling; ++i) {
		if (i != 0) {
			operations += ',';
		}
		operations += kCopyOperation;
	}
	operations += ']';
	auto patch = parse_copy(operations);
	REQUIRE(target);
	REQUIRE(patch);
	auto result = conflux::json::apply_patch(*target, *patch);
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().stage == JsonStage::json_patch);
	CHECK(result.error().code == JsonIssueCode::nesting_too_deep);
	CHECK(result.error().operation_index == kDepthCeiling - 1);
	operations.resize(operations.size() - kCopyOperation.size() - 2);
	operations += ']';
	auto within_limit = parse_copy(operations);
	REQUIRE(within_limit);
	CHECK(conflux::json::apply_patch(*target, *within_limit).has_value());
}

TEST_CASE(
	"json: patch tests distinguish numbers without floating rounding",
	"[json][patch]") {
	for (auto const &[left, right]: std::array{
			 std::pair{       "9007199254740992",        "9007199254740993"},
			 std::pair{   "18446744073709551614",    "18446744073709551615"},
			 std::pair{ "0.12345678901234567890",  "0.12345678901234567891"},
			 std::pair{                 "1e-999",                  "2e-999"},
			 std::pair{                "-1e-999",                       "0"},
			 std::pair{                  "1e999",                   "2e999"},
			 std::pair{"1e100000000000000000000", "1e100000000000000000001"}
    }) {
		CAPTURE(left, right);
		auto target = parse(left);
		auto patch = parse_copy(std::format(R"([{{"op":"test","path":"","value":{}}}])", right));
		REQUIRE(target);
		REQUIRE(patch);
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_test_failed);
	}
}

TEST_CASE(
	"json: patch tests compare equivalent decimal spellings exactly",
	"[json][patch]") {
	for (auto const &[left, right]: std::array{
			 std::pair{						"1",                       "1.0"},
			 std::pair{					   "-0",                     "0e999"},
			 std::pair{                      "100",                       "1e2"},
			 std::pair{                   "0.0010",                      "1e-3"},
			 std::pair{                    "-1200",                     "-12e2"},
			 std::pair{                    "1e999",                    "10e998"},
			 std::pair{                   "1e-999",                  "0.1e-998"},
			 std::pair{  "1e100000000000000000000",   "10e99999999999999999999"},
			 std::pair{ "1e-100000000000000000000", "0.1e-99999999999999999999"},
			 std::pair{"10e-100000000000000000000",   "1e-99999999999999999999"},
			 std::pair{  "0e100000000000000000000", "-0e-100000000000000000000"}
    }) {
		CAPTURE(left, right);
		auto target = parse(left);
		auto patch = parse_copy(std::format(R"([{{"op":"test","path":"","value":{}}}])", right));
		REQUIRE(target);
		REQUIRE(patch);
		CHECK(conflux::json::apply_patch(*target, *patch).has_value());
	}
	for (int exponent = -12; exponent <= 12; ++exponent) {
		for (std::size_t zeros = 0; zeros <= 12; ++zeros) {
			for (std::string_view const sign: {"", "-"}) {
				auto target = parse_copy(std::format("{}1e{}", sign, exponent));
				REQUIRE(target);
				for (auto const &equivalent:
					 {std::format("{}1{}e{}", sign, std::string(zeros, '0'), exponent - static_cast<int>(zeros)),
					  std::format(
						  "{}0.{}1e{}",
						  sign,
						  std::string(zeros, '0'),
						  exponent + static_cast<int>(zeros) + 1)}) {
					CAPTURE(exponent, zeros, sign, equivalent);
					auto patch = parse_copy(std::format(R"([{{"op":"test","path":"","value":{}}}])", equivalent));
					REQUIRE(patch);
					CHECK(conflux::json::apply_patch(*target, *patch).has_value());
				}
			}
		}
	}
	auto target = parse(R"({"a":[9007199254740992],"b":1})");
	auto patch = parse(R"([{"op":"test","path":"","value":{"b":1.0,"a":[9007199254740993]}}])");
	REQUIRE(target);
	REQUIRE(patch);
	auto result = conflux::json::apply_patch(*target, *patch);
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().code == JsonIssueCode::patch_test_failed);
}

TEST_CASE(
	"json: patch move to the same root succeeds",
	"[json][patch]") {
	auto patch = parse(R"([{"op":"move","from":"","path":""}])");
	REQUIRE(patch);
	for (std::string_view const input: {"null", "1", "[]", R"({"a":1,"b":2})"}) {
		auto target = parse(input);
		REQUIRE(target);
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE(result);
		CHECK(is_value_equal_exact(result->root(), target->root()));
	}
}

TEST_CASE(
	"json: missing remove policy preserves invalid path errors",
	"[json][patch]") {
	auto target = parse(R"({"array":[1],"scalar":1})");
	REQUIRE(target);
	for (auto const &[path, code]: std::array{
			 std::pair{  "/array/01", JsonIssueCode::patch_array_index_invalid},
			 std::pair{   "/array/-", JsonIssueCode::patch_array_index_invalid},
			 std::pair{  "/array/no", JsonIssueCode::patch_array_index_invalid},
			 std::pair{"/array/01/x", JsonIssueCode::patch_array_index_invalid},
			 std::pair{  "/scalar/x",      JsonIssueCode::patch_parent_missing}
    }) {
		auto patch = parse_copy(std::format(R"([{{"op":"remove","path":"{}"}}])", path));
		REQUIRE(patch);
		auto result = conflux::json::apply_patch(*target, *patch, {.allow_missing_remove = true});
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().code == code);
	}
	for (std::string_view const path: {"/array/2", "/missing/x"}) {
		auto patch = parse_copy(std::format(R"([{{"op":"remove","path":"{}"}}])", path));
		REQUIRE(patch);
		CHECK(conflux::json::apply_patch(*target, *patch, {.allow_missing_remove = true}).has_value());
	}
}

TEST_CASE(
	"json: at_pointer parses and resolves in one call",
	"[json][pointer]") {
	auto doc = parse(R"({"users":[{"name":"Ada"}]})");
	REQUIRE(doc.has_value());

	auto name = doc->root().at_pointer("/users/0/name");
	REQUIRE(name.has_value());
	CHECK(*name->as_string() == "Ada");

	auto bad = doc->root().at_pointer("users/0/name");
	REQUIRE(!bad.has_value());
	CHECK(bad.error().code == JsonIssueCode::invalid_pointer);
}

TEST_CASE(
	"json: merge_patch applies RFC 7396 object changes",
	"[json][merge_patch]") {
	auto target = parse(R"({
		"title": "Goodbye!",
		"author": {"givenName": "John", "familyName": "Doe"},
		"tags": ["example", "sample"],
		"content": "This will be unchanged"
	})");
	auto patch = parse(R"({
		"title": "Hello!",
		"phoneNumber": "+01-123-456-7890",
		"author": {"familyName": null},
		"tags": ["example"]
	})");
	REQUIRE(target.has_value());
	REQUIRE(patch.has_value());

	auto merged = merge_patch(*target, *patch);
	REQUIRE(merged.has_value());

	CHECK(*merged->root().at_pointer("/title")->as_string() == "Hello!");
	CHECK(*merged->root().at_pointer("/content")->as_string() == "This will be unchanged");
	CHECK(*merged->root().at_pointer("/phoneNumber")->as_string() == "+01-123-456-7890");
	CHECK(*merged->root().at_pointer("/author/givenName")->as_string() == "John");
	CHECK_FALSE(merged->root().at_pointer("/author/familyName").has_value());
	auto tags = merged->root().at_pointer("/tags")->as_array();
	REQUIRE(tags.has_value());
	REQUIRE(tags->size() == 1UZ);
	CHECK(*tags->element(0)->as_string() == "example");

	CHECK(*target->root().at_pointer("/author/familyName")->as_string() == "Doe");
}

TEST_CASE(
	"json: merge_patch replaces root with non-object patch",
	"[json][merge_patch]") {
	auto target = parse(R"({"a":1})");
	auto patch = parse(R"([1,2,3])");
	REQUIRE(target.has_value());
	REQUIRE(patch.has_value());

	auto merged = merge_patch(target->root(), patch->root());
	REQUIRE(merged.has_value());
	auto arr = merged->root().as_array();
	REQUIRE(arr.has_value());
	CHECK(arr->size() == 3UZ);
	CHECK(*arr->element(2)->as_i64() == 3);
}

TEST_CASE(
	"json: merge_patch null patch replaces root but deletes object members inside objects",
	"[json][merge_patch]") {
	{
		auto target = parse(R"({"a":1})");
		auto patch = parse("null");
		REQUIRE(target.has_value());
		REQUIRE(patch.has_value());
		auto merged = merge_patch(*target, *patch);
		REQUIRE(merged.has_value());
		CHECK(merged->root().is_null());
	}
	{
		auto target = parse(R"({"a":1,"b":2})");
		auto patch = parse(R"({"a":null})");
		REQUIRE(target.has_value());
		REQUIRE(patch.has_value());
		auto merged = merge_patch(*target, *patch);
		REQUIRE(merged.has_value());
		CHECK_FALSE(merged->root().at_pointer("/a").has_value());
		CHECK(*merged->root().at_pointer("/b")->as_i64() == 2);
	}
}

TEST_CASE(
	"json: merge_patch applies nested null deletion inside new objects",
	"[json][merge_patch]") {
	auto target = parse(R"({})");
	auto patch = parse(R"({
		"profile": {
			"isAdmin": null,
			"prefs": {"dark": null, "lang": "en"},
			"roles": [{"name": null}]
		}
	})");
	REQUIRE(target.has_value());
	REQUIRE(patch.has_value());

	auto merged = merge_patch(*target, *patch);
	REQUIRE(merged.has_value());

	CHECK_FALSE(merged->root().at_pointer("/profile/isAdmin").has_value());
	CHECK_FALSE(merged->root().at_pointer("/profile/prefs/dark").has_value());
	CHECK(*merged->root().at_pointer("/profile/prefs/lang")->as_string() == "en");
	auto array_null = merged->root().at_pointer("/profile/roles/0/name");
	REQUIRE(array_null.has_value());
	CHECK(array_null->is_null());
}

TEST_CASE(
	"json: merge_patch applies object patches against non-object targets as empty objects",
	"[json][merge_patch]") {
	auto target = parse(R"({"profile": 0})");
	auto patch = parse(R"({"profile": {"isAdmin": null, "name": "Ada"}})");
	REQUIRE(target.has_value());
	REQUIRE(patch.has_value());

	auto merged = merge_patch(*target, *patch);
	REQUIRE(merged.has_value());

	CHECK_FALSE(merged->root().at_pointer("/profile/isAdmin").has_value());
	CHECK(*merged->root().at_pointer("/profile/name")->as_string() == "Ada");
}

TEST_CASE(
	"json: apply_patch supports RFC 6902 operations without mutating input",
	"[json][patch]") {
	auto target = parse(R"({"foo":"bar","numbers":[1,2,3],"obj":{"a":1}})");
	auto patch = parse(R"([
		{"op":"add","path":"/baz","value":"qux"},
		{"op":"add","path":"/numbers/-","value":4},
		{"op":"remove","path":"/foo"},
		{"op":"replace","path":"/obj/a","value":2},
		{"op":"copy","from":"/baz","path":"/copied"},
		{"op":"move","from":"/copied","path":"/moved"},
		{"op":"test","path":"/moved","value":"qux"}
	])");
	REQUIRE(target.has_value());
	REQUIRE(patch.has_value());

	auto result = conflux::json::apply_patch(*target, *patch);
	REQUIRE(result.has_value());
	CHECK_FALSE(result->root().at_pointer("/foo").has_value());
	CHECK(*result->root().at_pointer("/baz")->as_string() == "qux");
	CHECK(*result->root().at_pointer("/moved")->as_string() == "qux");
	CHECK(*result->root().at_pointer("/obj/a")->as_i64() == 2);
	auto numbers = result->root().at_pointer("/numbers")->as_array();
	REQUIRE(numbers.has_value());
	CHECK(numbers->size() == 4UZ);
	CHECK(*numbers->element(3)->as_i64() == 4);

	CHECK(*target->root().at_pointer("/foo")->as_string() == "bar");
	CHECK_FALSE(target->root().at_pointer("/baz").has_value());
}

TEST_CASE(
	"json: apply_patch reports stable RFC 6902 error codes",
	"[json][patch]") {
	auto target = parse(R"({"a":{"b":1},"items":[1]})");
	REQUIRE(target.has_value());
	{
		auto patch = parse(R"({"op":"add","path":"/x","value":1})");
		REQUIRE(patch.has_value());
		auto result = conflux::json::validate_patch(patch->root());
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::invalid_patch);
	}
	{
		auto patch = parse(R"([{"path":"/x","value":1}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::validate_patch(patch->root());
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_op_missing);
		CHECK(result.error().operation_index == 0UZ);
	}
	{
		auto patch = parse(R"([{"op":"bogus","path":"/x"}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::validate_patch(patch->root());
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_op_unknown);
	}
	{
		auto patch = parse(R"([{"op":"remove","path":"/items/2"}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_array_index_out_of_range);
		CHECK(result.error().pointer == "/items/2");
	}
	{
		auto patch = parse(R"([{"op":"move","from":"/a","path":"/a/b/c"}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_move_into_child);
	}
	{
		auto patch = parse(R"([{"op":"test","path":"/a/b","value":2}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_test_failed);
		CHECK(*target->root().at_pointer("/a/b")->as_i64() == 1);
	}
}

TEST_CASE(
	"json: apply_patch enforces limits and remove policy",
	"[json][patch]") {
	auto target = parse(R"({"a":1})");
	REQUIRE(target.has_value());
	{
		auto patch = parse(R"([{"op":"remove","path":""}])");
		REQUIRE(patch.has_value());
		auto result = conflux::json::apply_patch(*target, *patch);
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_remove_document_root);
	}
	{
		auto patch = parse(R"([{"op":"remove","path":"/missing"}])");
		REQUIRE(patch.has_value());
		auto result =
			conflux::json::apply_patch(*target, *patch, conflux::json::JsonPatchOptions{.allow_missing_remove = true});
		REQUIRE(result.has_value());
		CHECK(*result->root().at_pointer("/a")->as_i64() == 1);
	}
	{
		auto patch = parse(R"([{"op":"add","path":"/a/b","value":1}])");
		REQUIRE(patch.has_value());
		auto result =
			conflux::json::validate_patch(patch->root(), conflux::json::JsonPatchOptions{.max_pointer_depth = 1});
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_pointer_too_deep);
	}
	{
		auto patch = parse(R"([{"op":"test","path":"/a","value":1},{"op":"test","path":"/a","value":1}])");
		REQUIRE(patch.has_value());
		auto result =
			conflux::json::validate_patch(patch->root(), conflux::json::JsonPatchOptions{.max_operations = 1});
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::patch_too_many_operations);
	}
	{
		auto patch = parse(R"([{"op":"copy","from":"","path":"/copy1"},{"op":"copy","from":"","path":"/copy2"}])");
		REQUIRE(patch.has_value());
		auto result =
			conflux::json::apply_patch(*target, *patch, conflux::json::JsonPatchOptions{.max_result_nodes = 5});
		REQUIRE(!result.has_value());
		CHECK(result.error().code == JsonIssueCode::output_too_large);
	}
}

TEST_CASE(
	"json: merge patch bounds recursion in builder documents",
	"[json][patch][limits]") {
	auto scalar = parse("null");
	auto empty = parse("{}");
	REQUIRE(scalar);
	REQUIRE(empty);
	for (bool object: {false, true}) {
		ValueBuilder builder;
		if (object) {
			auto root = builder.begin_object();
			REQUIRE(root);
			std::vector<ObjectBuilder> objects;
			objects.reserve(258);
			objects.push_back(std::move(*root));
			for (std::size_t i = 0; i < 257; ++i) {
				auto child = objects.back().insert_object("child");
				REQUIRE(child);
				objects.push_back(std::move(*child));
			}
			while (!objects.empty()) {
				std::move(objects.back()).commit();
				objects.pop_back();
			}
		} else {
			auto root = builder.begin_array();
			REQUIRE(root);
			std::vector<ArrayBuilder> arrays;
			arrays.reserve(258);
			arrays.push_back(std::move(*root));
			for (std::size_t i = 0; i < 257; ++i) {
				auto child = arrays.back().append_array();
				REQUIRE(child);
				arrays.push_back(std::move(*child));
			}
			while (!arrays.empty()) {
				std::move(arrays.back()).commit();
				arrays.pop_back();
			}
		}
		auto deep = std::move(builder).finish();
		REQUIRE(deep);
		auto patched = merge_patch(*scalar, *deep);
		REQUIRE_FALSE(patched);
		CHECK(patched.error().code == JsonIssueCode::nesting_too_deep);
		if (object) {
			auto copied = merge_patch(*deep, *empty);
			REQUIRE_FALSE(copied);
			CHECK(copied.error().code == JsonIssueCode::nesting_too_deep);
		}
	}
}
