#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

import std;
import conflux.http;
import conflux.http.extended;
import conflux.json;

namespace http = conflux::http;
using namespace conflux::http;

static_assert(std::same_as<decltype(std::declval<http::BodyBytes const &>().get()), std::span<std::byte const>>);
static_assert(std::same_as<decltype(std::declval<http::BodyBytes const &>().text_view()), std::string_view>);
static_assert(std::same_as<decltype(std::declval<http::Problem &>().field("name", "detail")), http::Problem &>);
static_assert(std::same_as<decltype(std::declval<http::Problem>().field("name", "detail")), http::Problem>);
static_assert(std::same_as<decltype(std::declval<http::Problem &>().response()), http::Response const &>);
static_assert(std::same_as<decltype(std::declval<http::Problem>().take_response()), http::Response>);
static_assert(std::same_as<decltype(std::declval<http::Problem const &>().code()), std::string_view>);
static_assert(std::same_as<decltype(std::declval<http::Created &>().location("/items/1")), http::Created &>);
static_assert(std::same_as<decltype(std::declval<http::Created>().location("/items/1")), http::Created>);
static_assert(std::same_as<
			  decltype(std::declval<http::Problem>().type_uri("about:blank").field("name", "detail")),
			  http::Problem>);

struct FacadeAnswer {
	std::string value;
};

static_assert(
	std::same_as<
		decltype(std::declval<http::CreatedBody<FacadeAnswer>>().header("x-test", "yes").content_type("text/plain")),
		http::CreatedBody<FacadeAnswer>>);

template<>
struct conflux::json::JsonMembers<FacadeAnswer> {
	static constexpr auto members() {
		return std::tuple{
			conflux::json::json_member("value", &FacadeAnswer::value),
		};
	}
	static constexpr std::string_view type_name() { return "FacadeAnswer"; }
};

TEST_CASE(
	"http facade: buffered stream helper writes buffered response bodies",
	"[http.facade]") {
	auto response = http::buffered_stream(
		[](http::StreamSink &out) {
			out.write("alpha");
			out.write(":");
			out.write("beta");
		},
		"text/plain; charset=utf-8");

	CHECK(response.status == kHttpOk);
	CHECK(response.content_type == "text/plain; charset=utf-8");
	CHECK(response.text_body() == "alpha:beta");

	auto explicit_buffered = http::buffered_stream([](http::StreamSink &out) { out.write("buffered"); }, "text/plain");
	CHECK(explicit_buffered.content_type == "text/plain");
	CHECK(explicit_buffered.text_body() == "buffered");
}

TEST_CASE(
	"http facade: first-contact response helpers expose status shortcuts and builder cookies",
	"[http.facade]") {
	auto bad = http::bad_request("bad input");
	CHECK(bad.status == kHttpBadRequest);
	CHECK(bad.text_body().find("bad input") != std::string::npos);

	auto missing = http::not_found("/missing");
	CHECK(missing.status == kHttpNotFound);
	CHECK(missing.text_body().find("/missing") != std::string::npos);

	CHECK(http::unauthorized("Bearer").headers["WWW-Authenticate"] == "Bearer");
	CHECK(http::forbidden("nope").status == kHttpForbidden);
	CHECK(http::method_not_allowed({"GET", "POST"}).headers["Allow"] == "GET, POST");
	CHECK(http::unprocessable_entity("invalid").status == kHttpUnprocessableEntity);
	CHECK(http::internal_error("boom").status == kHttpInternalServerError);
	CHECK(http::not_modified(R"("etag")").headers["ETag"] == R"("etag")");
	CHECK(http::content_too_large().status == kHttpRequestEntityTooLarge);
	CHECK(http::bad_gateway("upstream").text_body() == "upstream");
	CHECK(http::gateway_timeout().status == kHttpGatewayTimeout);

	auto created = http::into_response(
		http::created(FacadeAnswer{.value = "ok"})
			.location("/answers/1")
			.cookie(http::cookie("session", "abc").path("/").http_only()));
	CHECK(created.status == kHttpCreated);
	CHECK(created.headers["Location"] == "/answers/1");
	REQUIRE_FALSE(created.set_cookies.empty());
	CHECK(created.set_cookies.front().find("session=abc") != std::string::npos);
}

