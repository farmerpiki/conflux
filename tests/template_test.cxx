// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import conflux.types;
import conflux.templates;
import conflux.json;

namespace templates = conflux::templates;
using namespace templates;

TEST_CASE(
	"template: tag delimiters respect quotes and nested values",
	"[template][review-regression]") {
	auto env = Environment{"/nonexistent"};
	CHECK(env.render_string("{{ '}}' }}{% set token = '%}' %}{{ token }}", "{}") == "}}%}");
	CHECK(env.render_string("{{ {'a':1}}}", "{}") == R"({"a":1})");
	CHECK(env.render_string(R"({{ ('ends\\' ~ 'x') }})", "{}") == R"(ends\\x)");
}

TEST_CASE(
	"template: large finite floating values render completely",
	"[template][review-regression]") {
	auto env = Environment{"/nonexistent"};
	auto output = env.render_string("{{ huge }}", R"({"huge":1.7976931348623157e308})");
	CHECK(output.size() == 309);
	CHECK(output.starts_with("17976931348623157"));
	CHECK(env.render_string("{{ huge }}", R"({"huge":-1.7976931348623157e308})") == "-" + output);
}

TEST_CASE(
	"template: active macro survives replacement of its binding",
	"[template][review-regression]") {
	auto env = Environment{"/nonexistent"};
	CHECK(
		env.render_string(
			"{% macro f() %}before{% macro f() %}replacement{% endmacro %}after{% endmacro %}{{ f() }}|{{ f() }}",
			"{}")
		== "beforeafter|replacement");
}

TEST_CASE(
	"template: min filter selects an element",
	"[template][review-regression]") {
	auto env = Environment{"/nonexistent"};
	CHECK(env.render_string("{{ values | min }}", R"({"values":[3,1,2]})") == "1");
	CHECK(env.render_string("{{ values | min }}", R"({"values":["z","a","m"]})") == "a");
	CHECK(env.render_string("{{ values | min }}", R"({"values":[]})").empty());
}
static Environment make_env() {
	return Environment{"/nonexistent"};
}

TEST_CASE(
	"template: macro arguments use the caller scope before binding",
	"[template][fresh-review]") {
	auto env = make_env();
	auto const context = R"({"a":"original"})";
	auto const macro = std::string{"{% macro pair(a,b=a) %}{{a}}:{{b}}{% endmacro %}"};
	CHECK(env.render_string(macro + "{{ pair('replacement', a) }}|{{a}}", context) == "replacement:original|original");
	CHECK(
		env.render_string(macro + "{{ pair(a='replacement', b=a) }}|{{a}}", context)
		== "replacement:original|original");
	CHECK(
		env.render_string(macro + "{{ pair(a = 'replacement', b = a) }}|{{a}}", context)
		== "replacement:original|original");
	CHECK(env.render_string(macro + "{{ pair('replacement') }}", context) == "replacement:replacement");
}

TEST_CASE(
	"template: filters apply to macro results",
	"[template][fresh-review]") {
	auto env = make_env();
	auto const macro = std::string{"{% macro greeting(name='hello') %}{{name}}{% endmacro %}"};
	CHECK(env.render_string(macro + "{{ greeting() | upper }}", "{}") == "HELLO");
	CHECK(env.render_string(macro + "{{ greeting('hello') | upper | replace('H', 'Y') }}", "{}") == "YELLO");
	CHECK(env.render_string(macro + "{{ greeting() | length }}", "{}") == "5");
}

