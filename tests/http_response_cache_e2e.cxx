#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.http.types;
import conflux.net.config;
import conflux.net.response_cache;
import conflux.net.router;
import conflux.work;
import conflux.tests.support;

using namespace conflux::tests;

TEST_CASE(
	"response_cache: absent and empty queries keep separate entries and invalidation targets",
	"[response_cache][uri]") {
	auto counts = std::make_shared<std::array<std::atomic<unsigned>, 2>>();
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/items/{id}", [counts](conflux::http::OwnedRequest const &req) {
		auto const count = (*counts)[req.has_query() ? 1 : 0].fetch_add(1) + 1;
		return conflux::http::Response::text(std::format("{}:{}", req.query_present, count));
	});
	router.post("/items/{id}", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("", 204);
	});
	router.post("/mutate", [](conflux::http::RequestView const &req) {
		auto response = conflux::http::Response::text("", 204);
		response.headers["Location"] = std::string{req.headers["x-destination"]};
		return response;
	});
	ScopedTestServer origin{mw_config(), std::move(router)};
	auto body = [&origin](std::string_view path) {
		auto response = http_get_on(origin.port(), path);
		auto const separator = response.find("\r\n\r\n");
		REQUIRE(separator != std::string::npos);
		return response.substr(separator + 4);
	};
	for (unsigned attempt = 0; attempt < 2; ++attempt) {
		CHECK(body("/items/1") == "false:1");
		CHECK(body("/items/1?") == "true:1");
	}
	REQUIRE(http_post_on(origin.port(), "/items/1", "text/plain", "").starts_with("HTTP/1.1 204"));
	CHECK(body("/items/1") == "false:2");
	CHECK(body("/items/1?") == "true:1");
	for (std::string_view const destination: {"/items/1?", "/items/1"}) {
		LocalTcpClient mutation{origin.port()};
		auto const request = std::format(
			"POST /mutate HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nX-Destination: {}\r\nConnection: "
			"close\r\n\r\n",
			destination);
		REQUIRE(mutation.send(request) == static_cast<ssize_t>(request.size()));
		REQUIRE(mutation.read_one_response().starts_with("HTTP/1.1 204"));
		CHECK(body("/items/1?") == "true:2");
		CHECK(body("/items/1") == (destination.ends_with('?') ? "false:2" : "false:3"));
	}
	REQUIRE(http_post_on(origin.port(), "/items/1?", "text/plain", "").starts_with("HTTP/1.1 204"));
	CHECK(body("/items/1?") == "true:3");
	CHECK(body("/items/1") == "false:3");
}

namespace {

std::atomic<int> g_resp_cache_count{0};
std::uint16_t g_resp_cache_port = 0;

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

void ensure_resp_cache_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		conflux::http::Router router;
		router.use(
			conflux::http::response_cache_middleware({
				.max_entries = 16,
				.default_ttl = std::chrono::seconds{60},
			}));
		router.get("/counted", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			return conflux::http::Response::text(std::format("visit {}", n));
		});
		router.post("/counted", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			return conflux::http::Response::text(std::format("post {}", n));
		});
		router.get("/no-store", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text("uncacheable");
			r.headers["Cache-Control"] = "no-store";
			return r;
		});
		router.get("/vary", [](conflux::http::OwnedRequest const &req) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("{} enc={}", n, req.headers["accept-encoding"]));
			r.headers["Vary"] = "Accept-Encoding";
			return r;
		});
		router.get("/vary-star", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("star {}", n));
			r.headers["Vary"] = "*";
			return r;
		});
		router.get("/vary-delimiters", [](conflux::http::OwnedRequest const &req) {
			int const n = ++g_resp_cache_count;
			auto r =
				conflux::http::Response::text(std::format("{} a={} b={}", n, req.headers["x-a"], req.headers["x-b"]));
			r.headers["Vary"] = "X-A, X-B";
			return r;
		});
		router.get("/key", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("query path");
		});
		router.get("/key|q:1:a1:b", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("literal path");
		});
		router.get("/private", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("priv {}", n));
			r.headers["Cache-Control"] = "private";
			return r;
		});
		router.get("/max-age-zero", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("zero {}", n));
			r.headers["Cache-Control"] = "max-age=0";
			return r;
		});
		router.get("/no-cache", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("nocache {}", n));
			r.headers["Cache-Control"] = "no-cache";
			return r;
		});
		router.get("/cache-control-substrings", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("substrings {}", n));
			r.headers["Cache-Control"] = "no-storehouse, privateer, no-cacheable, x-s-maxage=0";
			return r;
		});
		router.get("/semicolon-private", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("semicolon-private {}", n));
			r.headers["Cache-Control"] = "max-age=60; private";
			return r;
		});
		router.get("/semicolon-no-store", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("semicolon-no-store {}", n));
			r.headers["Cache-Control"] = "max-age=60; no-store";
			return r;
		});
		router.get("/semicolon-no-cache", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("semicolon-no-cache {}", n));
			r.headers["Cache-Control"] = "max-age=60; no-cache";
			return r;
		});
		router.get("/set-cookie-resp", [](conflux::http::OwnedRequest const &) {
			int n = ++g_resp_cache_count;
			auto r = conflux::http::Response::text(std::format("cookie {}", n));
			r.set_cookie("sid", "abc");
			return r;
		});
		router.get("/not-found-resp", [](conflux::http::OwnedRequest const &) {
			++g_resp_cache_count;
			return conflux::http::Response::not_found("/not-found-resp");
		});
		router.get("/query", [](conflux::http::OwnedRequest const &req) {
			int n = ++g_resp_cache_count;
			return conflux::http::Response::text(std::format("{} value={}", n, req.query["value"]));
		});
		router.get("/identity", [](conflux::http::OwnedRequest const &req) {
			int const n = ++g_resp_cache_count;
			return conflux::http::Response::text(
				std::format("{}|{}|{}", req.headers["authorization"], req.headers["cookie"], n));
		});
		g_resp_cache_port = start_mw_server(mw_config(), std::move(router));
	});
}

} // namespace

TEST_CASE(
	"response_cache: first GET hits handler, second GET is served from cache") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto resp1 = http_get_on(g_resp_cache_port, "/counted");
	auto resp2 = http_get_on(g_resp_cache_port, "/counted");
	int const after = g_resp_cache_count.load();
	REQUIRE(resp1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(after == before + 1);
	REQUIRE(extract_body(resp1) == extract_body(resp2));
}

TEST_CASE(
	"response_cache: POST bypasses cache and hits handler") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto resp = http_post_on(g_resp_cache_port, "/counted", "application/x-www-form-urlencoded", "");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 1);
}

