#include <catch2/catch_test_macros.hpp>

import std;
import conflux.types;
import conflux.json;
import conflux.json.native_provider;

namespace cj = conflux::json;
namespace jb = conflux::json::boundary;

struct OwningTree {
	std::int64_t value{};
	std::vector<OwningTree> children;
};

template<>
struct cj::JsonMembers<OwningTree> {
	static constexpr auto members() {
		return std::tuple{
			cj::json_member("value", &OwningTree::value),
			cj::json_member("children", &OwningTree::children)};
	}
};

struct BorrowingTree {
	std::string_view value;
	std::vector<BorrowingTree> children;
};

template<>
struct cj::JsonMembers<BorrowingTree> {
	static constexpr auto members() {
		return std::tuple{
			cj::json_member("children", &BorrowingTree::children),
			cj::json_member("value", &BorrowingTree::value)};
	}
};

TEST_CASE(
	"json boundary: borrowed view detection handles recursive member types",
	"[json][boundary]") {
	for (bool const copy: {false, true}) {
		auto owning = jb::decode_with<jb::NativeJsonProvider, OwningTree>(
			R"({"value":1,"children":[{"value":2,"children":[]}]})",
			{.copy_input = copy});
		REQUIRE(owning);
		CHECK(owning->value == 1);
		REQUIRE(owning->children.size() == 1);
		CHECK(owning->children[0].value == 2);
		auto borrowing = jb::decode_with<jb::NativeJsonProvider, BorrowingTree>(
			R"({"value":"one","children":[]})",
			{.copy_input = copy});
		REQUIRE_FALSE(borrowing.has_value());
		CHECK(borrowing.error().code == jb::ErrorCode::invalid_value);
	}
}

TEST_CASE(
	"json boundary: provider rejects borrowed views nested in every supported container",
	"[json][boundary]") {
	for (bool const copy: {false, true}) {
		auto check = [&]<class T>(std::string_view input) {
			auto result = jb::decode_with<jb::NativeJsonProvider, T>(input, {.copy_input = copy});
			REQUIRE_FALSE(result.has_value());
			CHECK(result.error().code == jb::ErrorCode::invalid_value);
		};
		check.operator ()<std::map<std::string, std::string_view>>(R"({"key":"value"})");
		check.operator ()<std::unordered_map<std::string, std::string_view>>(R"({"key":"value"})");
		check.operator ()<std::pair<std::int64_t, std::string_view>>(R"([1,"value"])");
		check.operator ()<std::tuple<std::int64_t, std::vector<std::string_view>>>(R"([1,["value"]])");
		check.operator ()<std::vector<std::map<std::string, std::optional<std::string_view>>>>(R"([{"key":"value"}])");
	}
}

TEST_CASE(
	"json boundary: native provider dumps documents without HTTP depending on Document directly",
	"[json][boundary]") {
	static_assert(jb::JsonDocumentProvider<jb::NativeJsonProvider>);
	static_assert(jb::JsonDumpProvider<jb::NativeJsonProvider, cj::Document>);
	static_assert(jb::JsonDecodeProvider<jb::NativeJsonProvider, std::int64_t>);

	auto doc = cj::parse_copy(std::string_view{R"({"ok":true,"n":42})"});
	REQUIRE(doc.has_value());

	auto body = jb::dump_with<jb::NativeJsonProvider>(*doc);
	REQUIRE(body.has_value());
	CHECK(*body == R"({"ok":true,"n":42})");
}

TEST_CASE(
	"json boundary: native provider decodes through provider-neutral errors",
	"[json][boundary]") {
	auto value = jb::decode_with<jb::NativeJsonProvider, std::int64_t>("42", {.copy_input = false});
	REQUIRE(value.has_value());
	CHECK(*value == 42);

	auto failed = jb::decode_with<jb::NativeJsonProvider, std::int64_t>(R"("not an int")");
	REQUIRE_FALSE(failed.has_value());
	CHECK(failed.error().stage == jb::ErrorStage::lookup);
	CHECK(failed.error().code == jb::ErrorCode::wrong_kind);
}

TEST_CASE(
	"json boundary: native provider can encode codec-backed values",
	"[json][boundary]") {
	auto body = jb::dump_native<std::int64_t>(42);
	REQUIRE(body.has_value());
	CHECK(*body == "42");
}