TEST_CASE(
	"template: ordered comparisons preserve scalar types and numeric precision",
	"[template][fresh-review]") {
	auto env = make_env();
	CHECK(
		env.render_string(
			"{{ 'apple' < 'banana' }}|{{ 'apple' >= 'banana' }}|{{ 'apple' <= 'apple' }}|{{ 'banana' > 'apple' }}",
			"{}")
		== "True|False|True|True");
	auto const context =
		R"({"a":9007199254740993,"b":9007199254740992,"f":9007199254740992.0,"u":18446744073709551615,"s":9223372036854775807,"topu":18446744073709551616.0,"tops":9223372036854775808.0,"lo":-9223372036854775808,"lof":-9223372036854775808.0,"zero":0,"neg":-0.5})";
	CHECK(
		env.render_string(
			"{{ a > b }}|{{ a > f }}|{{ f < a }}|{{ u < topu }}|{{ s < tops }}|{{ u > lo }}|{{ zero > neg }}|{{ lo <= "
			"lof }}|{{ f >= b }}",
			context)
		== "True|True|True|True|True|True|True|True|True");
	CHECK(env.render_string("{{ false < true }}|{{ none >= none }}", "{}") == "True|True");
	CHECK_THROWS_AS(env.render_string("{{ 'apple' < 1 }}", "{}"), std::runtime_error);
	CHECK_THROWS_AS(env.render_string("{{ missing < 1 }}", "{}"), std::runtime_error);
	CHECK_THROWS_AS(env.render_string("{{ values >= values }}", R"({"values":[1]})"), std::runtime_error);
}