TEST_CASE(
	"http facade: response helpers cover redirect and created JSON",
	"[http.facade]") {
	auto redirect = http::redirect("/next");
	CHECK(redirect.status == kHttpFound);
	CHECK(redirect.headers["Location"] == "/next");

	auto created = http::into_response(
		http::created(FacadeAnswer{.value = "made"}).location("/answers/1").content_type("application/vnd.test+json"));
	CHECK(created.status == kHttpCreated);
	CHECK(created.content_type == "application/vnd.test+json");
	CHECK(created.headers["Location"] == "/answers/1");
	CHECK(created.text_body() == R"({"value":"made"})");

	auto cookie = http::cookie("session", "abc").path("/").http_only().same_site(http::SameSite::Strict);
	conflux::http::Response response;
	response.set_cookie(std::move(cookie));
	REQUIRE(response.set_cookies.size() == 1);
	CHECK(response.set_cookies[0] == "session=abc; Path=/; HttpOnly; SameSite=Strict");
}

TEST_CASE(
	"http facade: cookies preserve valid names values and typed attributes",
	"[http.facade]") {
	constexpr std::string_view name = "AZaz09!#$%&'*+-.^_`|~";
	constexpr std::string_view value =
		R"(!#$%&'()*+-./0123456789:<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[]^_`abcdefghijklmnopqrstuvwxyz{|}~)";
	http::Response response;
	response.set_cookie(http::cookie(name, value));
	response.set_cookie(http::cookie("empty", ""));
	response.set_cookie(http::cookie("quoted_empty", R"("")"));
	response.set_cookie(http::cookie("quoted", R"("abc=123")"));
	response.set_cookie(
		http::cookie("session", "abc")
			.path("/account area,!~")
			.domain("example.test")
			.expires("Wed, 21 Oct 2015 07:28:00 GMT")
			.http_only()
			.secure()
			.same_site(http::SameSite::Strict)
			.max_age(std::chrono::seconds{-1}));
	response.set_cookie(http::cookie("empty_attrs", "yes").path("").domain("").expires(""));
	REQUIRE(response.set_cookies.size() == 6);
	CHECK(response.set_cookies[0] == std::format("{}={}", name, value));
	CHECK(response.set_cookies[1] == "empty=");
	CHECK(response.set_cookies[2] == R"(quoted_empty="")");
	CHECK(response.set_cookies[3] == R"(quoted="abc=123")");
	CHECK(
		response.set_cookies[4]
		== "session=abc; Path=/account area,!~; Domain=example.test; Expires=Wed, 21 Oct 2015 07:28:00 GMT; HttpOnly; Secure; SameSite=Strict; Max-Age=-1");
	CHECK(response.set_cookies[5] == "empty_attrs=yes; Path=; Domain=; Expires=");
}

TEST_CASE(
	"http facade: cookies reject invalid names and value delimiters",
	"[http.facade]") {
	std::array<std::string_view, 12> const invalid_names{
		"",
		"bad name",
		"bad=name",
		"bad;name",
		"bad,name",
		"bad:name",
		"bad\"name",
		"bad\\name",
		"bad\tname",
		"bad\r\nname",
		std::string_view{"bad\0name", 8},
		"bad\x7f",
	};
	http::Response response;
	response.set_cookie("existing", "safe");
	for (auto const name: invalid_names) {
		CAPTURE(name);
		CHECK_THROWS_AS(http::cookie(name, "safe"), std::invalid_argument);
		CHECK_THROWS_AS(response.set_cookie(name, "safe"), std::invalid_argument);
	}
	std::array<std::string_view, 18> const invalid_values{
		" ",
		"\t",
		"\r",
		"\n",
		std::string_view{"\0", 1},
		"\x1f",
		"\x7f",
		"\x80",
		"\xff",
		",",
		";",
		"\\",
		"\"",
		"\"abc",
		"abc\"",
		"ab\"cd",
		"abc; Secure",
		R"("abc; Secure")",
	};
	for (auto const value: invalid_values) {
		CAPTURE(value);
		CHECK_THROWS_AS(http::cookie("session", value), std::invalid_argument);
		CHECK_THROWS_AS(response.set_cookie("session", value), std::invalid_argument);
	}
	CHECK_THROWS_AS(http::cookie("bad\x80", "safe"), std::invalid_argument);
	CHECK_THROWS_AS(response.set_cookie("bad\x80", "safe"), std::invalid_argument);
	REQUIRE(response.set_cookies.size() == 1);
	CHECK(response.set_cookies.front() == "existing=safe");
}

