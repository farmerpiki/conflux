#include <catch2/catch_test_macros.hpp>

import std;
import conflux.net.config;
import conflux.net.response_cache;
import conflux.net.router;
import conflux.work;
import conflux.tests.support;

using namespace conflux::tests;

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