TEST_CASE(
	"template: sort and min compare values without JSON lexical ordering",
	"[template][fresh-review]") {
	auto env = make_env();
	auto const context = R"({"values":[10,2,-3,-1.5]})";
	CHECK(env.render_string("{{ values | min }}", context) == "-3");
	CHECK(env.render_string("{{ values | sort | join(',') }}", context) == "-3,-1.5,2,10");
	CHECK(env.render_string("{{ values | min }}", R"({"values":[2,10]})") == "2");
	CHECK(
		env.render_string(
			"{{ values | sort | join(',') }}",
			R"({"values":[9007199254740993,9007199254740992.0,18446744073709551615]})")
		== "9007199254740992,9007199254740993,18446744073709551615");
	CHECK(env.render_string("{{ values | sort | join(',') }}", R"({"values":[" ","\n"]})") == "\n, ");
	CHECK_THROWS_AS(env.render_string("{{ values | min }}", R"({"values":[1,"2"]})"), std::runtime_error);
	CHECK_THROWS_AS(env.render_string("{{ values | sort }}", R"({"values":[1,"2"]})"), std::runtime_error);
	TmplValue nonfinite{TmplValue::Object{}};
	nonfinite.set(
		"values",
		TmplValue{
			TmplValue::Array{TmplValue{std::numeric_limits<double>::quiet_NaN()}, TmplValue{std::int64_t{1}}}
    });
	CHECK_THROWS_AS(env.render_string("{{ values | sort }}", nonfinite), std::runtime_error);
}
// ---------------------------------------------------------------------------
// Basic rendering
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: plain text passthrough",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("hello world", "{}") == "hello world");
}
TEST_CASE(
	"template: expression substitution",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("Hello, {{ name }}!", R"({"name":"Alice"})") == "Hello, Alice!");
}
TEST_CASE(
	"template: nested object access",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ user.name }}", R"({"user":{"name":"Bob"}})") == "Bob");
}
TEST_CASE(
	"template: integer expression",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ count }}", R"({"count":42})") == "42");
}
TEST_CASE(
	"template: numeric expression formatting",
	"[template]") {
	auto env = make_env();
	auto const context = R"({"i":-42,"u":9223372036854775808,"f":3.140000,"whole":2.000000})";
	CHECK(env.render_string("{{ i }} {{ u }} {{ f }} {{ whole }}", context) == "-42 9223372036854775808 3.14 2");
	CHECK(env.render_string("{{ 1e3 }}", context) == "1000");
}
TEST_CASE(
	"template: value dump emits valid escaped JSON strings and keys",
	"[template]") {
	TmplValue value{TmplValue::Object{}};
	value.set("a\nb", TmplValue{std::string{"x\b\f\x01\"\\y"}});

	CHECK(value.dump() == "{\"a\\nb\":\"x\\b\\f\\u0001\\\"\\\\y\"}");
}
// ---------------------------------------------------------------------------
// If / elif / else
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: if true branch",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% if ok %}yes{% endif %}", R"({"ok":true})");
	CHECK(result == "yes");
}
TEST_CASE(
	"template: if false skips body",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% if ok %}yes{% endif %}", R"({"ok":false})");
	CHECK(result.empty());
}
TEST_CASE(
	"template: if else",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% if ok %}yes{% else %}no{% endif %}", R"({"ok":false})");
	CHECK(result == "no");
}
TEST_CASE(
	"template: elif branch",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% if a %}A{% elif b %}B{% else %}C{% endif %}", R"({"a":false,"b":true})");
	CHECK(result == "B");
}
// ---------------------------------------------------------------------------
// For loops
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: for loop over A",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for x in items %}{{ x }},{% endfor %}", R"({"items":[1,2,3]})");
	CHECK(result == "1,2,3,");
}
TEST_CASE(
	"template: for loop over empty A",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for x in items %}{{ x }}{% endfor %}", R"({"items":[]})");
	CHECK(result.empty());
}
TEST_CASE(
	"template: for loop over object fields",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for k, v in obj.items() %}{{ k }}={{ v }};{% endfor %}", R"({"obj":{"a":1}})");
	CHECK(result == "a=1;");
}
TEST_CASE(
	"template: loop.first is true only for first iteration",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{% for x in items %}{% if loop.first %}[{% endif %}{{ x }}{% endfor %}",
		R"({"items":["a","b","c"]})");
	CHECK(result == "[abc");
}
TEST_CASE(
	"template: loop.last is true only for last iteration",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{% for x in items %}{{ x }}{% if loop.last %}]{% endif %}{% endfor %}",
		R"({"items":["a","b","c"]})");
	CHECK(result == "abc]");
}
TEST_CASE(
	"template: loop.index is 1-based",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for x in items %}{{ loop.index }}{% endfor %}", R"({"items":["a","b","c"]})");
	CHECK(result == "123");
}
TEST_CASE(
	"template: loop.index0 is 0-based",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for x in items %}{{ loop.index0 }}{% endfor %}", R"({"items":["a","b","c"]})");
	CHECK(result == "012");
}
TEST_CASE(
	"template: loop.length reports A size",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% for x in items %}{{ loop.length }}{% endfor %}", R"({"items":[1,2,3]})");
	CHECK(result == "333");
}
TEST_CASE(
	"template: nested for loop restores outer loop variable",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{% for i in outer %}{% for j in inner %}{{ loop.index0 }}{% endfor %}|{{ loop.index0 }}{% endfor %}",
		R"({"outer":["a","b"],"inner":["x","y"]})");
	// inner loop: index0 goes 0,1 → "01"
	// after inner, outer loop.index0 should be 0 then 1
	CHECK(result == "01|001|1");
}
// ---------------------------------------------------------------------------
// Set
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: set variable",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% set x = 'hello' %}{{ x }}", "{}");
	CHECK(result == "hello");
}
// ---------------------------------------------------------------------------
// Comments
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: comment stripped",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("before{# comment #}after", "{}");
	CHECK(result == "beforeafter");
}
// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: upper filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ name | upper }}", R"({"name":"alice"})") == "ALICE");
}
TEST_CASE(
	"template: lower filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ name | lower }}", R"({"name":"ALICE"})") == "alice");
}
TEST_CASE(
	"template: length filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ items | length }}", R"({"items":[1,2,3]})") == "3");
}
TEST_CASE(
	"template: default filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ missing | default('fallback') }}", "{}") == "fallback");
}
TEST_CASE(
	"template: int filter rejects partial and out-of-range conversions",
	"[template]") {
	auto env = make_env();
	TmplValue context{TmplValue::Object{}};
	context.set("partial", TmplValue{std::string{"12junk"}});
	context.set("huge", TmplValue{std::string{"9223372036854775808"}});
	context.set("infinite", TmplValue{std::numeric_limits<double>::infinity()});

	CHECK(env.render_string("{{ partial | int }} {{ huge | int }} {{ infinite | int }}", context) == "0 0 0");
}
// ---------------------------------------------------------------------------
// Missing key and undefined
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: missing key renders empty",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{{ missing }}", "{}");
	CHECK(result.empty());
}
// ---------------------------------------------------------------------------
// Macros
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: macro definition and call",
	"[template]") {
	auto env = make_env();
	auto result =
		env.render_string("{% macro greet(name) %}Hello, {{ name }}!{% endmacro %}{{ greet('World') }}", "{}");
	CHECK(result == "Hello, World!");
}
TEST_CASE(
	"template: macro with default parameter",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% macro greet(name='Guest') %}Hi, {{ name }}{% endmacro %}{{ greet() }}", "{}");
	CHECK(result == "Hi, Guest");
}
TEST_CASE(
	"template: macro keyword args and default filters",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{% macro badge(label='new'|upper, cls='tag') %}"
		"<{{ cls }}>{{ label }}</{{ cls }}>"
		"{% endmacro %}{{ badge(cls='pill') }}",
		"{}");
	CHECK(result == "<pill>NEW</pill>");
}
TEST_CASE(
	"template: compiled expression tree covers operators paths and filter args",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{{ missing | default(prefix ~ user.name|lower) }}:"
		"{{ items[1].title() }}:"
		"{{ user.name[1:4] }}:"
		"{% if user.active and 2 in nums %}yes{% endif %}",
		R"({"prefix":"hi-","user":{"name":"ALICE","active":true},"items":["zero","two"],"nums":[1,2,3]})");
	CHECK(result == "hi-alice:Two:LIC:yes");
}
// ---------------------------------------------------------------------------
// Expressions: arithmetic and comparisons
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: if with equality comparison",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string("{% if x == 5 %}five{% endif %}", R"({"x":5})");
	CHECK(result == "five");
}
TEST_CASE(
	"template: nested for with outer context",
	"[template]") {
	auto env = make_env();
	auto result = env.render_string(
		"{% for item in list %}{{ prefix }}{{ item }};{% endfor %}",
		R"({"prefix":"x","list":["a","b"]})");
	CHECK(result == "xa;xb;");
}
// ---------------------------------------------------------------------------
// Filters: join, replace, capitalize
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: join filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ items | join(', ') }}", R"({"items":["a","b","c"]})") == "a, b, c");
}
TEST_CASE(
	"template: replace filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ s | replace('o', '0') }}", R"({"s":"foo"})") == "f00");
}
TEST_CASE(
	"template: capitalize filter",
	"[template]") {
	auto env = make_env();
	CHECK(env.render_string("{{ s | capitalize }}", R"({"s":"hello world"})") == "Hello world");
}
// ---------------------------------------------------------------------------
// Error cases
// ---------------------------------------------------------------------------