TEST_CASE(
	"http facade: typed cookie attributes reject delimiters and non attribute bytes",
	"[http.facade]") {
	std::array<std::string_view, 9> const invalid_attributes{
		"/; Secure",
		"\r",
		"\n",
		"\t",
		std::string_view{"\0", 1},
		"\x1f",
		"\x7f",
		"\x80",
		"\xff",
	};
	auto cookie = http::cookie("session", "abc").http_only();
	for (auto const value: invalid_attributes) {
		CAPTURE(value);
		CHECK_THROWS_AS(cookie.path(value), std::invalid_argument);
		CHECK_THROWS_AS(cookie.domain(value), std::invalid_argument);
		CHECK_THROWS_AS(cookie.expires(value), std::invalid_argument);
		CHECK(cookie.attributes == "HttpOnly");
	}
	CHECK_THROWS_AS(http::cookie("session", "abc").path("/; Secure"), std::invalid_argument);
}

TEST_CASE(
	"http facade: response cookie storage revalidates mutated builder fields",
	"[http.facade]") {
	http::Response response;
	auto cookie = http::cookie("session", "abc");
	cookie.name = "session; Secure";
	CHECK_THROWS_AS(response.set_cookie(cookie), std::invalid_argument);
	cookie.name = "session";
	cookie.value = "abc; Secure";
	CHECK_THROWS_AS(response.set_cookie(cookie), std::invalid_argument);
	auto created = http::created(FacadeAnswer{.value = "made"});
	CHECK_THROWS_AS(created.cookie(cookie), std::invalid_argument);
	CHECK(response.set_cookies.empty());
	CHECK(created.response.set_cookies.empty());
}

TEST_CASE(
	"http facade: raw cookie attributes remain explicit escape hatches",
	"[http.facade]") {
	http::Response response;
	response.set_cookie("session", "abc", "Path=/; HttpOnly; Extension=raw");
	response.set_cookie(http::cookie("other", "yes").attribute("Path=/; Secure").attribute("Extension=raw"));
	REQUIRE(response.set_cookies.size() == 2);
	CHECK(response.set_cookies[0] == "session=abc; Path=/; HttpOnly; Extension=raw");
	CHECK(response.set_cookies[1] == "other=yes; Path=/; Secure; Extension=raw");
}

TEST_CASE(
	"http facade: response builders work on lvalues",
	"[http.facade]") {
	auto created = http::created(FacadeAnswer{.value = "made"});
	auto &same = created.header("X-Test", "yes").location("/answers/1").content_type("application/vnd.test+json");
	static_assert(std::same_as<decltype(same), http::CreatedBody<FacadeAnswer> &>);

	auto response = http::into_response(std::move(created));
	CHECK(response.status == kHttpCreated);
	CHECK(response.content_type == "application/vnd.test+json");
	CHECK(response.headers["X-Test"] == "yes");
	CHECK(response.headers["Location"] == "/answers/1");
	CHECK(response.text_body() == R"({"value":"made"})");
}

TEST_CASE(
	"http facade: owned response helpers move caller bodies",
	"[http.facade]") {
	auto text_body = std::string{"owned text"};
	auto text = http::text(std::move(text_body));
	CHECK(text.text_body() == "owned text");

	auto html_body = std::string{"<p>owned</p>"};
	auto html = http::html(std::move(html_body));
	CHECK(html.content_type == "text/html; charset=utf-8");
	CHECK(html.text_body() == "<p>owned</p>");

	auto created_body = std::string{"created"};
	auto created = http::created(std::move(created_body), std::string{"text/custom"});
	CHECK(created.status == kHttpCreated);
	CHECK(created.content_type == "text/custom");
	CHECK(created.text_body() == "created");

	CHECK(http::owned_text(std::string{"alias"}).text_body() == "alias");
	CHECK(http::owned_html(std::string{"<b>alias</b>"}).text_body() == "<b>alias</b>");
	CHECK(http::owned_created(std::string{"alias"}).status == kHttpCreated);
}

TEST_CASE(
	"http facade: blocking file helper reads contained small files",
	"[http.facade]") {
	struct Cleanup {
		std::filesystem::path root;
		~Cleanup() {
			std::error_code ec;
			auto _ = std::filesystem::remove_all(root, ec);
		}
	};
	Cleanup file{
		.root = std::filesystem::temp_directory_path() / std::format("conflux_http_facade_file_helper_{}", ::getpid())};
	auto const &root = file.root;
	auto const path = root / "file.txt";
	std::filesystem::create_directories(root);
	{
		std::ofstream out{path, std::ios::binary};
		out << "file-body";
	}

	auto response = http::blocking_file_response(root, "file.txt", "text/plain");
	CHECK(response.status == kHttpOk);
	CHECK(response.content_type == "text/plain");
	CHECK(response.text_body() == "file-body");
}