TEST_CASE(
	"response_cache: authentication, cookies, and request no-cache bypass shared entries",
	"[security]") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto public_first = http_get_on(g_resp_cache_port, "/identity");
	auto public_cached = http_get_on(g_resp_cache_port, "/identity");
	auto alice = http_get_on(g_resp_cache_port, "/identity", "Authorization: Bearer alice\r\n");
	auto bob = http_get_on(g_resp_cache_port, "/identity", "Authorization: Bearer bob\r\n");
	auto cookie = http_get_on(g_resp_cache_port, "/identity", "Cookie: session=carol\r\n");
	auto revalidated = http_get_on(g_resp_cache_port, "/identity", "Cache-Control: no-cache\r\n");
	auto max_age_zero = http_get_on(g_resp_cache_port, "/identity", "Cache-Control: max-age=0\r\n");
	auto public_still_cached = http_get_on(g_resp_cache_port, "/identity");

	CHECK(extract_body(public_first) == extract_body(public_cached));
	CHECK(extract_body(public_first) == extract_body(public_still_cached));
	CHECK(extract_body(alice).starts_with("Bearer alice||"));
	CHECK(extract_body(bob).starts_with("Bearer bob||"));
	CHECK(extract_body(cookie).starts_with("|session=carol|"));
	CHECK(extract_body(revalidated) != extract_body(public_first));
	CHECK(extract_body(max_age_zero) != extract_body(public_first));
	CHECK(g_resp_cache_count.load() == before + 6);
}

TEST_CASE(
	"response_cache: no-store response is not cached") {
	ensure_resp_cache_server();
	auto resp1 = http_get_on(g_resp_cache_port, "/no-store");
	auto resp2 = http_get_on(g_resp_cache_port, "/no-store");
	REQUIRE(resp1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp1) == "uncacheable");
}

TEST_CASE(
	"response_cache: Vary header partitions cache by request header value") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto gzip1 = http_get_on(g_resp_cache_port, "/vary", "Accept-Encoding: gzip\r\n");
	auto id1 = http_get_on(g_resp_cache_port, "/vary", "Accept-Encoding: identity\r\n");
	auto gzip2 = http_get_on(g_resp_cache_port, "/vary", "Accept-Encoding: gzip\r\n");
	auto id2 = http_get_on(g_resp_cache_port, "/vary", "Accept-Encoding: identity\r\n");
	REQUIRE(gzip1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(id1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(gzip1) == extract_body(gzip2));
	REQUIRE(extract_body(id1) == extract_body(id2));
	REQUIRE(extract_body(gzip1) != extract_body(id1));
	REQUIRE(extract_body(gzip1).find("enc=gzip") != std::string::npos);
	REQUIRE(extract_body(id1).find("enc=identity") != std::string::npos);
}

TEST_CASE(
	"response_cache: Vary: * is never cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/vary-star");
	auto r2 = http_get_on(g_resp_cache_port, "/vary-star");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(r1) != extract_body(r2));
}

TEST_CASE(
	"response_cache: query std::string participates in cache key") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto a1 = http_get_on(g_resp_cache_port, "/query?value=a");
	auto b1 = http_get_on(g_resp_cache_port, "/query?value=b");
	auto a2 = http_get_on(g_resp_cache_port, "/query?value=a");
	REQUIRE(extract_body(a1) == std::format("{} value=a", before + 1));
	REQUIRE(extract_body(b1) == std::format("{} value=b", before + 2));
	REQUIRE(extract_body(a2) == extract_body(a1));
}

TEST_CASE(
	"response_cache: Cache-Control: private response is not cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/private");
	auto r2 = http_get_on(g_resp_cache_port, "/private");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(r1) != extract_body(r2));
}

TEST_CASE(
	"response_cache: Cache-Control: max-age=0 response is not cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/max-age-zero");
	auto r2 = http_get_on(g_resp_cache_port, "/max-age-zero");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(r1) != extract_body(r2));
}

TEST_CASE(
	"response_cache: Cache-Control: no-cache response is not cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/no-cache");
	auto r2 = http_get_on(g_resp_cache_port, "/no-cache");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(r1) != extract_body(r2));
}

TEST_CASE(
	"response_cache: Cache-Control directive checks do not match substrings") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/cache-control-substrings");
	auto r2 = http_get_on(g_resp_cache_port, "/cache-control-substrings");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 1);
	REQUIRE(extract_body(r1) == extract_body(r2));
}

TEST_CASE(
	"response_cache: semicolon-tailed Cache-Control directives are not cached") {
	ensure_resp_cache_server();
	auto check_uncached = [](std::string_view path) {
		int const before = g_resp_cache_count.load();
		auto r1 = http_get_on(g_resp_cache_port, path);
		auto r2 = http_get_on(g_resp_cache_port, path);
		REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
		REQUIRE(g_resp_cache_count.load() == before + 2);
		REQUIRE(extract_body(r1) != extract_body(r2));
	};

	check_uncached("/semicolon-private");
	check_uncached("/semicolon-no-store");
	check_uncached("/semicolon-no-cache");
}

TEST_CASE(
	"response_cache: Set-Cookie response is not cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/set-cookie-resp");
	auto r2 = http_get_on(g_resp_cache_port, "/set-cookie-resp");
	REQUIRE(r1.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(r2.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
	REQUIRE(extract_body(r1) != extract_body(r2));
}

TEST_CASE(
	"response_cache: non-200 response is not cached") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto r1 = http_get_on(g_resp_cache_port, "/not-found-resp");
	auto r2 = http_get_on(g_resp_cache_port, "/not-found-resp");
	REQUIRE(r1.starts_with("HTTP/1.1 404"));
	REQUIRE(r2.starts_with("HTTP/1.1 404"));
	REQUIRE(g_resp_cache_count.load() == before + 2);
}

TEST_CASE(
	"response_cache: LRU eviction when max_entries exceeded") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware({.max_entries = 2, .default_ttl = std::chrono::seconds{60}}));
	router.get("/a", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		return conflux::http::Response::text("a");
	});
	router.get("/b", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		return conflux::http::Response::text("b");
	});
	router.get("/c", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		return conflux::http::Response::text("c");
	});

	ScopedTestServer srv{mw_config(), std::move(router)};

	http_get_on(srv.port(), "/a");
	http_get_on(srv.port(), "/b");
	int after_fill = hits.load();
	REQUIRE(after_fill == 2);

	http_get_on(srv.port(), "/a");
	http_get_on(srv.port(), "/b");
	REQUIRE(hits.load() == 2);

	http_get_on(srv.port(), "/c");
	REQUIRE(hits.load() == 3);

	http_get_on(srv.port(), "/b");
	REQUIRE(hits.load() == 3);

	http_get_on(srv.port(), "/a");
	REQUIRE(hits.load() == 4);

	srv.stop();
}

TEST_CASE(
	"response_cache: response larger than max_bytes is not cached") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(
		conflux::http::response_cache_middleware(
			{.max_entries = 10, .max_bytes = 4, .default_ttl = std::chrono::seconds{60}}));
	router.get("/big", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		return conflux::http::Response::text("hello");
	});
	router.get("/small", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		return conflux::http::Response::text("hi");
	});

	ScopedTestServer srv{mw_config(), std::move(router)};

	http_get_on(srv.port(), "/big");
	http_get_on(srv.port(), "/big");
	REQUIRE(hits.load() == 2);

	http_get_on(srv.port(), "/small");
	http_get_on(srv.port(), "/small");
	REQUIRE(hits.load() == 3);

	srv.stop();
}