TEST_CASE(
	"template: render unknown named template throws",
	"[template]") {
	auto env = make_env();
	CHECK_THROWS_AS(env.render("no_such.html", "{}"), std::runtime_error);
}
// ---------------------------------------------------------------------------
// Template file loading: extends / block / include
// ---------------------------------------------------------------------------

namespace {

struct TmplDir {
	char path[64]{};
	TmplDir() {
		std::snprintf(path, sizeof(path), "/tmp/conflux_tmpl_XXXXXX");
		REQUIRE(::mkdtemp(path) != nullptr);
	}
	~TmplDir() { ::rmdir(path); }
	void write(
		std::string_view name,
		std::string_view content) const {
		auto full = std::string{path} + "/" + std::string{name};
		int const fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		REQUIRE(fd >= 0);
		[[maybe_unused]] auto n = ::write(fd, content.data(), content.size());
		::close(fd);
	}
	void rm(
		std::string_view name) const {
		auto full = std::string{path} + "/" + std::string{name};
		::unlink(full.c_str());
	}
	[[nodiscard]] Environment make() const { return Environment{std::string{path}}; }
};

} // namespace
TEST_CASE(
	"template: include inlines another template",
	"[template]") {
	TmplDir dir;
	dir.write("part.html", "world");
	dir.write("main.html", "hello {% include 'part.html' %}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("main.html", "{}") == "hello world");

	dir.rm("part.html");
	dir.rm("main.html");
}
TEST_CASE(
	"template: extends with block override",
	"[template]") {
	TmplDir dir;
	dir.write("base.html", "<html>{% block title %}Default{% endblock %}</html>");
	dir.write("child.html", "{% extends 'base.html' %}{% block title %}Custom{% endblock %}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("child.html", "{}") == "<html>Custom</html>");

	dir.rm("base.html");
	dir.rm("child.html");
}
TEST_CASE(
	"template: extends uses base block when child does not override",
	"[template]") {
	TmplDir dir;
	dir.write("base.html", "[{% block body %}fallback{% endblock %}]");
	dir.write("child.html", "{% extends 'base.html' %}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("child.html", "{}") == "[fallback]");

	dir.rm("base.html");
	dir.rm("child.html");
}
TEST_CASE(
	"template: include with context variables",
	"[template]") {
	TmplDir dir;
	dir.write("greet.html", "Hello, {{ name }}!");
	dir.write("main.html", "{% include 'greet.html' %}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("main.html", R"({"name":"Alice"})") == "Hello, Alice!");

	dir.rm("greet.html");
	dir.rm("main.html");
}
TEST_CASE(
	"template: html expressions escape by default",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "{{ value }}|{{ value | escape }}|{{ value | raw }}");
	dir.write("main.txt", "{{ value }}");

	auto env = dir.make();
	env.load_all();
	auto const context = R"({"value":"<script>&\"'"})";
	CHECK(
		env.render("main.html", context)
		== "&lt;script&gt;&amp;&quot;&#39;|&lt;script&gt;&amp;&quot;&#39;|<script>&\"'");
	CHECK(env.render("main.txt", context) == "<script>&\"'");

	dir.rm("main.html");
	dir.rm("main.txt");
}

TEST_CASE(
	"template: HTML filter chains preserve final value escaping",
	"[template][fresh-review]") {
	TmplDir dir;
	dir.write(
		"main.html",
		"{{ missing | escape | default(payload) }}|{{ 'x' | escape | replace('x', payload) }}|{{ payload | escape | "
		"escape }}|{{ payload | escape | default(other) }}|{{ missing | escape | default(payload | escape) }}|{{ "
		"missing | raw | default(payload) }}|{{ missing | escape | default(payload) | raw }}|{{ payload | escape | "
		"replace(payload, 'ok') }}");
	auto env = dir.make();
	env.load_all();
	auto const context = R"({"payload":"<b>&\"'","other":"unused"})";
	auto const escaped = std::string{"&lt;b&gt;&amp;&quot;&#39;"};
	CHECK(
		env.render("main.html", context)
		== escaped + "|" + escaped + "|" + escaped + "|" + escaped + "|" + escaped + "|" + escaped + "|<b>&\"'|ok");
	dir.rm("main.html");
}