TEST_CASE(
	"http facade: blocking file helper rejects root escapes",
	"[http.facade]") {
	struct Cleanup {
		std::filesystem::path root;
		std::filesystem::path outside;
		~Cleanup() {
			std::error_code ec;
			auto _ = std::filesystem::remove_all(root, ec);
			_ = std::filesystem::remove(outside, ec);
		}
	};
	Cleanup file{
		.root =
			std::filesystem::temp_directory_path() / std::format("conflux_http_facade_file_helper_root_{}", ::getpid()),
		.outside = std::filesystem::temp_directory_path()
				 / std::format("conflux_http_facade_file_helper_secret_{}.txt", ::getpid())};
	std::filesystem::create_directories(file.root);
	{
		std::ofstream out{file.outside, std::ios::binary};
		out << "secret";
	}

	auto traversal = http::blocking_file_response(file.root, "../" + file.outside.filename().string(), "text/plain");
	CHECK(traversal.status == kHttpForbidden);

	std::error_code ec;
	std::filesystem::create_symlink(file.outside, file.root / "link.txt", ec);
	if (!ec) {
		auto symlink = http::blocking_file_response(file.root, "link.txt", "text/plain");
		CHECK(symlink.status == kHttpForbidden);
	}

	auto missing = http::blocking_file_response(file.root, "missing.txt", "text/plain");
	CHECK(missing.status == kHttpNotFound);
	CHECK(missing.text_body().find(file.root.string()) == std::string::npos);
}