TEST_CASE(
	"response_cache: expired entry properly frees std::byte budget for new entries") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(
		conflux::http::response_cache_middleware(
			{.max_entries = 10, .max_bytes = 16, .default_ttl = std::chrono::seconds{60}}));
	router.get("/a", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		conflux::http::Response r = conflux::http::Response::text("aaaaaaaa");
		r.headers["Cache-Control"] = "max-age=1";
		return r;
	});
	router.get("/b", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		conflux::http::Response r = conflux::http::Response::text("bbbbbbbb");
		r.headers["Cache-Control"] = "max-age=1";
		return r;
	});
	router.get("/c", [&hits](conflux::http::OwnedRequest const &) {
		++hits;
		conflux::http::Response r = conflux::http::Response::text("cccccccc");
		r.headers["Cache-Control"] = "max-age=60";
		return r;
	});

	ScopedTestServer srv{mw_config(), std::move(router)};

	http_get_on(srv.port(), "/a");
	http_get_on(srv.port(), "/b");
	REQUIRE(hits.load() == 2);

	std::this_thread::sleep_for(std::chrono::milliseconds{1200});

	http_get_on(srv.port(), "/a");
	http_get_on(srv.port(), "/b");
	REQUIRE(hits.load() == 4);

	http_get_on(srv.port(), "/c");
	http_get_on(srv.port(), "/c");
	REQUIRE(hits.load() == 5);

	srv.stop();
}

TEST_CASE(
	"response_cache: delimiter-bearing variants remain distinct on cache hits") {
	ensure_resp_cache_server();
	int const before = g_resp_cache_count.load();
	auto first = http_get_on(g_resp_cache_port, "/vary-delimiters", "X-A: x|x-b=y\r\nX-B: z\r\n");
	auto second = http_get_on(g_resp_cache_port, "/vary-delimiters", "X-A: x\r\nX-B: y|x-b=z\r\n");
	auto first_hit = http_get_on(g_resp_cache_port, "/vary-delimiters", "X-A: x|x-b=y\r\nX-B: z\r\n");
	auto second_hit = http_get_on(g_resp_cache_port, "/vary-delimiters", "X-A: x\r\nX-B: y|x-b=z\r\n");
	REQUIRE(first.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(second.starts_with("HTTP/1.1 200 OK"));
	CHECK(extract_body(first) != extract_body(second));
	CHECK(extract_body(first) == extract_body(first_hit));
	CHECK(extract_body(second) == extract_body(second_hit));
	CHECK(g_resp_cache_count.load() == before + 2);
}

TEST_CASE(
	"response_cache: literal paths cannot collide with encoded query fields") {
	ensure_resp_cache_server();
	auto query = http_get_on(g_resp_cache_port, "/key?a=b");
	auto literal = http_get_on(g_resp_cache_port, "/key|q:1:a1:b");
	REQUIRE(query.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(literal.starts_with("HTTP/1.1 200 OK"));
	CHECK(extract_body(query) == "query path");
	CHECK(extract_body(literal) == "literal path");
	CHECK(extract_body(http_get_on(g_resp_cache_port, "/key?a=b")) == "query path");
	CHECK(extract_body(http_get_on(g_resp_cache_port, "/key|q:1:a1:b")) == "literal path");
}

TEST_CASE(
	"response_cache: cache preserves raw query identity") {
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/raw", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::string{req.query_string});
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	CHECK(extract_body(http_get_on(srv.port(), "/raw?flag")) == "flag");
	CHECK(extract_body(http_get_on(srv.port(), "/raw?flag=")) == "flag=");
	srv.stop();
}
TEST_CASE(
	"response_cache: cache partitions hosts") {
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/host", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::string{req.headers["host"]});
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	CHECK(extract_body(http_get_on_host(srv.port(), "a.example", "/host")) == "a.example");
	CHECK(extract_body(http_get_on_host(srv.port(), "b.example", "/host")) == "b.example");
	srv.stop();
}

TEST_CASE(
	"response_cache: query specific vary keeps cache hits") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/mixed", [&](conflux::http::OwnedRequest const &req) {
		++hits;
		auto resp = conflux::http::Response::text("ok");
		if (req.query["kind"] == "variant") {
			resp.headers["Vary"] = "Accept-Language";
		}
		return resp;
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	for (int i = 0; i < 3; ++i) {
		auto a = http_get_on(srv.port(), "/mixed?kind=plain");
		auto b = http_get_on(srv.port(), "/mixed?kind=variant", "Accept-Language: en\r\n");
	}
	CHECK(hits.load() == 2);
	srv.stop();
}

TEST_CASE(
	"response_cache: cache hits retain elapsed freshness") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/age", [&](conflux::http::OwnedRequest const &) {
		++hits;
		auto response = conflux::http::Response::text("ok");
		response.headers["Cache-Control"] = "max-age=60";
		response.headers["Age"] = "7";
		return response;
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	auto first = http_get_on(srv.port(), "/age");
	CHECK(first.find("Age: 7\r\n") != std::string::npos);
	std::this_thread::sleep_for(std::chrono::milliseconds{1100});
	auto hit = http_get_on(srv.port(), "/age");
	CHECK(hit.find("Age: 8\r\n") != std::string::npos);
	CHECK(hits.load() == 1);
	srv.stop();
}
TEST_CASE(
	"response_cache: already stale responses are not stored") {
	std::atomic<int> hits{0};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/stale", [&](conflux::http::OwnedRequest const &) {
		++hits;
		auto response = conflux::http::Response::text("ok");
		response.headers["Cache-Control"] = "max-age=60";
		response.headers["Age"] = "60";
		return response;
	});
	router.get("/old-date", [&](conflux::http::OwnedRequest const &) {
		++hits;
		auto response = conflux::http::Response::text("ok");
		response.headers["Cache-Control"] = "max-age=60";
		response.headers["Date"] = "Sun, 06 Nov 1994 08:49:37 GMT";
		return response;
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	for (int i = 0; i < 2; ++i) {
		auto a = http_get_on(srv.port(), "/stale");
		auto b = http_get_on(srv.port(), "/old-date");
	}
	CHECK(hits.load() == 4);
	srv.stop();
}

TEST_CASE(
	"response_cache: concurrent hits survive variant eviction") {
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware({.max_entries = 2, .max_bytes = 4 * 1024 * 1024}));
	router.get("/large", [](conflux::http::OwnedRequest const &req) {
		auto response =
			conflux::http::Response::text(std::string(256 * 1024, req.headers["x-variant"] == "a" ? 'a' : 'b'));
		response.headers["Vary"] = "X-Variant";
		return response;
	});
	router.get("/other", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("other"); });
	auto cfg = mw_config();
	cfg.rings = 2;
	ScopedTestServer srv{cfg, std::move(router)};
	auto initial = http_get_on(srv.port(), "/large", "X-Variant: a\r\n");
	REQUIRE(extract_body(initial) == std::string(256 * 1024, 'a'));
	std::atomic_bool valid{true};
	std::vector<std::jthread> clients;
	for (int i = 0; i < 4; ++i) {
		clients.emplace_back([&, i] {
			auto const variant = i % 2 == 0 ? "X-Variant: a\r\n" : "X-Variant: b\r\n";
			auto const expected = std::string(256 * 1024, i % 2 == 0 ? 'a' : 'b');
			for (int j = 0; j < 8; ++j) {
				auto response = http_get_on(srv.port(), "/large", variant);
				if (extract_body(response) != expected) {
					valid.store(false);
				}
				auto other = http_get_on(srv.port(), "/other?key=" + std::to_string(j));
				if (extract_body(other) != "other") {
					valid.store(false);
				}
			}
		});
	}
	clients.clear();
	CHECK(valid.load());
	srv.stop();
}