TEST_CASE(
	"template: filtered HTML macros retain escaped body and caller filter arguments",
	"[template][fresh-review]") {
	TmplDir dir;
	dir.write(
		"main.html",
		"{% macro mark(payload) %}<b>{{payload}}</b>{% endmacro %}{{ mark('x') | replace('x', payload) }}|{{ "
		"mark(payload) | escape }}");
	auto env = dir.make();
	env.load_all();
	CHECK(env.render("main.html", R"({"payload":"<i>"})") == "<b>&lt;i&gt;</b>|<b>&lt;i&gt;</b>");
	dir.rm("main.html");
}
TEST_CASE(
	"template: missing include fails checked load before publication",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "{% include 'missing.html' %}");

	auto env = dir.make();
	auto report = env.blocking_load_all_checked();
	REQUIRE_FALSE(report);
	REQUIRE_FALSE(report.error().diagnostics.empty());
	CHECK(report.error().diagnostics.front().phase == TemplateDiagnosticPhase::link);
	CHECK(report.error().diagnostics.front().code == "include_not_found");
	CHECK_THROWS_AS(env.render("main.html", "{}"), std::runtime_error);

	dir.rm("main.html");
}
TEST_CASE(
	"template: deeply nested include cycle reports link diagnostic",
	"[template]") {
	TmplDir dir;
	static constexpr std::size_t kTemplates = 32;
	static constexpr std::size_t kDepth = 32;
	std::vector<std::string> names;
	names.reserve(kTemplates);
	for (std::size_t i = 0; i < kTemplates; ++i) {
		names.push_back(std::format("t{}.html", i));
	}
	for (std::size_t i = 0; i < kTemplates; ++i) {
		std::string content;
		for (std::size_t depth = 0; depth < kDepth; ++depth) {
			content += "{% if ok %}";
		}
		content += std::format("{{% include '{}' %}}", names[(i + 1U) % kTemplates]);
		for (std::size_t depth = 0; depth < kDepth; ++depth) {
			content += "{% endif %}";
		}
		dir.write(names[i], content);
	}

	auto env = dir.make();
	auto report = env.blocking_load_all_checked();
	REQUIRE_FALSE(report);
	REQUIRE_FALSE(report.error().diagnostics.empty());
	CHECK(report.error().diagnostics.front().phase == TemplateDiagnosticPhase::link);
	CHECK(report.error().diagnostics.front().code == "dependency_cycle");

	for (auto const &name: names) {
		dir.rm(name);
	}
}
TEST_CASE(
	"template: failed reload keeps old cache",
	"[template]") {
	TmplDir dir;
	dir.write("part.html", "world");
	dir.write("main.html", "hello {% include 'part.html' %}");

	auto env = dir.make();
	env.blocking_load_all();
	CHECK(env.render("main.html", "{}") == "hello world");

	dir.rm("part.html");
	auto report = env.blocking_reload_all_checked();
	REQUIRE_FALSE(report);
	CHECK(report.error().diagnostics.front().code == "include_not_found");
	CHECK(env.render("main.html", "{}") == "hello world");

	dir.rm("main.html");
}
TEST_CASE(
	"template: successful reload publishes new cache",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	CHECK(env.render("main.html", "{}") == "old");

	dir.write("main.html", "new");
	auto report = env.blocking_reload_all_checked();
	REQUIRE(report);
	CHECK(env.render("main.html", "{}") == "new");

	dir.rm("main.html");
}
TEST_CASE(
	"template: parse failure reload keeps old cache",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	dir.write("main.html", "{% if ok %}broken");

	auto report = env.blocking_reload_all_checked();
	REQUIRE_FALSE(report);
	CHECK(report.error().diagnostics.front().code == "parse_failed");
	CHECK(env.render("main.html", "{}") == "old");

	dir.rm("main.html");
}
TEST_CASE(
	"template: render-check failure keeps old cache",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	dir.write("main.html", "new");

	std::array checks{
		TemplateRenderCheckCase{.label = "missing", .template_name = "missing.html"},
	};
	auto report = env.blocking_reload_all_checked(checks);
	REQUIRE_FALSE(report);
	REQUIRE_FALSE(report.error().diagnostics.empty());
	CHECK(report.error().diagnostics.front().phase == TemplateDiagnosticPhase::render_check);
	CHECK(report.error().diagnostics.front().code == "render_check.template_not_found");
	CHECK(report.error().diagnostics.front().check_label == "missing");
	CHECK(env.render("main.html", "{}") == "old");

	dir.rm("main.html");
}
TEST_CASE(
	"template: render-check success publishes new cache",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	dir.write("main.html", "Hello, {{ name }}!");

	TmplValue ctx{TmplValue::Object{}};
	ctx.set("name", TmplValue{std::string{"Alice"}});
	std::array checks{
		TemplateRenderCheckCase{.label = "main", .template_name = "main.html", .context = ctx},
	};
	auto report = env.blocking_reload_all_checked(checks);
	REQUIRE(report);
	CHECK(env.render("main.html", R"({"name":"Bob"})") == "Hello, Bob!");

	dir.rm("main.html");
}
TEST_CASE(
	"template: render-check coverage reports uncovered top-level templates",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "main");
	dir.write("other.html", "other");

	auto env = dir.make();
	std::array checks{
		TemplateRenderCheckCase{.label = "main", .template_name = "main.html"},
	};
	auto report =
		env.blocking_reload_all_checked(checks, TemplateRenderCheckOptions{.require_all_templates_covered = true});
	REQUIRE_FALSE(report);
	REQUIRE_FALSE(report.error().diagnostics.empty());
	CHECK(report.error().diagnostics.front().phase == TemplateDiagnosticPhase::render_check);
	CHECK(report.error().diagnostics.front().code == "render_check.coverage_missing");

	dir.rm("main.html");
	dir.rm("other.html");
}
TEST_CASE(
	"template: render-check output cap rejects large render",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	dir.write("main.html", "1234567890");

	std::array checks{
		TemplateRenderCheckCase{.label = "cap", .template_name = "main.html"},
	};
	auto report = env.blocking_reload_all_checked(checks, TemplateRenderCheckOptions{.max_output_bytes = 4});
	REQUIRE_FALSE(report);
	CHECK(report.error().diagnostics.front().code == "render_check.output_too_large");
	CHECK(report.error().diagnostics.front().check_label == "cap");
	CHECK(env.render("main.html", "{}") == "old");

	dir.rm("main.html");
}
TEST_CASE(
	"template: render-check render failure reports stable code",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "old");

	auto env = dir.make();
	env.blocking_load_all();
	dir.write("main.html", "{% macro loop() %}{{ loop() }}{% endmacro %}{{ loop() }}");

	std::array checks{
		TemplateRenderCheckCase{.label = "recursive", .template_name = "main.html"},
	};
	auto report = env.blocking_reload_all_checked(checks);
	REQUIRE_FALSE(report);
	CHECK(report.error().diagnostics.front().phase == TemplateDiagnosticPhase::render_check);
	CHECK(report.error().diagnostics.front().code == "render_check.render_failed");
	CHECK(report.error().diagnostics.front().check_label == "recursive");
	CHECK(env.render("main.html", "{}") == "old");

	dir.rm("main.html");
}
TEST_CASE(
	"template: render_string remains uncached",
	"[template]") {
	TmplDir dir;
	auto env = dir.make();
	CHECK(env.render_string("inline", "{}") == "inline");
	CHECK_THROWS_AS(env.render("<std::string>", "{}"), std::runtime_error);
}
TEST_CASE(
	"template: render accepts parsed json context",
	"[template]") {
	TmplDir dir;
	dir.write("main.html", "Hello, {{ user.name }}!");

	auto env = dir.make();
	env.blocking_load_all();
	auto doc = conflux::json::parse(R"({"user":{"name":"Alice"}})");
	REQUIRE(doc);
	CHECK(env.render("main.html", doc->root()) == "Hello, Alice!");
	CHECK(env.render_string("{{ user.name }}", doc->root()) == "Alice");

	dir.rm("main.html");
}
TEST_CASE(
	"template: from import macro",
	"[template]") {
	TmplDir dir;
	dir.write("macros.html", "{% macro greet(name) %}Hello, {{ name }}!{% endmacro %}");
	dir.write("main.html", "{% from 'macros.html' import greet %}{{ greet('World') }}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("main.html", "{}") == "Hello, World!");

	dir.rm("macros.html");
	dir.rm("main.html");
}
TEST_CASE(
	"template: from import macro with alias",
	"[template]") {
	TmplDir dir;
	dir.write("macros.html", "{% macro greet(name) %}Hi {{ name }}{% endmacro %}");
	dir.write("main.html", "{% from 'macros.html' import greet as say_hi %}{{ say_hi('Bob') }}");

	auto env = dir.make();
	env.load_all();
	CHECK(env.render("main.html", "{}") == "Hi Bob");

	dir.rm("macros.html");
	dir.rm("main.html");
}