TEST_CASE(
	"http facade: problem helpers carry code/detail metadata",
	"[http.facade]") {
	auto problem = http::problem::bad_request("invalid_todo", "title is required");
	CHECK(problem.code() == "invalid_todo");
	CHECK(problem.detail() == "title is required");
	CHECK(problem.response().status == kHttpBadRequest);
	CHECK(problem.response().content_type == "application/problem+json");
	CHECK(
		problem.response().text_body()
		== R"({"type":"about:blank","title":"Bad Request","status":400,"detail":"title is required","code":"invalid_todo"})");

	auto rich = http::problem::bad_request("invalid_user", "invalid user")
					.type_uri("https://example.test/problems/invalid-user")
					.instance_uri("/users")
					.extension("trace_id", "abc")
					.field("email", "is required");
	CHECK(
		rich.response().text_body()
		== R"({"type":"https://example.test/problems/invalid-user","title":"Bad Request","status":400,"detail":"invalid user","instance":"/users","code":"invalid_user","trace_id":"abc","fields":{"email":"is required"}})");
	auto converted =
		http::into_response(http::problem::bad_request("invalid_user", "invalid user").field("name", "is required"));
	CHECK(
		converted.text_body()
		== R"({"type":"about:blank","title":"Bad Request","status":400,"detail":"invalid user","code":"invalid_user","fields":{"name":"is required"}})");

	CHECK(http::problem::not_found("missing", "not found").response().status == kHttpNotFound);
	CHECK(http::problem::unauthorized("Bearer", "login_required", "sign in").response().status == kHttpUnauthorized);
	CHECK(http::problem::forbidden("forbidden", "no access").response().status == kHttpForbidden);
	CHECK(
		http::problem::unprocessable_entity("invalid_entity", "invalid").response().status == kHttpUnprocessableEntity);
	CHECK(http::problem::content_too_large().response().status == kHttpRequestEntityTooLarge);
	CHECK(http::problem::uri_too_long().response().status == kHttpUriTooLong);
	CHECK(http::problem::header_fields_too_large().response().status == kHttpRequestHeaderFieldsTooLarge);
	CHECK(http::problem::gateway_timeout().response().status == kHttpGatewayTimeout);
	CHECK(http::problem::internal_error("internal", "failed").response().status == kHttpInternalServerError);
}

TEST_CASE(
	"http facade: unauthorized helpers require explicit valid challenges",
	"[http.facade]") {
	for (std::string_view const challenge:
		 {"", " ", "\t", " \t ", "Bearer\r\nX-Injected: yes", "Bearer\n", "Bearer\x7f"}) {
		INFO(challenge);
		CHECK_THROWS_AS(http::Response::unauthorized(challenge), std::invalid_argument);
		CHECK_THROWS_AS(http::unauthorized(challenge), std::invalid_argument);
		CHECK_THROWS_AS(http::problem::unauthorized(challenge, "login_required", "sign in"), std::invalid_argument);
	}
	for (unsigned byte = 0; byte < 0x20; ++byte) {
		if (byte == '\t') {
			continue;
		}
		auto challenge = std::string{"Bearer"};
		challenge.push_back(static_cast<char>(byte));
		INFO(byte);
		CHECK_THROWS_AS(http::Response::unauthorized(challenge), std::invalid_argument);
		CHECK_THROWS_AS(http::unauthorized(challenge), std::invalid_argument);
		CHECK_THROWS_AS(http::problem::unauthorized(challenge, "login_required", "sign in"), std::invalid_argument);
	}
	auto problem = http::problem::unauthorized("Bearer", "login_required", "sign in");
	CHECK(problem.response().headers.header_value("WWW-Authenticate") == "Bearer");
	CHECK(problem.response().text_body().find(R"("status":401)") != std::string_view::npos);
	constexpr std::string_view padded_challenge{" \tBearer\t "};
	CHECK(http::unauthorized(padded_challenge).headers.header_value("WWW-Authenticate") == padded_challenge);
	auto padded_problem = http::problem::unauthorized(padded_challenge, "login_required", "sign in");
	CHECK(padded_problem.response().headers.header_value("WWW-Authenticate") == padded_challenge);
	auto empty_allow = http::method_not_allowed();
	CHECK(empty_allow.headers.header_count("Allow") == 1);
	CHECK(empty_allow.headers.header_value("Allow").empty());
}

TEST_CASE(
	"http facade: problem observation and consumption track metadata changes",
	"[http.facade]") {
	auto problem = http::problem::bad_request("original", "original detail");
	REQUIRE(problem.response().text_body().find(R"("code":"original")") != std::string_view::npos);
	auto &updated = problem.code("updated")
						.status(kHttpUnprocessableEntity)
						.type_uri("https://example.test/problems/invalid")
						.title_text("Invalid input")
						.detail_text("updated detail")
						.instance_uri("/items/42")
						.extension("trace_id", "trace-42")
						.field("name", "required")
						.header("X-Problem", "updated");
	auto const &metadata = updated;
	CHECK(metadata.code() == "updated");
	CHECK(metadata.status() == kHttpUnprocessableEntity);
	CHECK(metadata.type() == "https://example.test/problems/invalid");
	CHECK(metadata.title() == "Invalid input");
	CHECK(metadata.detail() == "updated detail");
	CHECK(metadata.instance() == "/items/42");
	REQUIRE(metadata.extensions().size() == 1);
	CHECK(metadata.extensions().front().second == "trace-42");
	REQUIRE(metadata.fields().size() == 1);
	CHECK(metadata.fields().front().second == "required");
	auto const expected = std::string_view{
		R"({"type":"https://example.test/problems/invalid","title":"Invalid input","status":422,"detail":"updated detail","instance":"/items/42","code":"updated","trace_id":"trace-42","fields":{"name":"required"}})"};
	CHECK(updated.response().status == kHttpUnprocessableEntity);
	CHECK(updated.response().status_text == "Unprocessable Entity");
	CHECK(updated.response().text_body() == expected);
	CHECK(updated.response().headers.header_value("X-Problem") == "updated");
	auto consumed = std::move(updated).take_response();
	CHECK(consumed.status == kHttpUnprocessableEntity);
	CHECK(consumed.text_body() == expected);
	CHECK(consumed.headers.header_value("X-Problem") == "updated");
	auto finalized =
		http::into_response(http::problem::bad_request("before", "before").detail_text("after").code("after"));
	CHECK(
		finalized.text_body()
		== R"({"type":"about:blank","title":"Bad Request","status":400,"detail":"after","code":"after"})");
	auto custom_title = http::Problem{kHttpForbidden, "Denied\nby policy", "access_denied", "access denied"};
	CHECK(custom_title.response().status_text == "Forbidden");
	CHECK(
		custom_title.response().text_body()
		== R"({"type":"about:blank","title":"Denied\nby policy","status":403,"detail":"access denied","code":"access_denied"})");
}