TEST_CASE(
	"response_cache: successful unsafe methods invalidate every cached variant") {
	for (auto const method: {"POST", "PUT", "DELETE"}) {
		auto version = std::make_shared<std::atomic<int>>(0);
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get("/resource", [version](conflux::http::RequestView const &req) {
			auto response =
				conflux::http::Response::text(std::format("{}:{}", version->load(), req.headers["x-variant"]));
			response.headers["Vary"] = "X-Variant";
			return response;
		});
		router.add(method, "/resource", [version](conflux::http::RequestView const &) {
			++*version;
			return conflux::http::Response::no_content();
		});
		ScopedTestServer srv{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(srv.port(), "/resource", "X-Variant: a\r\n")) == "0:a");
		CHECK(extract_body(http_get_on(srv.port(), "/resource", "X-Variant: b\r\n")) == "0:b");
		LocalTcpClient client{srv.port()};
		auto const request = std::format(
			"{} /resource HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
			method);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		CHECK(client.read_until_close().starts_with("HTTP/1.1 204"));
		CHECK(extract_body(http_get_on(srv.port(), "/resource", "X-Variant: a\r\n")) == "1:a");
		CHECK(extract_body(http_get_on(srv.port(), "/resource", "X-Variant: b\r\n")) == "1:b");
	}
}

TEST_CASE(
	"response_cache: request no-store and shared freshness directives") {
	auto visits = std::make_shared<std::atomic<int>>(0);
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/resource", [visits](conflux::http::RequestView const &req) {
		auto response = conflux::http::Response::text(std::to_string(++*visits));
		response.headers["Cache-Control"] = std::string{req.headers["x-response-policy"]};
		return response;
	});
	ScopedTestServer srv{mw_config(), std::move(router)};
	for (auto const headers:
		 {"Cache-Control: no-store\r\n", "X-Response-Policy: public, max-age=3600, s-maxage=0\r\n"}) {
		auto const first = http_get_on(srv.port(), "/resource", headers);
		auto const second = http_get_on(srv.port(), "/resource", headers);
		CHECK(extract_body(first) != extract_body(second));
	}
	auto const first = http_get_on(srv.port(), "/resource", "X-Response-Policy: max-age=0, s-maxage=60\r\n");
	auto const second = http_get_on(srv.port(), "/resource");
	CHECK(extract_body(first) == extract_body(second));
}

TEST_CASE(
	"response_cache: deferred writes invalidate on completion") {
	auto version = std::make_shared<std::atomic<int>>(0);
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/resource", [version](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::to_string(version->load()));
	});
	router.post(
		"/resource",
		[version](conflux::http::RequestView const &) -> conflux::work::root::Task<conflux::http::Response> {
			++*version;
			co_return conflux::http::Response::no_content();
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	CHECK(extract_body(http_get_on(server.port(), "/resource")) == "0");
	LocalTcpClient client{server.port()};
	std::string_view const request =
		"POST /resource HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
	REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
	CHECK(client.read_until_close().starts_with("HTTP/1.1 204"));
	CHECK(extract_body(http_get_on(server.port(), "/resource")) == "1");
}

TEST_CASE(
	"response_cache: in-flight retrieval cannot restore an invalidated entry") {
	auto middleware = conflux::http::response_cache_middleware();
	std::atomic<int> version{0};
	std::promise<void> reading;
	auto reading_started = reading.get_future();
	std::promise<void> resume;
	auto resumed = resume.get_future();
	conflux::http::OwnedRequest get;
	get.method = "GET";
	get.path = "/resource";
	get.headers["Host"] = "localhost";
	conflux::http::OwnedRequest post = get;
	post.method = "POST";
	conflux::http::Router::Handler slow = [&](conflux::http::RequestView const &) {
		auto const snapshot = version.load();
		reading.set_value();
		resumed.wait();
		return conflux::http::Response::text(std::to_string(snapshot));
	};
	conflux::http::Router::Handler write = [&](conflux::http::RequestView const &) {
		++version;
		return conflux::http::Response::no_content();
	};
	std::jthread reader{[&] {
		auto const result = middleware(get, slow);
		CHECK(result.text_body() == "0");
	}};
	reading_started.wait();
	CHECK(middleware(post, write).status == 204);
	resume.set_value();
	reader.join();
	conflux::http::Router::Handler current = [&](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::to_string(version.load()));
	};
	CHECK(middleware(get, current).text_body() == "1");
}

TEST_CASE(
	"response_cache: repeated policy fields and general cookies prevent storage") {
	for (std::string_view const policy:
		 {"private", "no-store", "no-cache", "vary-star", "set-cookie", "duplicate-age"}) {
		CAPTURE(policy);
		std::atomic<int> calls{0};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get("/policy", [&](conflux::http::OwnedRequest const &) {
			auto response = conflux::http::Response::text(std::to_string(++calls));
			response.headers.append("Cache-Control", "max-age=60");
			if (policy == "vary-star") {
				response.headers.append("Vary", "Accept");
				response.headers.append("Vary", "*");
			} else if (policy == "set-cookie") {
				response.headers.append("Set-Cookie", "session=secret");
			} else {
				response.headers.append(
					"Cache-Control",
					policy == "duplicate-age" ? "max-age=120" : std::string{policy});
			}
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(server.port(), "/policy")) == "1");
		CHECK(extract_body(http_get_on(server.port(), "/policy")) == "2");
	}
}

TEST_CASE(
	"response_cache: later request no-cache fields bypass a stored response") {
	std::atomic<int> calls{0};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/policy", [&](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::text(std::to_string(++calls));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	CHECK(extract_body(http_get_on(server.port(), "/policy")) == "1");
	CHECK(
		extract_body(http_get_on(server.port(), "/policy", "Cache-Control: max-age=60\r\nCache-Control: no-cache\r\n"))
		== "2");
}

