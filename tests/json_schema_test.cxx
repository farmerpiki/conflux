// Plain TU - not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.json;

using namespace conflux::json;

struct Point {
	std::int64_t x{};
	std::int64_t y{};
};

template<>
struct conflux::json::JsonMembers<Point> {
	static constexpr auto members() {
		return std::tuple{
			conflux::json::json_member("x", &Point::x),
			conflux::json::json_member("y", &Point::y),
		};
	}
	static constexpr std::string_view type_name() { return "Point"; }
};

struct Config {
	std::int64_t required_field{};
	std::optional<std::int64_t> optional_field{};
};

struct DuplicateMetadata {
	int first{};
	int second{};
};

struct NumericMetadata {
	long long integer{};
	long double floating{};
	std::optional<std::optional<int>> wrapped{};
};

template<>
struct conflux::json::JsonMembers<NumericMetadata> {
	static constexpr auto members() {
		return std::tuple{
			json_member("integer", &NumericMetadata::integer),
			json_member("floating", &NumericMetadata::floating),
			json_member("wrapped", &NumericMetadata::wrapped)};
	}
};

TEST_CASE(
	"json: schema generation recognizes all supported numeric types",
	"[json][schema]") {
	auto schema = schema_for<NumericMetadata>();
	REQUIRE(schema);
	auto properties = schema->root().as_object()->find_member("properties")->as_object();
	REQUIRE(properties);
	CHECK(*properties->find_member("integer")->as_object()->find_member("type")->as_string() == "integer");
	CHECK(*properties->find_member("floating")->as_object()->find_member("type")->as_string() == "number");
	CHECK(*properties->find_member("wrapped")->as_object()->find_member("type")->as_string() == "integer");
	auto document = parse(R"({"integer":1,"floating":"invalid"})");
	REQUIRE(document);
	CHECK_FALSE(validate(document->root(), schema->root()).has_value());
	auto wrapped_document = parse(R"({"integer":1,"floating":1.5,"wrapped":"invalid"})");
	REQUIRE(wrapped_document);
	CHECK_FALSE(validate(wrapped_document->root(), schema->root()).has_value());
}

template<>
struct conflux::json::JsonMembers<DuplicateMetadata> {
	static constexpr auto members() {
		return std::tuple{
			json_member("same", &DuplicateMetadata::first),
			json_member("same", &DuplicateMetadata::second)};
	}
};

TEST_CASE(
	"json: schema generation reports duplicate member metadata",
	"[json][schema]") {
	auto schema = schema_for<DuplicateMetadata>();
	REQUIRE_FALSE(schema.has_value());
	CHECK(schema.error().code == JsonIssueCode::duplicate_member);
}

TEST_CASE(
	"json: generated integer schema rejects non-integer number forms",
	"[json][schema]") {
	auto schema = schema_for<Point>();
	REQUIRE(schema);
	for (auto const value: {"1.5", "1.0", "1e0"}) {
		auto document = parse_copy(std::format(R"({{"x":{},"y":2}})", value));
		REQUIRE(document);
		auto result = validate(document->root(), schema->root());
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().code == JsonIssueCode::wrong_kind);
		CHECK(result.error().member_name == "x");
	}
}

template<>
struct conflux::json::JsonMembers<Config> {
	static constexpr auto members() {
		return std::tuple{
			conflux::json::json_member("required_field", &Config::required_field),
			conflux::json::json_member("optional_field", &Config::optional_field),
		};
	}
	static constexpr std::string_view type_name() { return "Config"; }
};

TEST_CASE(
	"phase8.3: schema_for generates correct schema for Point",
	"[phase8.3]") {
	auto doc_r = schema_for<Point>();
	REQUIRE(doc_r.has_value());
	auto root = *doc_r->root().as_object();
	CHECK(*root.find_member("type")->as_string() == "object");

	auto props = *root.find_member("properties")->as_object();
	auto x_obj = *props.find_member("x")->as_object();
	CHECK(*x_obj.find_member("type")->as_string() == "integer");
	auto y_obj = *props.find_member("y")->as_object();
	CHECK(*y_obj.find_member("type")->as_string() == "integer");

	auto req = *root.find_member("required")->as_array();
	CHECK(req.size() == 2);
	CHECK(*req.element(0)->as_string() == "x");
	CHECK(*req.element(1)->as_string() == "y");
}
TEST_CASE(
	"phase8.3: schema_for with optional field",
	"[phase8.3]") {
	auto doc_r = schema_for<Config>();
	REQUIRE(doc_r.has_value());
	auto root = *doc_r->root().as_object();

	auto props = *root.find_member("properties")->as_object();
	auto rf_obj = *props.find_member("required_field")->as_object();
	CHECK(*rf_obj.find_member("type")->as_string() == "integer");
	auto of_obj = *props.find_member("optional_field")->as_object();
	CHECK(*of_obj.find_member("type")->as_string() == "integer");

	auto req = *root.find_member("required")->as_array();
	CHECK(req.size() == 1);
	CHECK(*req.element(0)->as_string() == "required_field");
}
TEST_CASE(
	"phase8.3: validate passes valid object",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"({"x": 1, "y": 2})");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	CHECK(result.has_value());
}
TEST_CASE(
	"phase8.3: validate detects wrong type",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"([1, 2])");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	REQUIRE(!result.has_value());
	CHECK(result.error().code == JsonIssueCode::wrong_kind);
}
TEST_CASE(
	"phase8.3: validate detects missing required member",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"({"x": 1})");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	REQUIRE(!result.has_value());
	CHECK(result.error().code == JsonIssueCode::missing_member);
	CHECK(result.error().member_name == "y");
}
TEST_CASE(
	"phase8.3: validate allows missing optional field",
	"[phase8.3]") {
	auto schema_r = schema_for<Config>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"({"required_field": 42})");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	CHECK(result.has_value());
}

TEST_CASE(
	"json: generated optional property schema accepts explicit null",
	"[json][schema]") {
	auto schema = schema_for<Config>();
	REQUIRE(schema);
	auto document = parse(R"({"required_field":42,"optional_field":null})");
	REQUIRE(document);
	CHECK(validate(document->root(), schema->root()).has_value());
	CHECK(decode_full<Config>(R"({"required_field":42,"optional_field":null})").has_value());
}
TEST_CASE(
	"phase8.3: validate detects field type mismatch",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"({"x": "bad", "y": 2})");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	REQUIRE(!result.has_value());
	CHECK(result.error().code == JsonIssueCode::wrong_kind);
	CHECK(result.error().member_name == "x");
}

TEST_CASE(
	"phase8.3: validate rejects null for non-null root",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse("null");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().code == JsonIssueCode::wrong_kind);
}

TEST_CASE(
	"phase8.3: validate rejects null for non-null required field",
	"[phase8.3]") {
	auto schema_r = schema_for<Point>();
	REQUIRE(schema_r.has_value());
	auto doc_r = parse(R"({"x": null, "y": 2})");
	REQUIRE(doc_r.has_value());
	auto result = validate(doc_r->root(), schema_r->root());
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().code == JsonIssueCode::wrong_kind);
	CHECK(result.error().member_name == "x");
}
