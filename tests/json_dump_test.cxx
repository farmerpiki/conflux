// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.json;
import conflux.json.native_provider;

using namespace conflux::json;

TEST_CASE(
	"json: dump roundtrip",
	"[json][dump]") {
	auto doc = parse(R"({"k":[1,2,3],"n":null,"b":true})");
	REQUIRE(doc.has_value());
	auto dumped = doc->dump();
	REQUIRE(dumped.has_value());
	auto doc2 = parse(*dumped);
	REQUIRE(doc2.has_value());
	auto o = *doc2->root().as_object();
	CHECK(o.member("n")->is_null());
	CHECK(*o.member("b")->as_bool() == true);
}

TEST_CASE(
	"json: dump std::string escapes control chars",
	"[json][dump]") {
	auto doc = parse(R"("a\tb\nc")");
	REQUIRE(doc.has_value());
	auto d = doc->dump();
	REQUIRE(d.has_value());
	CHECK(d->find("\\t") != std::string::npos);
	CHECK(d->find("\\n") != std::string::npos);
}

TEST_CASE(
	"json: dump pretty",
	"[json][dump]") {
	auto doc = parse(R"({"k":1})");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.pretty = true;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(d->find('\n') != std::string::npos);
}

TEST_CASE(
	"json: dump sort_object_keys produces stable key order",
	"[json][dump][examples]") {
	auto doc = parse(R"({"z":3,"a":1,"m":2})");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.sort_object_keys = true;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(*d == R"({"a":1,"m":2,"z":3})");
}
TEST_CASE(
	"json: NodeRef::dump serializes a subtree",
	"[json][dump]") {
	auto doc = parse(R"({"type":"event","payload":{"name":"example","nested":[1,true,null]}})");
	REQUIRE(doc.has_value());
	auto root = doc->root().as_object();
	REQUIRE(root.has_value());
	auto payload = root->member("payload");
	REQUIRE(payload.has_value());
	auto dumped = payload->dump();
	REQUIRE(dumped.has_value());
	CHECK(*dumped == R"({"name":"example","nested":[1,true,null]})");
	auto reparsed = parse(*dumped);
	REQUIRE(reparsed.has_value());
	auto name = reparsed->root().as_object()->member("name");
	REQUIRE(name.has_value());
	CHECK(*name->as_string() == "example");
}
TEST_CASE(
	"json: NodeRef::dump honors dump options",
	"[json][dump]") {
	auto doc = parse(R"({"payload":{"z":"café","a":1}})");
	REQUIRE(doc.has_value());
	auto payload = doc->root().as_object()->member("payload");
	REQUIRE(payload.has_value());
	JsonDumpOptions opts;
	opts.sort_object_keys = true;
	opts.ascii_only = true;
	auto dumped = payload->dump(opts);
	REQUIRE(dumped.has_value());
	CHECK(*dumped == R"({"a":1,"z":"caf\u00e9"})");
}

TEST_CASE(
	"json: dump ascii_only escapes non-ASCII code points",
	"[json][dump][examples]") {
	auto doc = parse(R"("café")");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.ascii_only = true;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(d->find("\\u") != std::string::npos);
	auto reparsed = parse(*d);
	REQUIRE(reparsed.has_value());
	CHECK(*reparsed->root().as_string() == "café");
}

TEST_CASE(
	"json: dump ascii_only escapes surrogate-pair code point",
	"[json][dump][examples]") {
	auto doc = parse(R"("😀")");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.ascii_only = true;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(d->find("\\ud83d") != std::string::npos);
	auto reparsed = parse(*d);
	REQUIRE(reparsed.has_value());
	CHECK(*reparsed->root().as_string() == "\xF0\x9F\x98\x80");
}

TEST_CASE(
	"json: dump ascii_only escapes high-byte boundaries",
	"[json][dump]") {
	auto doc = parse(R"(["aaaaaaaaaaaaaaaaé","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaé","oké"])");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.ascii_only = true;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(*d == R"(["aaaaaaaaaaaaaaaa\u00e9","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\u00e9","ok\u00e9"])");
}

TEST_CASE(
	"json: dump pretty with custom indent width",
	"[json][dump][examples]") {
	auto doc = parse(R"({"k":1})");
	REQUIRE(doc.has_value());
	JsonDumpOptions opts;
	opts.pretty = true;
	opts.indent = 4;
	auto d = doc->dump(opts);
	REQUIRE(d.has_value());
	CHECK(d->find("    \"k\"") != std::string::npos);
}

TEST_CASE(
	"json: dump bounds recursion in builder documents",
	"[json][dump][limits]") {
	ValueBuilder builder;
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
	auto doc = std::move(builder).finish();
	REQUIRE(doc);
	for (bool pretty: {false, true}) {
		auto dumped = doc->dump({.pretty = pretty});
		REQUIRE_FALSE(dumped);
		CHECK(dumped.error().stage == JsonStage::dump);
		CHECK(dumped.error().code == JsonIssueCode::nesting_too_deep);
		auto subtree = doc->root().dump({.pretty = pretty});
		REQUIRE_FALSE(subtree);
		CHECK(subtree.error().code == JsonIssueCode::nesting_too_deep);
		auto truncated = doc->dump({.pretty = pretty, .truncate_depth = 2});
		REQUIRE(truncated);
		CHECK(parse(*truncated).has_value());
	}
}