TEST_CASE(
	"response_cache: repeated and absent request fields partition Vary") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/variants", [&](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::to_string(++calls));
		response.headers["Vary"] = "Accept-Language";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	std::array<std::string_view, 4> const variants{
		"",
		"Accept-Language: \r\n",
		"Accept-Language: en\r\nAccept-Language: de\r\n",
		"Accept-Language: en\r\nAccept-Language: fr\r\n"};
	for (int pass = 0; pass < 2; ++pass) {
		for (std::size_t i = 0; i < variants.size(); ++i) {
			CHECK(extract_body(http_get_on(server.port(), "/variants", variants[i])) == std::to_string(i + 1));
		}
	}
	CHECK(calls == 4);
}
TEST_CASE(
	"response_cache: cache hits evaluate validators with entity-tag precedence") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/conditional", [&](conflux::http::RequestView const &) {
		++calls;
		auto response = conflux::http::Response::text("representation");
		response.headers["ETag"] = "\"current\"";
		response.headers["Last-Modified"] = "Tue, 14 Nov 2023 22:13:20 GMT";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(http_get_on(server.port(), "/conditional").starts_with("HTTP/1.1 200"));
	for (std::string_view const headers:
		 {"If-None-Match: W/\"current\"\r\n", "If-Modified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n"}) {
		auto const response = http_get_on(server.port(), "/conditional", headers);
		CHECK(response.starts_with("HTTP/1.1 304"));
		CHECK(extract_body(response).empty());
		CHECK(response.find("ETag: \"current\"") != std::string::npos);
	}
	auto const precedence = http_get_on(
		server.port(),
		"/conditional",
		"If-None-Match: \"other\"\r\nIf-Modified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n");
	CHECK(precedence.starts_with("HTTP/1.1 200"));
	CHECK(calls == 1);
}

TEST_CASE(
	"response_cache: empty and repeated credential fields bypass shared entries") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/credentials", [&](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::to_string(++calls));
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(extract_body(http_get_on(server.port(), "/credentials")) == "1");
	for (std::string_view headers:
		 {"Authorization: \r\n", "Cookie: \r\n", "Authorization: \r\nAuthorization: Bearer private\r\n"}) {
		auto const response = http_get_on(server.port(), "/credentials", headers);
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_body(response) == std::to_string(calls.load()));
		CHECK(extract_body(response) != "1");
	}
	auto const duplicate_cookie = http_get_on(server.port(), "/credentials", "Cookie: \r\nCookie: session=private\r\n");
	CHECK(duplicate_cookie.starts_with("HTTP/1.1 400"));
	CHECK(calls == 4);
	CHECK(extract_body(http_get_on(server.port(), "/credentials")) == "1");
}

TEST_CASE(
	"response_cache: forwards origin-only preconditions after warming entries") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/precondition", [&](conflux::http::RequestView const &req) {
		++calls;
		if (req.headers.count("if-match") != 0 || req.headers.count("if-unmodified-since") != 0) {
			return conflux::http::Response::text("failed", 412);
		}
		auto response = conflux::http::Response::text("cached");
		response.headers["ETag"] = "\"current\"";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(http_get_on(server.port(), "/precondition").starts_with("HTTP/1.1 200"));
	for (std::string_view headers:
		 {"If-Match: \"other\"\r\n",
		  "If-Unmodified-Since: Tue, 14 Nov 2023 22:13:20 GMT\r\n",
		  "If-Match: \"other\"\r\nIf-None-Match: \"current\"\r\n"}) {
		CHECK(http_get_on(server.port(), "/precondition", headers).starts_with("HTTP/1.1 412"));
	}
	CHECK(calls == 4);
}

TEST_CASE(
	"response_cache: request max-age constrains resident freshness") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/freshness", [&](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::to_string(++calls));
		response.headers["Age"] = "60";
		response.headers["Cache-Control"] = "max-age=300";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(extract_body(http_get_on(server.port(), "/freshness")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/freshness", "Cache-Control: max-age=120\r\n")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/freshness", "Cache-Control: max-age=30\r\n")) == "2");
	CHECK(calls == 2);
}

TEST_CASE(
	"response_cache: explicit expired and invalid Expires prevent reuse") {
	for (std::string_view expires: {"Tue, 14 Nov 2023 22:13:19 GMT", "0"}) {
		std::atomic<int> calls{};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get("/expires", [&](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::to_string(++calls));
			response.headers["Date"] = std::string{conflux::http::http_date_now()};
			response.headers["Expires"] = std::string{expires};
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(server.port(), "/expires")) == "1");
		CHECK(extract_body(http_get_on(server.port(), "/expires")) == "2");
	}
}

TEST_CASE(
	"response_cache: quoted extension values do not become cache directives") {
	struct Scenario {
		std::string_view control;
		std::chrono::seconds default_ttl;
		bool cached;
	};
	for (auto const scenario: std::array{
			 Scenario{						R"(extension="a, max-age=3600, b")",  std::chrono::seconds{0}, false},
			 Scenario{					  R"(extension="a\", max-age=3600, b")",  std::chrono::seconds{0}, false},
			 Scenario{                R"(extension="a, no-cache, b", max-age=60)",  std::chrono::seconds{0},  true},
			 Scenario{              R"(extension="a\", no-cache, b", max-age=60)",  std::chrono::seconds{0},  true},
			 Scenario{               R"(extension="a, max-age=0, b", max-age=60)",  std::chrono::seconds{0},  true},
			 Scenario{             R"(extension="a, max-age=3600, b", max-age=0)", std::chrono::seconds{60}, false},
			 Scenario{R"(extension="a\", max-age=3600, b", no-cache, max-age=60)", std::chrono::seconds{60}, false},
			 Scenario{      R"(extension="a, no-cache, b", no-store, max-age=60)", std::chrono::seconds{60}, false}
    }) {
		CAPTURE(scenario.control);
		std::atomic<int> calls{};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware({.default_ttl = scenario.default_ttl}));
		router.get("/quoted-policy", [&](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::to_string(++calls));
			response.headers["Cache-Control"] = scenario.control;
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(server.port(), "/quoted-policy")) == "1");
		CHECK(extract_body(http_get_on(server.port(), "/quoted-policy")) == (scenario.cached ? "1" : "2"));
		CHECK(calls == (scenario.cached ? 1 : 2));
	}
}

TEST_CASE(
	"response_cache: successful mutations invalidate same-origin named resources") {
	for (bool const deferred: {false, true}) {
		std::atomic<int> version{1};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get("/items/1", [&](conflux::http::RequestView const &) {
			return conflux::http::Response::text(std::to_string(version.load()));
		});
		router.post("/items/create", [&](conflux::http::RequestView const &req) {
			version.store(2);
			auto response = conflux::http::Response::text("created", 201);
			response.headers["Location"] = "../items/1";
			response.headers["Content-Location"] = std::format("http://{}/items/1", req.headers["host"]);
			if (!deferred) {
				return response;
			}
			auto ready = std::make_shared<conflux::http::DeferredResponse>();
			ready->complete(std::move(response));
			return conflux::http::Response::deferred(std::move(ready));
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto initial = http_get_on(server.port(), "/items/1");
		REQUIRE(initial.find("\r\n\r\n1") != std::string::npos);
		auto mutation = http_post_on(server.port(), "/items/create", "text/plain", "body", "");
		CHECK(mutation.starts_with("HTTP/1.1 201"));
		auto updated = http_get_on(server.port(), "/items/1");
		CHECK(updated.find("\r\n\r\n2") != std::string::npos);
	}
}

TEST_CASE(
	"response_cache: equivalent authority spellings share invalidation") {
	std::atomic<int> version{1};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/item", [&](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::to_string(version.load()));
	});
	router.put("/item", [&](conflux::http::RequestView const &) {
		++version;
		return conflux::http::Response::no_content();
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	for (auto const authority: {"EXAMPLE.COM", "example.com:80", "ExAmPlE.cOm:00080"}) {
		auto const before = extract_body(http_get_on_host(server.port(), "example.com", "/item"));
		LocalTcpClient client{server.port()};
		REQUIRE(
			client.send(
				std::format(
					"PUT /item HTTP/1.1\r\nHost: {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
					authority))
			> 0);
		CHECK(client.read_one_response().starts_with("HTTP/1.1 204"));
		auto const after = extract_body(http_get_on_host(server.port(), "example.com", "/item"));
		CHECK(after != before);
		CHECK(after == std::to_string(version.load()));
	}
}

TEST_CASE(
	"response_cache: quoted freshness and legacy cache directives") {
	std::atomic<int> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/policy", [&](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::to_string(++calls));
		response.headers["Age"] = "59";
		response.headers["Cache-Control"] = "max-age=\"300\", s-maxage=\"60\"";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(extract_body(http_get_on(server.port(), "/policy")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/policy", "Cache-Control: max-age=\"120\"\r\n")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/policy", "Cache-Control: min-fresh=\"30\"\r\n")) == "2");
	CHECK(extract_body(http_get_on(server.port(), "/policy", "Pragma: no-cache\r\n")) == "3");
	CHECK(
		extract_body(http_get_on(server.port(), "/policy", "Pragma: no-cache\r\nCache-Control: max-age=120\r\n"))
		== "1");
	CHECK(calls == 3);
}

TEST_CASE(
	"response_cache: maximal min-fresh bypasses a warm entry without duration overflow") {
	std::atomic<unsigned> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/fresh", [&](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::to_string(++calls));
		response.headers["Cache-Control"] = "max-age=3600";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	REQUIRE(extract_body(http_get_on(server.port(), "/fresh")) == "1");
	auto const response = http_get_on(server.port(), "/fresh", "Cache-Control: min-fresh=9223372036854775807\r\n");
	CHECK(extract_body(response) == "2");
	CHECK(extract_body(http_get_on(server.port(), "/fresh")) == "1");
}

TEST_CASE(
	"response_cache: only-if-cached never invokes the origin") {
	std::atomic<unsigned> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/cached", [&](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::to_string(++calls));
		response.headers["Cache-Control"] = "max-age=3600";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	CHECK(http_get_on(server.port(), "/cached", "Cache-Control: only-if-cached\r\n").starts_with("HTTP/1.1 504"));
	CHECK(calls == 0);
	REQUIRE(extract_body(http_get_on(server.port(), "/cached")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/cached", "Cache-Control: only-if-cached\r\n")) == "1");
	for (std::string_view const policy:
		 {"only-if-cached, no-cache", "only-if-cached, min-fresh=9223372036854775807", "only-if-cached, max-age=0"}) {
		CHECK(http_get_on(server.port(), "/cached", std::format("Cache-Control: {}\r\n", policy))
				  .starts_with("HTTP/1.1 504"));
	}
	CHECK(calls == 1);
}

TEST_CASE(
	"response_cache: case-sensitive response fields preserve HTTP freshness and Age semantics") {
	for (bool const expired: {false, true}) {
		std::atomic<int> calls{};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get("/casing", [&](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::to_string(++calls));
			response.headers = {
				{"date", std::string{conflux::http::http_date_now()}},
				{ "age",										 "7"}
            };
			if (expired) {
				response.headers["expires"] = "Thu, 01 Jan 1970 00:00:00 GMT";
			} else {
				response.headers["cache-control"] = "max-age=300";
			}
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(server.port(), "/casing")) == "1");
		auto const second = http_get_on(server.port(), "/casing");
		CHECK(extract_body(second) == (expired ? "2" : "1"));
		if (!expired) {
			CHECK(second.find("age: 7\r\n") == std::string::npos);
			CHECK(second.find("Age: 7\r\n") != std::string::npos);
		}
	}
}

TEST_CASE(
	"response_cache: terminal asynchronous GET responses cache variants and preserve HEAD and validators") {
	std::atomic<unsigned> calls{};
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get(
		"/async-cache",
		[&](conflux::http::RequestView const &req) -> conflux::work::root::Task<conflux::http::Response> {
			auto response = conflux::http::Response::text(std::format("{}:{}", req.headers["x-variant"], ++calls));
			response.headers["Vary"] = "X-Variant";
			response.headers["ETag"] = std::format("\"{}\"", req.headers["x-variant"]);
			co_return response;
		});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto head = [&](std::string_view variant) {
		LocalTcpClient client{server.port()};
		auto const request = std::format(
			"HEAD /async-cache HTTP/1.1\r\nHost: localhost\r\nX-Variant: {}\r\nConnection: close\r\n\r\n",
			variant);
		REQUIRE(client.send(request) == static_cast<ssize_t>(request.size()));
		return client.read_until_close();
	};
	auto const first_head = head("a");
	CHECK(first_head.starts_with("HTTP/1.1 200"));
	CHECK(extract_body(first_head).empty());
	REQUIRE(extract_body(http_get_on(server.port(), "/async-cache", "X-Variant: a\r\n")) == "a:2");
	CHECK(extract_body(http_get_on(server.port(), "/async-cache", "X-Variant: a\r\n")) == "a:2");
	REQUIRE(extract_body(http_get_on(server.port(), "/async-cache", "X-Variant: b\r\n")) == "b:3");
	CHECK(extract_body(http_get_on(server.port(), "/async-cache", "X-Variant: b\r\n")) == "b:3");
	auto const conditional = http_get_on(server.port(), "/async-cache", "X-Variant: a\r\nIf-None-Match: W/\"a\"\r\n");
	CHECK(conditional.starts_with("HTTP/1.1 304"));
	CHECK(extract_body(conditional).empty());
	auto const cached_head = head("b");
	CHECK(cached_head.starts_with("HTTP/1.1 200"));
	CHECK(cached_head.find("Content-Length: 3\r\n") != std::string::npos);
	CHECK(extract_body(cached_head).empty());
	CHECK(calls == 3);
}

TEST_CASE(
	"response_cache: pending asynchronous GET retains request fields for terminal Vary storage") {
	std::atomic<unsigned> calls{};
	auto pending = std::make_shared<conflux::http::DeferredResponse>();
	std::promise<void> started;
	auto reading_started = started.get_future();
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/pending-variant", [&](conflux::http::RequestView const &) {
		if (++calls == 1) {
			started.set_value();
			return conflux::http::Response::deferred(pending);
		}
		auto response = conflux::http::Response::text("different variant");
		response.headers["Vary"] = "X-Variant";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	LocalTcpClient reader{server.port()};
	std::string_view const request =
		"GET /pending-variant HTTP/1.1\r\nHost: localhost\r\nX-Variant: a\r\nX-Variant: b\r\nConnection: close\r\n\r\n";
	REQUIRE(reader.send(request) == static_cast<ssize_t>(request.size()));
	REQUIRE(reading_started.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
	auto response = conflux::http::Response::text("pending variant");
	response.headers["Vary"] = "X-Variant";
	pending->complete(std::move(response));
	REQUIRE(extract_body(reader.read_until_close()) == "pending variant");
	CHECK(
		extract_body(http_get_on(server.port(), "/pending-variant", "X-Variant: a\r\nX-Variant: b\r\n"))
		== "pending variant");
	CHECK(calls == 1);
	CHECK(
		extract_body(http_get_on(server.port(), "/pending-variant", "X-Variant: a\r\nX-Variant: c\r\n"))
		== "different variant");
	CHECK(calls == 2);
}

TEST_CASE(
	"response_cache: mutation prevents a pending asynchronous GET from restoring stale data") {
	std::atomic<unsigned> calls{};
	std::atomic<unsigned> version{};
	auto pending = std::make_shared<conflux::http::DeferredResponse>();
	std::promise<void> started;
	auto reading_started = started.get_future();
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/pending-cache", [&](conflux::http::RequestView const &) {
		if (++calls == 1) {
			started.set_value();
			return conflux::http::Response::deferred(pending);
		}
		return conflux::http::Response::text(std::to_string(version.load()));
	});
	router.post("/pending-cache", [&](conflux::http::RequestView const &) {
		++version;
		return conflux::http::Response::no_content();
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	LocalTcpClient reader{server.port()};
	std::string_view const request = "GET /pending-cache HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	REQUIRE(reader.send(request) == static_cast<ssize_t>(request.size()));
	REQUIRE(reading_started.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
	REQUIRE(http_post_on(server.port(), "/pending-cache", "text/plain", "").starts_with("HTTP/1.1 204"));
	pending->complete(conflux::http::Response::text("0"));
	CHECK(extract_body(reader.read_until_close()) == "0");
	CHECK(extract_body(http_get_on(server.port(), "/pending-cache")) == "1");
	CHECK(extract_body(http_get_on(server.port(), "/pending-cache")) == "1");
	CHECK(calls == 2);
}

TEST_CASE(
	"response_cache: terminal asynchronous response policy prevents storage") {
	for (std::string_view const policy: {"private", "no-store", "no-cache", "vary-star", "set-cookie", "error"}) {
		CAPTURE(policy);
		std::atomic<unsigned> calls{};
		conflux::http::Router router;
		router.use(conflux::http::response_cache_middleware());
		router.get(
			"/async-policy",
			[&](conflux::http::RequestView const &) -> conflux::work::root::Task<conflux::http::Response> {
				auto response = conflux::http::Response::text(std::to_string(++calls));
				if (policy == "vary-star") {
					response.headers["Vary"] = "*";
				} else if (policy == "set-cookie") {
					response.set_cookie("session", "private");
				} else if (policy == "error") {
					response.status = 503;
					response.status_text = "Service Unavailable";
				} else {
					response.headers["Cache-Control"] = std::string{policy};
				}
				co_return response;
			});
		ScopedTestServer server{mw_config(), std::move(router)};
		CHECK(extract_body(http_get_on(server.port(), "/async-policy")) == "1");
		CHECK(extract_body(http_get_on(server.port(), "/async-policy")) == "2");
		CHECK(calls == 2);
	}
}

TEST_CASE(
	"response_cache: case-sensitive request containers retain isolation and conditional semantics") {
	std::size_t calls = 0;
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/entry", [&](conflux::http::RequestView const &request) {
		auto response = conflux::http::Response::text(
			std::format(
				"{}|{}|{}|{}",
				request.headers.header_value("host"),
				request.headers.header_value("authorization"),
				request.headers.header_value("cookie"),
				++calls));
		response.headers["ETag"] = "\"entry\"";
		response.headers["Last-Modified"] = "Wed, 21 Oct 2015 07:28:00 GMT";
		return response;
	});
	router.post("/entry", [](conflux::http::RequestView const &) { return conflux::http::Response::no_content(); });
	conflux::http::OwnedRequest request;
	request.method = "GET";
	request.path = "/entry";
	request.headers = {
		{"Host", "first.test"}
    };
	CHECK_FALSE(request.headers.case_insensitive());
	CHECK(router.dispatch(request).text_body() == "first.test|||1");
	CHECK(router.dispatch(request).text_body() == "first.test|||1");
	request.headers = {
		{"Host", "second.test"}
    };
	CHECK(router.dispatch(request).text_body() == "second.test|||2");
	request.headers = {
		{		 "hOsT", "second.test"},
		{"Cache-Control",  "max-age=60"},
		{       "Pragma",    "no-cache"}
    };
	CHECK(router.dispatch(request).text_body() == "second.test|||2");
	for (std::string_view const name: {"Authorization", "Cookie", "If-Match", "If-Unmodified-Since"}) {
		CAPTURE(name);
		request.headers = {
			{           "Host", "first.test"},
			{std::string{name},    "private"}
        };
		auto const before = calls;
		CHECK(router.dispatch(request).status == 200);
		CHECK(router.dispatch(request).status == 200);
		CHECK(calls == before + 2);
	}
	request.headers = {
		{			 "Host",					"first.test"},
		{"If-Modified-Since", "Wed, 21 Oct 2015 07:28:00 GMT"}
    };
	CHECK(router.dispatch(request).status == 304);
	request.headers.append("If-None-Match", "\"other\"");
	CHECK(router.dispatch(request).status == 200);
	request.headers = {
		{"Host", "second.test"}
    };
	request.method = "POST";
	CHECK(router.dispatch(request).status == 204);
	request.method = "GET";
	auto const before = calls;
	CHECK(router.dispatch(request).text_body() == std::format("second.test|||{}", before + 1));
	CHECK(calls == before + 1);
	request.headers = {
		{"Host", "first.test"}
    };
	CHECK(router.dispatch(request).text_body() == "first.test|||1");
}

TEST_CASE(
	"response_cache: deferred mutation envelopes invalidate effective same-origin metadata targets") {
	struct InvalidationCase {
		std::string_view header;
		std::string_view destination;
		bool invalidates{};
	};
	std::array const cases{
		InvalidationCase{.header = "Location", .destination = "../items/1?view=full", .invalidates = true},
		InvalidationCase{
						 .header = "lOcAtIoN",
						 .destination = "http://LOCALHOST:00080/items/1?view=full",
						 .invalidates = true},
		InvalidationCase{.header = "Content-Location", .destination = "../items/1?view=full", .invalidates = true},
		InvalidationCase{.header = "cOnTeNt-LoCaTiOn", .destination = "/items/1?view=full", .invalidates = true},
		InvalidationCase{.header = "Location", .destination = "http://other.example/items/1?view=full"},
		InvalidationCase{.header = "lOcAtIoN", .destination = "//other.example/items/1?view=full"},
		InvalidationCase{.header = "Content-Location", .destination = "https://localhost/items/1?view=full"},
		InvalidationCase{.header = "cOnTeNt-LoCaTiOn", .destination = "http://localhost:81/items/1?view=full"}
    };
	for (auto const scenario: cases) {
		for (unsigned metadata_depth = 0; metadata_depth < 3; ++metadata_depth) {
			CAPTURE(scenario.header, scenario.destination, metadata_depth);
			auto version = std::make_shared<std::atomic<int>>(0);
			conflux::http::Router router;
			router.use(conflux::http::response_cache_middleware());
			for (std::string_view const path: {"/items/1", "/ignored"}) {
				router.get(path, [version](conflux::http::RequestView const &) {
					return conflux::http::Response::text(std::to_string(version->load()));
				});
			}
			router.post("/mutations/write", [version, scenario, metadata_depth](conflux::http::RequestView const &) {
				version->store(1);
				auto completed = conflux::http::Response::text("updated", 201);
				completed.headers
					[conflux::http::ascii_iequals(scenario.header, "location") ? "LOCATION" : "CONTENT-LOCATION"] =
					"/ignored";
				auto terminal = std::make_shared<conflux::http::DeferredResponse>();
				terminal->complete(std::move(completed));
				auto source = terminal;
				if (metadata_depth != 0) {
					auto intermediate = conflux::http::Response::deferred(std::move(terminal));
					intermediate.headers = {
						{std::string{scenario.header},
						 metadata_depth == 2 ? std::string{scenario.destination} : std::string{"/ignored"}}
                    };
					source = std::make_shared<conflux::http::DeferredResponse>();
					source->complete(std::move(intermediate));
				}
				auto envelope = conflux::http::Response::deferred(std::move(source));
				if (metadata_depth != 2) {
					envelope.headers = {
						{std::string{scenario.header}, std::string{scenario.destination}}
                    };
				}
				return envelope;
			});
			ScopedTestServer server{mw_config(), std::move(router)};
			for (unsigned attempt = 0; attempt < 2; ++attempt) {
				CHECK(extract_body(http_get_on(server.port(), "/items/1?view=full")) == "0");
				CHECK(extract_body(http_get_on(server.port(), "/ignored")) == "0");
				CHECK(extract_body(http_get_on_host(server.port(), "other.example", "/items/1?view=full")) == "0");
			}
			auto const mutation = http_post_on(server.port(), "/mutations/write", "text/plain", "body");
			REQUIRE(mutation.starts_with("HTTP/1.1 201"));
			CHECK(mutation.find(std::format("{}: {}\r\n", scenario.header, scenario.destination)) != std::string::npos);
			CHECK(extract_body(http_get_on(server.port(), "/items/1?view=full")) == (scenario.invalidates ? "1" : "0"));
			CHECK(extract_body(http_get_on(server.port(), "/ignored")) == "0");
			CHECK(extract_body(http_get_on_host(server.port(), "other.example", "/items/1?view=full")) == "0");
		}
	}
}

TEST_CASE(
	"response_cache: equivalent HTTP date forms preserve reuse and apparent Age",
	"[http.response-cache][review-regression]") {
	using namespace std::chrono;
	struct DateCase {
		std::string date;
		sys_seconds timestamp;
		seconds supplied_age{7};
		seconds lifetime{3600};
		bool reusable{};
		std::shared_ptr<std::atomic<int>> calls = std::make_shared<std::atomic<int>>(0);
	};
	std::vector<DateCase> cases;
	auto const now = floor<seconds>(system_clock::now());
	for (bool const fresh: {true, false}) {
		auto const timestamp = now - seconds{fresh ? 30 : 7200};
		std::array const dates{
			std::format("{:%a, %d %b %Y %T GMT}", timestamp),
			std::format("{:%A, %d-%b-%y %T GMT}", timestamp),
			std::format("{:%a %b %e %T %Y}", timestamp)};
		for (auto const &date: dates) {
			for (seconds const supplied_age: {seconds{7}, seconds{120}}) {
				cases.push_back(
					{.date = date, .timestamp = timestamp, .supplied_age = supplied_age, .reusable = fresh});
			}
		}
	}
	cases.push_back({.date = "not-an-http-date", .timestamp = now});
	auto const leap_second = sys_seconds{sys_days{year{2017} / January / 1}};
	auto const far_future = sys_seconds{sys_days{year{9999} / January / 1}};
	auto const far_past = sys_seconds{sys_days{year{1} / January / 1}};
	for (auto const date:
		 {"Sat, 31 Dec 2016 23:59:60 GMT", "Saturday, 31-Dec-16 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
		cases.push_back({.date = date, .timestamp = leap_second, .lifetime = seconds{1000000000000}, .reusable = true});
	}
	for (auto const date:
		 {"Fri, 01 Jan 9999 00:00:00 GMT", "Fri, 1 Jan 9999 00:00:00 GMT", "Fri Jan  1 00:00:00 9999"}) {
		cases.push_back({.date = date, .timestamp = far_future, .lifetime = seconds{1000000000000}, .reusable = true});
	}
	for (auto const date: {"Mon, 01 Jan 0001 00:00:00 GMT", "Mon Jan  1 00:00:00 0001"}) {
		cases.push_back({.date = date, .timestamp = far_past, .lifetime = seconds{1000000000000}, .reusable = true});
	}
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	for (std::size_t i = 0; i < cases.size(); ++i) {
		auto const scenario = cases[i];
		router.get(std::format("/date/{}", i), [scenario](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::format("{}", ++*scenario.calls));
			response.headers["Date"] = scenario.date;
			response.headers["Age"] = std::format("{}", scenario.supplied_age.count());
			response.headers["Cache-Control"] = std::format("max-age={}", scenario.lifetime.count());
			return response;
		});
	}
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::size_t i = 0; i < cases.size(); ++i) {
		auto const &scenario = cases[i];
		CAPTURE(scenario.date, scenario.supplied_age.count(), scenario.reusable);
		auto const path = std::format("/date/{}", i);
		auto const before = floor<seconds>(system_clock::now());
		auto const first = http_get_on(server.port(), path);
		auto const second = http_get_on(server.port(), path);
		auto const after = floor<seconds>(system_clock::now());
		REQUIRE(first.starts_with("HTTP/1.1 200"));
		REQUIRE(second.starts_with("HTTP/1.1 200"));
		CHECK(extract_body(first) == "1");
		CHECK(extract_body(second) == (scenario.reusable ? "1" : "2"));
		CHECK(scenario.calls->load() == (scenario.reusable ? 1 : 2));
		if (!scenario.reusable) {
			continue;
		}
		auto const start = second.find("\r\nAge: ");
		REQUIRE(start != std::string::npos);
		auto const end = second.find("\r\n", start + 7);
		REQUIRE(end != std::string::npos);
		seconds::rep observed_age{};
		auto const [parsed_end, error] = std::from_chars(second.data() + start + 7, second.data() + end, observed_age);
		REQUIRE(error == std::errc{});
		REQUIRE(parsed_end == second.data() + end);
		CHECK(observed_age >= std::max(scenario.supplied_age, before - scenario.timestamp).count());
		CHECK(observed_age <= (std::max(scenario.supplied_age, after - scenario.timestamp) + (after - before)).count());
	}
}
