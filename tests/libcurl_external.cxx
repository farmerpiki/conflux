// libcurl external compatibility and stress tests.
// Plain TU — libcurl is C-header heavy, and test files avoid module-interface
// TU-local leakage.  See TRICKS.md #4.
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <conflux/detail/discard.hxx>
#include <cstdlib>
#include <curl/curl.h>
#include <poll.h>
#include <unistd.h>

import std;
import conflux.types;
import conflux.net.app;
import conflux.net.config;
import conflux.net.etag;
import conflux.net.http.realtime;
import conflux.net.http.static_files;
import conflux.net.router;
import conflux.net.response_cache;
import conflux.work;
import conflux.tests.external_support;
import conflux.tests.support;

namespace {

struct CurlGlobal {
	CurlGlobal() {
		CURLcode const rc = curl_global_init(CURL_GLOBAL_DEFAULT);
		if (rc != CURLE_OK) {
			throw std::runtime_error{std::format("curl_global_init failed: {}", curl_easy_strerror(rc))};
		}
	}
	~CurlGlobal() { curl_global_cleanup(); }
	CurlGlobal(CurlGlobal const &) = delete;
	CurlGlobal &operator =(CurlGlobal const &) = delete;
};

CurlGlobal const &curl_global() {
	static CurlGlobal const global;
	return global;
}

struct CurlSlist {
	curl_slist *ptr = nullptr;
	~CurlSlist() {
		if (ptr != nullptr) {
			curl_slist_free_all(ptr);
		}
	}
	CurlSlist(CurlSlist const &) = delete;
	CurlSlist &operator =(CurlSlist const &) = delete;
	CurlSlist() = default;
	void append(
		std::string const &value) {
		curl_slist *next = curl_slist_append(ptr, value.c_str());
		if (next == nullptr) {
			throw std::runtime_error{"curl_slist_append failed"};
		}
		ptr = next;
	}
};

struct CurlRequest {
	std::string url;
	std::string method{"GET"};
	std::string body;
	long http_version = CURL_HTTP_VERSION_NONE;
	long ssl_version = CURL_SSLVERSION_DEFAULT;
	bool insecure_tls = true;
	bool fresh_connect = false;
	bool forbid_reuse = false;
	std::optional<std::string> resolve;
	std::vector<std::string> headers{};
	bool pause_upload{};
};

struct CurlResponse {
	CURLcode code = CURLE_FAILED_INIT;
	long status = 0;
	std::string body;
	std::string headers;
	long http_version = 0;
	long ssl_verify_result = 0;
	long num_connects = 0;
	double total_time = 0.0;
};

[[nodiscard]] size_t curl_write_cb(
	char *data,
	size_t size,
	size_t nmemb,
	void *userdata) {
	auto *body = static_cast<std::string *>(userdata);
	std::size_t const n = size * nmemb;
	body->append(data, n);
	return n;
}

size_t curl_paused_upload_cb(
	char *buffer,
	size_t size,
	size_t count,
	void *userdata) {
	auto &sent = *static_cast<bool *>(userdata);
	if (!sent && size != 0 && count != 0) {
		buffer[0] = 'x';
		sent = true;
		return 1;
	}
	return CURL_READFUNC_PAUSE;
}

[[nodiscard]] std::string curl_error(
	CURLcode code) {
	return curl_easy_strerror(code);
}

[[nodiscard]] std::string bounded_preview(
	std::string_view value,
	std::size_t limit = 160) {
	if (value.size() <= limit) {
		return std::string{value};
	}
	return std::format("{}... <{} bytes omitted>", value.substr(0, limit), value.size() - limit);
}

void setopt(
	CURL *easy,
	CURLoption option,
	long value) {
	CURLcode const rc = curl_easy_setopt(easy, option, value);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt failed: {}", curl_error(rc))};
	}
}

void setopt(
	CURL *easy,
	CURLoption option,
	char const *value) {
	CURLcode const rc = curl_easy_setopt(easy, option, value);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt failed: {}", curl_error(rc))};
	}
}

void setopt_off(
	CURL *easy,
	CURLoption option,
	curl_off_t value) {
	CURLcode const rc = curl_easy_setopt(easy, option, value);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt failed: {}", curl_error(rc))};
	}
}

void setopt_write_cb(
	CURL *easy) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, curl_write_cb);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt write callback failed: {}", curl_error(rc))};
	}
}

void setopt_write_data(
	CURL *easy,
	std::string *body) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_WRITEDATA, body);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt write data failed: {}", curl_error(rc))};
	}
}

void setopt_resolve(
	CURL *easy,
	curl_slist *resolve) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_RESOLVE, resolve);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt resolve failed: {}", curl_error(rc))};
	}
}

[[maybe_unused]] void setopt_private(
	CURL *easy,
	void *value) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_PRIVATE, value);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt private failed: {}", curl_error(rc))};
	}
}

class CurlEasy {
	CURL *easy_ = nullptr;

public:
	CurlEasy() {
		(void)curl_global();
		easy_ = curl_easy_init();
		if (easy_ == nullptr) {
			throw std::runtime_error{"curl_easy_init failed"};
		}
	}
	~CurlEasy() {
		if (easy_ != nullptr) {
			curl_easy_cleanup(easy_);
		}
	}
	CurlEasy(CurlEasy const &) = delete;
	CurlEasy &operator =(CurlEasy const &) = delete;
	[[gnu::pure]] [[nodiscard]] CURL *get() const noexcept { return easy_; }

	[[nodiscard]] CurlResponse perform(
		CurlRequest const &req) {
		curl_easy_reset(easy_);
		CurlResponse resp;
		bool upload_sent{};
		CurlSlist resolve;
		CurlSlist headers;
		for (auto const &header: req.headers) {
			headers.append(header);
		}
		if (headers.ptr != nullptr) {
			auto const configured = curl_easy_setopt(easy_, CURLOPT_HTTPHEADER, headers.ptr);
			if (configured != CURLE_OK) {
				throw std::runtime_error{std::format("curl HTTPHEADER failed: {}", curl_error(configured))};
			}
		}
		if (req.resolve.has_value()) {
			resolve.append(*req.resolve);
			setopt_resolve(easy_, resolve.ptr);
		}

		setopt(easy_, CURLOPT_URL, req.url.c_str());
		setopt(easy_, CURLOPT_NOSIGNAL, 1L);
		setopt(easy_, CURLOPT_TIMEOUT_MS, 5000L);
		setopt(easy_, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
		setopt(easy_, CURLOPT_HTTP_VERSION, req.http_version);
		setopt(easy_, CURLOPT_SSLVERSION, req.ssl_version);
		setopt(easy_, CURLOPT_FRESH_CONNECT, req.fresh_connect ? 1L : 0L);
		setopt(easy_, CURLOPT_FORBID_REUSE, req.forbid_reuse ? 1L : 0L);
		if (req.insecure_tls) {
			setopt(easy_, CURLOPT_SSL_VERIFYPEER, 0L);
			setopt(easy_, CURLOPT_SSL_VERIFYHOST, 0L);
		}
		if (req.method == "HEAD") {
			setopt(easy_, CURLOPT_NOBODY, 1L);
		}
		if (req.method == "POST") {
			setopt(easy_, CURLOPT_POST, 1L);
			if (req.pause_upload) {
				auto const read_rc = curl_easy_setopt(easy_, CURLOPT_READFUNCTION, curl_paused_upload_cb);
				auto const data_rc = curl_easy_setopt(easy_, CURLOPT_READDATA, &upload_sent);
				if (read_rc != CURLE_OK || data_rc != CURLE_OK) {
					throw std::runtime_error{"curl upload callback setup failed"};
				}
			} else {
				setopt(easy_, CURLOPT_POSTFIELDS, req.body.c_str());
			}
			setopt_off(easy_, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
		}
		setopt_write_cb(easy_);
		setopt_write_data(easy_, &resp.body);
		auto const header_callback = curl_easy_setopt(easy_, CURLOPT_HEADERFUNCTION, curl_write_cb);
		auto const header_data = curl_easy_setopt(easy_, CURLOPT_HEADERDATA, &resp.headers);
		if (header_callback != CURLE_OK || header_data != CURLE_OK) {
			throw std::runtime_error{"curl response header callback setup failed"};
		}

		resp.code = curl_easy_perform(easy_);
		(void)curl_easy_getinfo(easy_, CURLINFO_RESPONSE_CODE, &resp.status);
		(void)curl_easy_getinfo(easy_, CURLINFO_HTTP_VERSION, &resp.http_version);
		(void)curl_easy_getinfo(easy_, CURLINFO_SSL_VERIFYRESULT, &resp.ssl_verify_result);
		(void)curl_easy_getinfo(easy_, CURLINFO_NUM_CONNECTS, &resp.num_connects);
		(void)curl_easy_getinfo(easy_, CURLINFO_TOTAL_TIME, &resp.total_time);
		return resp;
	}
};

class CurlMulti {
	CURLM *multi_ = nullptr;

public:
	CurlMulti() {
		(void)curl_global();
		multi_ = curl_multi_init();
		if (multi_ == nullptr) {
			throw std::runtime_error{"curl_multi_init failed"};
		}
	}
	~CurlMulti() {
		if (multi_ != nullptr) {
			curl_multi_cleanup(multi_);
		}
	}
	CurlMulti(CurlMulti const &) = delete;
	CurlMulti &operator =(CurlMulti const &) = delete;
	[[gnu::pure]] [[nodiscard]] CURLM *get() const noexcept { return multi_; }
};

#if CONFLUX_HAS_HTTP2 || (CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY))
[[nodiscard]] bool curl_feature(
	int bit) {
	auto const *info = curl_version_info(CURLVERSION_NOW);
	return info != nullptr && (info->features & bit) != 0;
}
#endif

#if CONFLUX_HAS_HTTP2
[[nodiscard]] bool curl_has_http2() {
	#ifdef CURL_VERSION_HTTP2
	return curl_feature(CURL_VERSION_HTTP2);
	#else
	return false;
	#endif
}
#endif

#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
[[nodiscard]] bool curl_has_http3() {
	#ifdef CURL_VERSION_HTTP3
	return curl_feature(CURL_VERSION_HTTP3);
	#else
	return false;
	#endif
}
#endif

[[nodiscard]] std::string http_url(
	std::uint16_t port,
	std::string_view path) {
	return std::format("http://127.0.0.1:{}{}", port, path);
}

[[nodiscard]] std::string https_url(
	std::uint16_t port,
	std::string_view path) {
	return std::format("https://127.0.0.1:{}{}", port, path);
}

#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
[[nodiscard]] std::string h3_url(
	std::uint16_t port,
	std::string_view path) {
	return std::format("https://localhost:{}{}", port, path);
}

[[nodiscard]] std::string localhost_resolve(
	std::uint16_t port) {
	return std::format("localhost:{}:127.0.0.1", port);
}
#endif

void require_ok(
	CurlResponse const &resp,
	long status,
	std::string_view body) {
	INFO(
		std::format(
			"curl={} {} status={} http_version={} verify={} connects={} time={} body_size={} body_preview={}",
			static_cast<int>(resp.code),
			curl_error(resp.code),
			resp.status,
			resp.http_version,
			resp.ssl_verify_result,
			resp.num_connects,
			resp.total_time,
			resp.body.size(),
			bounded_preview(resp.body)));
	REQUIRE(resp.code == CURLE_OK);
	REQUIRE(resp.status == status);
	REQUIRE(resp.body.size() == body.size());
	auto const mismatch = std::ranges::mismatch(resp.body, body);
	if (mismatch.in1 != resp.body.end()) {
		auto const offset = static_cast<std::size_t>(std::distance(resp.body.begin(), mismatch.in1));
		INFO(std::format("first body mismatch at byte {}", offset));
	}
	REQUIRE(mismatch.in1 == resp.body.end());
}

[[maybe_unused]] void require_contains(
	CurlResponse const &resp,
	long status,
	std::string_view needle) {
	INFO(
		std::format(
			"curl={} {} status={} http_version={} body_size={} body_preview={}",
			static_cast<int>(resp.code),
			curl_error(resp.code),
			resp.status,
			resp.http_version,
			resp.body.size(),
			bounded_preview(resp.body)));
	REQUIRE(resp.code == CURLE_OK);
	REQUIRE(resp.status == status);
	REQUIRE(resp.body.find(needle) != std::string::npos);
}

[[maybe_unused]] void require_forced_http_version(
	CurlResponse const &resp,
	long expected) {
	INFO(std::format("effective http_version={} expected={}", resp.http_version, expected));
	REQUIRE(resp.http_version == expected);
}

[[nodiscard]] conflux::http::Router make_matrix_router() {
	conflux::http::Router r = conflux::tests::make_external_test_router();
	r.sse("/events", [](conflux::http::OwnedRequest const &, std::shared_ptr<conflux::http::SseChannel> const &ch) {
		auto _ = ch->send("data: alpha\n\n");
		CONFLUX_DISCARD(ch->send("data: beta\n\n"));
		ch->close();
	});
	return r;
}

[[maybe_unused]] void run_basic_case_matrix(
	CurlEasy &curl,
	std::uint16_t port,
	long http_version,
	bool tls) {
	auto url = [&](std::string_view path) { return tls ? https_url(port, path) : http_url(port, path); };
	CurlRequest req;
	req.http_version = http_version;
	req.url = url("/ping");
	auto resp = curl.perform(req);
	require_ok(resp, 200, R"({"ok":true})");

	req.url = url("/hello/libcurl");
	resp = curl.perform(req);
	require_ok(resp, 200, "hello libcurl");

	req.url = url("/echo");
	req.method = "POST";
	req.body = "hello libcurl";
	resp = curl.perform(req);
	require_ok(resp, 200, "hello libcurl");

	req.method = "GET";
	req.body.clear();
	req.url = url("/does-not-exist");
	resp = curl.perform(req);
	INFO(
		std::format(
			"curl={} {} status={} body_size={} body={}",
			static_cast<int>(resp.code),
			curl_error(resp.code),
			resp.status,
			resp.body.size(),
			resp.body));
	REQUIRE(resp.code == CURLE_OK);
	REQUIRE(resp.status == 404);
}

#ifndef CONFLUX_LIBCURL_STRESS_ONLY

TEST_CASE(
	"ext/libcurl: HTTP/1.0 plain compatibility matrix") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	run_basic_case_matrix(curl, fx.port(), CURL_HTTP_VERSION_1_0, false);
}

TEST_CASE(
	"ext/libcurl: HTTP/1.1 plain compatibility matrix") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	run_basic_case_matrix(curl, fx.port(), CURL_HTTP_VERSION_1_1, false);
}

TEST_CASE(
	"ext/libcurl: TLS default ALPN compatibility matrix") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	run_basic_case_matrix(curl, fx.port(), CURL_HTTP_VERSION_NONE, true);
}

TEST_CASE(
	"ext/libcurl: TLS forced HTTP/1.1 compatibility matrix") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	run_basic_case_matrix(curl, fx.port(), CURL_HTTP_VERSION_1_1, true);
	auto resp = curl.perform(CurlRequest{.url = https_url(fx.port(), "/ping"), .http_version = CURL_HTTP_VERSION_1_1});
	require_ok(resp, 200, R"({"ok":true})");
	require_forced_http_version(resp, CURL_HTTP_VERSION_1_1);
}

	#if CONFLUX_HAS_HTTP2
TEST_CASE(
	"ext/libcurl: TLS forced HTTP/2 compatibility matrix") {
	if (!curl_has_http2()) {
		WARN("installed libcurl lacks HTTP/2 support");
		return;
	}
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	run_basic_case_matrix(curl, fx.port(), CURL_HTTP_VERSION_2_0, true);
	auto resp = curl.perform(CurlRequest{.url = https_url(fx.port(), "/ping"), .http_version = CURL_HTTP_VERSION_2_0});
	require_ok(resp, 200, R"({"ok":true})");
	require_forced_http_version(resp, CURL_HTTP_VERSION_2_0);
}
	#endif

	#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
TEST_CASE(
	"ext/libcurl: H3 forced GET /ping") {
	if (!curl_has_http3()) {
		WARN("installed libcurl lacks HTTP/3 support");
		return;
	}
	conflux::tests::Http3ServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	CurlRequest req;
	req.url = h3_url(fx.port(), "/ping");
	req.http_version = CURL_HTTP_VERSION_3ONLY;
	req.resolve = localhost_resolve(fx.port());
	auto resp = curl.perform(req);
	require_ok(resp, 200, R"({"ok":true})");
		#if defined(CURL_HTTP_VERSION_3)
	require_forced_http_version(resp, CURL_HTTP_VERSION_3);
		#else
	INFO("installed libcurl headers do not expose CURL_HTTP_VERSION_3");
		#endif
}
TEST_CASE(
	"ext/libcurl: H3 request parts and asynchronous routing") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	router.post("/parts", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(
			std::format(
				"{}|{}|{}|{}|{}",
				req.headers["host"],
				req.query["q"],
				req.form["value"],
				req.cookies["session"],
				req.remote_addr));
	});
	router.get("/async", [](conflux::http::OwnedRequest const &) -> conflux::work::root::Task<conflux::http::Response> {
		auto [task, source] = conflux::work::root::make_task_source<conflux::http::Response>();
		auto const _ = source.try_set_value(
			conflux::work::root::Success<conflux::http::Response>{conflux::http::Response::text("async")});
		return std::move(task);
	});
	router.get("/deferred", [](conflux::http::RequestView const &) {
		auto deferred = std::make_shared<conflux::http::DeferredResponse>();
		deferred->complete(conflux::http::Response::text("deferred"));
		return conflux::http::Response::deferred(std::move(deferred));
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/parts?q=query");
	request.method = "POST";
	request.body = "value=form";
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.headers = {"Content-Type: application/x-www-form-urlencoded", "Cookie: session=cookie"};
	auto const parts = curl.perform(request);
	require_ok(parts, 200, std::format("localhost:{}|query|form|cookie|127.0.0.1", server.port()));
	request.url = h3_url(server.port(), "/async");
	request.method = "GET";
	request.body.clear();
	request.headers.clear();
	require_ok(curl.perform(request), 200, "async");
	request.url = h3_url(server.port(), "/deferred");
	require_ok(curl.perform(request), 200, "deferred");
}

TEST_CASE(
	"ext/libcurl: H3 rejects oversized request fields and keeps connection usable") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.parser_limits.max_header_block_size = 512;
	conflux::tests::Http3ServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/ping");
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.headers = {"X-Large: " + std::string(1024, 'x')};
	auto const rejected = curl.perform(request);
	CHECK(rejected.code != CURLE_OK);
	request.headers.clear();
	require_ok(curl.perform(request), 200, R"({"ok":true})");
}

TEST_CASE(
	"ext/libcurl: H3 replenishes upload windows and completed stream credit") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.http3.max_stream_data = 32768;
	cfg.http3.max_conn_data = 49152;
	cfg.http3.max_streams_bidi = 4;
	conflux::http::Router router;
	router.post("/upload", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::to_string(req.body.size()));
	});
	router.get("/large", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::string(2 * 1024 * 1024, 'r'));
	});
	conflux::tests::Http3ServerFixture const server{cfg, std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/upload");
	request.method = "POST";
	request.body = std::string(128 * 1024, 'x');
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	for (int i = 0; i < 12; ++i) {
		auto const response = curl.perform(request);
		require_ok(response, 200, "131072");
		CHECK(response.num_connects == (i == 0 ? 1 : 0));
	}
	request.url = h3_url(server.port(), "/large");
	request.method = "GET";
	request.body.clear();
	auto const response = curl.perform(request);
	require_ok(response, 200, std::string(2 * 1024 * 1024, 'r'));
	CHECK(response.num_connects == 0);
}
TEST_CASE(
	"ext/libcurl: H3 canceled response leaves a multiplexed neighbor usable") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	conflux::http::Router router;
	router.get("/large", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text(std::string(2 * 1024 * 1024, 'r'));
	});
	router.get("/neighbor", [pool](conflux::http::RequestView const &) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([pending] {
				std::this_thread::sleep_for(std::chrono::milliseconds{50});
				pending->complete(conflux::http::Response::text("neighbor survived"));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(std::move(pending));
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	CurlMulti multi;
	REQUIRE(curl_multi_setopt(multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, 1L) == CURLM_OK);
	REQUIRE(curl_multi_setopt(multi.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, 1L) == CURLM_OK);
	std::array<CurlEasy, 2> handles;
	std::array<std::string, 2> urls{h3_url(server.port(), "/large"), h3_url(server.port(), "/neighbor")};
	std::string body;
	CurlSlist resolve;
	resolve.append(localhost_resolve(server.port()));
	struct AttachedHandles {
		CURLM *multi;
		std::vector<CURL *> handles;
		~AttachedHandles() {
			for (auto *handle: handles) {
				auto const rc = curl_multi_remove_handle(multi, handle);
				if (rc != CURLM_OK) {
					std::println("H3 cancellation test remove handle failed: {}", curl_multi_strerror(rc));
				}
			}
		}
	} attached{.multi = multi.get()};
	for (std::size_t index = 0; index < handles.size(); ++index) {
		auto *easy = handles[index].get();
		setopt(easy, CURLOPT_URL, urls[index].c_str());
		setopt(easy, CURLOPT_NOSIGNAL, 1L);
		setopt(easy, CURLOPT_TIMEOUT_MS, 5000L);
		setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_3ONLY);
		setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
		setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
		setopt(easy, CURLOPT_PIPEWAIT, 1L);
		setopt_resolve(easy, resolve.ptr);
		if (index == 0) {
			REQUIRE(
				curl_easy_setopt(
					easy,
					CURLOPT_WRITEFUNCTION,
					+[](char *, size_t, size_t, void *) -> size_t { return 0; })
				== CURLE_OK);
		} else {
			setopt_write_cb(easy);
			setopt_write_data(easy, &body);
		}
		REQUIRE(curl_multi_add_handle(multi.get(), easy) == CURLM_OK);
		attached.handles.push_back(easy);
	}
	std::array<CURLcode, 2> outcomes{CURLE_FAILED_INIT, CURLE_FAILED_INIT};
	std::size_t completed = 0;
	while (completed < handles.size()) {
		int running = 0;
		REQUIRE(curl_multi_perform(multi.get(), &running) == CURLM_OK);
		int remaining = 0;
		while (auto *message = curl_multi_info_read(multi.get(), &remaining)) {
			if (message->msg != CURLMSG_DONE) {
				continue;
			}
			auto const index = message->easy_handle == handles[0].get() ? std::size_t{0} : std::size_t{1};
			outcomes[index] = message->data.result;
			++completed;
		}
		if (completed < handles.size()) {
			int ready = 0;
			REQUIRE(curl_multi_poll(multi.get(), nullptr, 0, 100, &ready) == CURLM_OK);
		}
	}
	CHECK(outcomes[0] == CURLE_WRITE_ERROR);
	CHECK(outcomes[1] == CURLE_OK);
	CHECK(body == "neighbor survived");
	long connections = 0;
	for (auto const &handle: handles) {
		long count = 0;
		REQUIRE(curl_easy_getinfo(handle.get(), CURLINFO_NUM_CONNECTS, &count) == CURLE_OK);
		connections += count;
	}
	CHECK(connections == 1);
}

TEST_CASE(
	"ext/libcurl: H3 closed connections release admission slots") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.http3.idle_timeout_ms = 200;
	conflux::tests::Http3ServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/ping");
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.fresh_connect = true;
	request.forbid_reuse = true;
	for (int i = 0; i < 120; ++i) {
		require_ok(curl.perform(request), 200, R"({"ok":true})");
	}
}

TEST_CASE(
	"ext/libcurl: H3 incomplete uploads expire before client timeout") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.request_timeout_ms = 200;
	conflux::tests::Http3ServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/echo");
	request.method = "POST";
	request.body = "never-completed";
	request.pause_upload = true;
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	auto const response = curl.perform(request);
	CHECK(response.code != CURLE_OK);
	CHECK(response.code != CURLE_OPERATION_TIMEDOUT);
	CHECK(response.total_time < 2.0);
}

	#endif

TEST_CASE(
	"ext/libcurl: TLS forced versions GET /ping") {
	#if !defined(CURL_SSLVERSION_MAX_TLSv1_2)
	WARN("installed libcurl headers do not expose TLS max-version controls");
	return;
	#else
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	CurlRequest req;
	req.url = https_url(fx.port(), "/ping");
	req.http_version = CURL_HTTP_VERSION_1_1;
	req.ssl_version = CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_2;
	auto resp = curl.perform(req);
	require_ok(resp, 200, R"({"ok":true})");

		#if defined(CURL_SSLVERSION_TLSv1_3) && defined(CURL_SSLVERSION_MAX_TLSv1_3)
	req.ssl_version = CURL_SSLVERSION_TLSv1_3 | CURL_SSLVERSION_MAX_TLSv1_3;
	resp = curl.perform(req);
	require_ok(resp, 200, R"({"ok":true})");
		#else
	WARN("installed libcurl headers do not expose TLS 1.3 controls");
		#endif
	#endif
}

TEST_CASE(
	"ext/libcurl: HTTP and HTTPS same port") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	auto resp = curl.perform(CurlRequest{.url = http_url(fx.port(), "/ping"), .http_version = CURL_HTTP_VERSION_1_1});
	require_ok(resp, 200, R"({"ok":true})");
	resp = curl.perform(CurlRequest{.url = https_url(fx.port(), "/ping"), .http_version = CURL_HTTP_VERSION_1_1});
	require_ok(resp, 200, R"({"ok":true})");
}

TEST_CASE(
	"ext/libcurl: SSE short stream closes cleanly") {
	conflux::tests::HttpsServerFixture const fx{make_matrix_router()};
	CurlEasy curl;
	auto resp =
		curl.perform(CurlRequest{.url = https_url(fx.port(), "/events"), .http_version = CURL_HTTP_VERSION_1_1});
	require_ok(resp, 200, "data: alpha\n\ndata: beta\n\n");
}

TEST_CASE(
	"ext/libcurl: large static body over TLS") {
	char dir_template[] = "/tmp/conflux_libcurl_static_XXXXXX";
	char *const dir_ptr = ::mkdtemp(dir_template);
	REQUIRE(dir_ptr != nullptr);
	std::string const dir{dir_ptr};
	struct Cleanup {
		std::string path;
		~Cleanup() {
			std::error_code ec;
			(void)std::filesystem::remove_all(path, ec);
		}
	} cleanup{dir};
	std::string const body(256UL * 1024, 'L');
	{
		std::ofstream out{dir + "/large.bin", std::ios::binary};
		out << body;
	}

	conflux::http::Router router;
	router.serve_static("/static", dir);
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	CurlEasy curl;
	auto resp = curl.perform(
		CurlRequest{.url = https_url(fx.port(), "/static/large.bin"), .http_version = CURL_HTTP_VERSION_1_1});
	require_ok(resp, 200, body);
}

	#if CONFLUX_HAS_HTTP3
TEST_CASE(
	"ext/libcurl: H3 aggregate body budget rejects excess incomplete uploads and releases capacity") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.http3.max_buffered_body_bytes = 1;
	conflux::http::Router router;
	router.post("/body", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.body});
	});
	conflux::tests::Http3ServerFixture const server{cfg, std::move(router)};
	CurlMulti multi;
	REQUIRE(curl_multi_setopt(multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, 1L) == CURLM_OK);
	REQUIRE(curl_multi_setopt(multi.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, 1L) == CURLM_OK);
	std::array<CurlEasy, 3> handles;
	CurlSlist resolve;
	resolve.append(localhost_resolve(server.port()));
	std::string const url = h3_url(server.port(), "/body");
	std::array<bool, 2> sent{};
	std::string body;
	struct Attached {
		CURLM *multi;
		std::vector<CURL *> handles;
		~Attached() {
			for (auto *handle: handles) {
				auto const rc = curl_multi_remove_handle(multi, handle);
				if (rc != CURLM_OK) {
					std::println("H3 budget fixture remove failed: {}", curl_multi_strerror(rc));
				}
			}
		}
	} attached{.multi = multi.get()};
	for (std::size_t index = 0; index < handles.size(); ++index) {
		auto *easy = handles[index].get();
		setopt(easy, CURLOPT_URL, url.c_str());
		setopt(easy, CURLOPT_NOSIGNAL, 1L);
		setopt(easy, CURLOPT_TIMEOUT_MS, 4000L);
		setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_3ONLY);
		setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
		setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
		setopt(easy, CURLOPT_PIPEWAIT, 1L);
		setopt_resolve(easy, resolve.ptr);
		setopt_write_cb(easy);
		setopt_write_data(easy, &body);
		if (index < 2) {
			setopt(easy, CURLOPT_UPLOAD, 1L);
			setopt(easy, CURLOPT_CUSTOMREQUEST, "POST");
			setopt_off(easy, CURLOPT_INFILESIZE_LARGE, 2);
			REQUIRE(curl_easy_setopt(easy, CURLOPT_READFUNCTION, curl_paused_upload_cb) == CURLE_OK);
			REQUIRE(curl_easy_setopt(easy, CURLOPT_READDATA, &sent[index]) == CURLE_OK);
			REQUIRE(curl_multi_add_handle(multi.get(), easy) == CURLM_OK);
			attached.handles.push_back(easy);
		} else {
			setopt(easy, CURLOPT_POST, 1L);
			setopt(easy, CURLOPT_POSTFIELDS, "z");
			setopt_off(easy, CURLOPT_POSTFIELDSIZE_LARGE, 1);
		}
	}
	auto pump_done = [&](std::chrono::steady_clock::time_point deadline) -> std::optional<CURLcode> {
		while (std::chrono::steady_clock::now() < deadline) {
			int running{};
			REQUIRE(curl_multi_perform(multi.get(), &running) == CURLM_OK);
			int remaining{};
			while (auto *message = curl_multi_info_read(multi.get(), &remaining)) {
				if (message->msg == CURLMSG_DONE) {
					return message->data.result;
				}
			}
			int ready{};
			REQUIRE(curl_multi_poll(multi.get(), nullptr, 0, 50, &ready) == CURLM_OK);
		}
		return {};
	};
	auto const rejected = pump_done(std::chrono::steady_clock::now() + std::chrono::seconds{2});
	REQUIRE(rejected);
	CHECK(*rejected != CURLE_OK);
	CHECK(sent[0]);
	CHECK(sent[1]);
	for (auto *handle: attached.handles) {
		REQUIRE(curl_multi_remove_handle(multi.get(), handle) == CURLM_OK);
	}
	attached.handles.clear();
	body.clear();
	REQUIRE(curl_multi_add_handle(multi.get(), handles[2].get()) == CURLM_OK);
	attached.handles.push_back(handles[2].get());
	auto const completed = pump_done(std::chrono::steady_clock::now() + std::chrono::seconds{2});
	REQUIRE(completed);
	CHECK(*completed == CURLE_OK);
	CHECK(body == "z");
	long connections{};
	REQUIRE(curl_easy_getinfo(handles[2].get(), CURLINFO_NUM_CONNECTS, &connections) == CURLE_OK);
	CHECK(connections == 0);
}
TEST_CASE(
	"ext/libcurl: H3 mapped file bodies and range windows retain their owners") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	char directory[] = "/tmp/conflux_h3_mapped_XXXXXX";
	REQUIRE(::mkdtemp(directory) != nullptr);
	struct Cleanup {
		std::string path;
		~Cleanup() {
			std::error_code ec;
			auto const _ = std::filesystem::remove_all(path, ec);
		}
	} cleanup{directory};
	std::string const payload(2 * 1024 * 1024, 'm');
	{
		std::ofstream out{std::string{directory} + "/body.bin", std::ios::binary};
		out << payload;
		REQUIRE(out.good());
	}
	conflux::http::Router router;
	router.serve_static("/static", directory);
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/static/body.bin");
	request.resolve = localhost_resolve(server.port());
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	for (unsigned i = 0; i < 3; ++i) {
		require_ok(curl.perform(request), 200, payload);
	}
	request.headers = {"Range: bytes=100-1099"};
	require_ok(curl.perform(request), 206, payload.substr(100, 1000));
	request.method = "HEAD";
	request.headers.clear();
	auto const head = curl.perform(request);
	CHECK(head.code == CURLE_OK);
	CHECK(head.status == 200);
	CHECK(head.body.empty());
}
	#endif

#else // CONFLUX_LIBCURL_STRESS_ONLY

enum class TortureVersion {
	Default, // CTest-stable default: HTTP/1.1; opt into H2/H3/mixed with env.
	Http11,
	Http2,
	Http3,
	Mixed,
};

[[nodiscard]] unsigned env_uint(
	char const *name,
	unsigned fallback) {
	char const *raw = std::getenv(name);
	if (raw == nullptr || *raw == '\0') {
		return fallback;
	}
	char *end = nullptr;
	unsigned long const parsed = std::strtoul(raw, &end, 10);
	if (end == raw || *end != '\0') {
		return fallback;
	}
	return static_cast<unsigned>(parsed);
}

[[nodiscard]] bool env_bool(
	char const *name,
	bool fallback) {
	char const *raw = std::getenv(name);
	if (raw == nullptr || *raw == '\0') {
		return fallback;
	}
	return std::string_view{raw} == "1" || std::string_view{raw} == "true" || std::string_view{raw} == "on";
}

[[nodiscard]] TortureVersion env_version() {
	char const *raw = std::getenv("CONFLUX_CURL_TORTURE_HTTP_VERSION");
	std::string_view const value = raw == nullptr ? std::string_view{"default"} : std::string_view{raw};
	if (value == "1.1") {
		return TortureVersion::Http11;
	}
	if (value == "2") {
		return TortureVersion::Http2;
	}
	if (value == "3") {
		return TortureVersion::Http3;
	}
	if (value == "mixed") {
		return TortureVersion::Mixed;
	}
	return TortureVersion::Default;
}

[[nodiscard]] conflux::http::Router make_stress_router() {
	conflux::http::Router r = make_matrix_router();
	auto large = std::make_shared<std::string>(128UL * 1024, 'S');
	r.get("/static/large.bin", [large](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::text(*large);
	});
	return r;
}

struct ExpectedCurlRequest {
	CurlRequest request;
	long status = 200;
	std::string expected_body;
	std::optional<std::string> expected_contains;
};

[[nodiscard]] long picked_http_version(
	TortureVersion mode,
	unsigned i) {
	switch (mode) {
	case TortureVersion::Http11: return CURL_HTTP_VERSION_1_1;
	case TortureVersion::Http2 : return CURL_HTTP_VERSION_2_0;
	case TortureVersion::Mixed:
		if (i % 3U == 0U) {
			return CURL_HTTP_VERSION_NONE;
		}
	#if CONFLUX_HAS_HTTP2
		if (i % 3U == 1U || !curl_has_http2()) {
			return CURL_HTTP_VERSION_1_1;
		}
		return CURL_HTTP_VERSION_2_0;
	#else
		return CURL_HTTP_VERSION_1_1;
	#endif
	case TortureVersion::Default: return CURL_HTTP_VERSION_1_1;
	case TortureVersion::Http3  : return CURL_HTTP_VERSION_NONE;
	}
	return CURL_HTTP_VERSION_NONE;
}

[[nodiscard]] ExpectedCurlRequest make_expected_request(
	std::uint16_t port,
	unsigned i,
	TortureVersion version,
	bool fresh) {
	ExpectedCurlRequest out;
	out.request.http_version = picked_http_version(version, i);
	out.request.fresh_connect = fresh;
	out.request.forbid_reuse = fresh;

	if (version == TortureVersion::Http3) {
	#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
		out.request.url = h3_url(port, "/ping");
		out.request.http_version = CURL_HTTP_VERSION_3ONLY;
		out.request.resolve = localhost_resolve(port);
		out.expected_body = R"({"ok":true})";
	#else
		out.request.url = https_url(port, "/ping");
		out.expected_body = R"({"ok":true})";
	#endif
		return out;
	}

	switch (i % 5U) {
	case 0:
		out.request.url = https_url(port, "/ping");
		out.expected_body = R"({"ok":true})";
		break;
	case 1:
		out.request.url = https_url(port, "/hello/stress");
		out.expected_body = "hello stress";
		break;
	case 2:
		out.request.url = https_url(port, "/echo");
		out.request.method = "POST";
		out.request.body = "stress echo";
		out.expected_body = "stress echo";
		break;
	case 3:
		out.request.url = https_url(port, "/static/large.bin");
		out.expected_body = std::string(128UL * 1024, 'S');
		break;
	default:
		out.request.url = https_url(port, "/events");
		// SSE deliberately closes the connection after the terminating chunk.
		// Tell libcurl not to pool that easy handle afterwards so the next
		// sequential stress iteration never races a peer-side TLS close_notify.
		out.request.forbid_reuse = true;
		out.expected_contains = "data: alpha\n\n";
		break;
	}
	return out;
}

void require_expected(
	CurlResponse const &resp,
	ExpectedCurlRequest const &expected) {
	INFO(
		std::format(
			"curl={} {} status={} expected_status={} http_version={} body_size={} url={}",
			static_cast<int>(resp.code),
			curl_error(resp.code),
			resp.status,
			expected.status,
			resp.http_version,
			resp.body.size(),
			expected.request.url));
	REQUIRE(resp.code == CURLE_OK);
	REQUIRE(resp.status == expected.status);
	if (expected.expected_contains.has_value()) {
		REQUIRE(resp.body.find(*expected.expected_contains) != std::string::npos);
	} else {
		REQUIRE(resp.body == expected.expected_body);
	}
}

struct AbortAfter {
	std::size_t limit = 0;
	std::size_t seen = 0;
};

[[nodiscard]] size_t abort_after_cb(
	char *,
	size_t size,
	size_t nmemb,
	void *userdata) {
	auto *state = static_cast<AbortAfter *>(userdata);
	std::size_t const n = size * nmemb;
	if (state->seen + n > state->limit) {
		return 0;
	}
	state->seen += n;
	return n;
}

void setopt_abort_cb(
	CURL *easy) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, abort_after_cb);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt abort callback failed: {}", curl_error(rc))};
	}
}

void setopt_abort_data(
	CURL *easy,
	AbortAfter *state) {
	CURLcode const rc = curl_easy_setopt(easy, CURLOPT_WRITEDATA, state);
	if (rc != CURLE_OK) {
		throw std::runtime_error{std::format("curl_easy_setopt abort data failed: {}", curl_error(rc))};
	}
}

void require_torture_supported(
	TortureVersion version) {
	if (version == TortureVersion::Http2) {
	#if CONFLUX_HAS_HTTP2
		if (!curl_has_http2()) {
			SKIP("CONFLUX_CURL_TORTURE_HTTP_VERSION=2 requested, but libcurl lacks HTTP/2");
		}
	#else
		SKIP("CONFLUX_CURL_TORTURE_HTTP_VERSION=2 requested, but HTTP/2 is unavailable in this build");
	#endif
	}
	if (version == TortureVersion::Http3) {
	#if !CONFLUX_HAS_HTTP3 || !defined(CURL_HTTP_VERSION_3ONLY)
		SKIP("CONFLUX_CURL_TORTURE_HTTP_VERSION=3 requested, but HTTP/3 is unavailable in this build");
	#else
		if (!curl_has_http3()) {
			SKIP("CONFLUX_CURL_TORTURE_HTTP_VERSION=3 requested, but libcurl lacks HTTP/3");
		}
	#endif
	}
}

TEST_CASE(
	"ext/libcurl/stress: sequential requests") {
	unsigned const iters = env_uint("CONFLUX_CURL_TORTURE_ITERS", 1000U);
	bool const fresh = env_bool("CONFLUX_CURL_TORTURE_FRESH_CONNECT", true);
	TortureVersion const version = env_version();
	require_torture_supported(version);

	conflux::http::Router router = make_stress_router();
	#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
	if (version == TortureVersion::Http3) {
		conflux::tests::Http3ServerFixture const fx{std::move(router)};
		CurlEasy curl;
		for (unsigned i = 0; i < iters; ++i) {
			auto expected = make_expected_request(fx.port(), i, version, fresh);
			require_expected(curl.perform(expected.request), expected);
		}
		return;
	}
	#endif
	auto cfg = conflux::http::Config::test();
	cfg.direct_accept = false;
	conflux::tests::HttpsServerFixture const fx{cfg, std::move(router)};
	CurlEasy curl;
	for (unsigned i = 0; i < iters; ++i) {
		auto expected = make_expected_request(fx.port(), i, version, fresh);
		require_expected(curl.perform(expected.request), expected);
	}
}

TEST_CASE(
	"ext/libcurl/stress: parallel multi-interface mixed routes") {
	unsigned const iters = env_uint("CONFLUX_CURL_TORTURE_ITERS", 1000U);
	unsigned const concurrency = std::max(1U, env_uint("CONFLUX_CURL_TORTURE_CONCURRENCY", 32U));
	// Keep the default stress target on request handling/protocol behavior, not
	// libcurl's TLS connection cache. Set the env var to 0 when explicitly
	// probing keep-alive reuse behavior.
	bool const fresh = env_bool("CONFLUX_CURL_TORTURE_FRESH_CONNECT", true);
	TortureVersion const version = env_version();
	require_torture_supported(version);
	if (version == TortureVersion::Http3) {
		WARN(
			"multi-interface HTTP/3 stress is intentionally left to curl CLI smoke until local libcurl H3 support is "
			"stable");
		return;
	}

	auto cfg = conflux::http::Config::test();
	cfg.direct_accept = false;
	conflux::tests::HttpsServerFixture const fx{cfg, make_stress_router()};
	CurlMulti multi;
	struct Active {
		CURLM *multi = nullptr;
		CURL *easy = nullptr;
		bool added = false;
		std::unique_ptr<ExpectedCurlRequest> expected;
		std::string body;

		~Active() {
			if (easy == nullptr) {
				return;
			}
			if (added && multi != nullptr) {
				(void)curl_multi_remove_handle(multi, easy);
			}
			curl_easy_cleanup(easy);
		}
		Active() = default;
		Active(Active const &) = delete;
		Active &operator =(Active const &) = delete;
	};
	std::vector<std::unique_ptr<Active>> owned;
	owned.reserve(concurrency);
	auto add_one = [&](unsigned index) {
		auto active = std::make_unique<Active>();
		active->multi = multi.get();
		active->easy = curl_easy_init();
		REQUIRE(active->easy != nullptr);
		active->expected =
			std::make_unique<ExpectedCurlRequest>(make_expected_request(fx.port(), index, version, fresh));
		CurlRequest const &req = active->expected->request;
		setopt(active->easy, CURLOPT_URL, req.url.c_str());
		setopt(active->easy, CURLOPT_NOSIGNAL, 1L);
		setopt(active->easy, CURLOPT_TIMEOUT_MS, 5000L);
		setopt(active->easy, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
		setopt(active->easy, CURLOPT_HTTP_VERSION, req.http_version);
		setopt(active->easy, CURLOPT_SSL_VERIFYPEER, 0L);
		setopt(active->easy, CURLOPT_SSL_VERIFYHOST, 0L);
		setopt(active->easy, CURLOPT_FRESH_CONNECT, req.fresh_connect ? 1L : 0L);
		setopt(active->easy, CURLOPT_FORBID_REUSE, req.forbid_reuse ? 1L : 0L);
		if (req.method == "POST") {
			setopt(active->easy, CURLOPT_POST, 1L);
			setopt(active->easy, CURLOPT_POSTFIELDS, req.body.c_str());
			setopt_off(active->easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
		}
		setopt_write_cb(active->easy);
		setopt_write_data(active->easy, &active->body);
		setopt_private(active->easy, active.get());
		CURLMcode const add_rc = curl_multi_add_handle(multi.get(), active->easy);
		REQUIRE(add_rc == CURLM_OK);
		active->added = true;
		owned.push_back(std::move(active));
	};

	unsigned launched = 0;
	unsigned completed = 0;
	while (launched < iters && launched < concurrency) {
		add_one(launched++);
	}
	int running = 0;
	while (completed < iters) {
		CURLMcode const perform_rc = curl_multi_perform(multi.get(), &running);
		REQUIRE(perform_rc == CURLM_OK);
		int numfds = 0;
		CURLMcode const wait_rc = curl_multi_poll(multi.get(), nullptr, 0, 1000, &numfds);
		(void)numfds;
		REQUIRE(wait_rc == CURLM_OK);

		int queued = 0;
		while (CURLMsg *msg = curl_multi_info_read(multi.get(), &queued)) {
			if (msg->msg != CURLMSG_DONE) {
				continue;
			}
			char *private_raw = nullptr;
			CURLcode const info_rc = curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &private_raw);
			REQUIRE(info_rc == CURLE_OK);
			auto *active = reinterpret_cast<Active *>(private_raw);
			REQUIRE(active != nullptr);
			CurlResponse resp;
			resp.code = msg->data.result;
			resp.body = active->body;
			(void)curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &resp.status);
			(void)curl_easy_getinfo(msg->easy_handle, CURLINFO_HTTP_VERSION, &resp.http_version);
			require_expected(resp, *active->expected);
			CURLMcode const remove_rc = curl_multi_remove_handle(multi.get(), msg->easy_handle);
			REQUIRE(remove_rc == CURLM_OK);
			active->added = false;
			curl_easy_cleanup(msg->easy_handle);
			active->easy = nullptr;
			auto const found = std::ranges::find_if(owned, [&](std::unique_ptr<Active> const &candidate) {
				return candidate.get() == active;
			});
			REQUIRE(found != owned.end());
			owned.erase(found);
			++completed;
			if (launched < iters) {
				add_one(launched++);
			}
		}
	}
}

TEST_CASE(
	"ext/libcurl/stress: early-close client abort does not poison listener") {
	TortureVersion const version = env_version();
	if (version == TortureVersion::Http3) {
		WARN("early-close stress uses TLS/TCP; HTTP/3 remains covered by curl --http3-only smoke");
		return;
	}
	require_torture_supported(version);

	conflux::tests::HttpsServerFixture const fx{make_stress_router()};
	CurlEasy abort_curl;
	CURL *easy = abort_curl.get();
	curl_easy_reset(easy);
	AbortAfter abort{.limit = 64, .seen = 0};
	std::string const url = https_url(fx.port(), "/static/large.bin");
	setopt(easy, CURLOPT_URL, url.c_str());
	setopt(easy, CURLOPT_NOSIGNAL, 1L);
	setopt(easy, CURLOPT_TIMEOUT_MS, 5000L);
	setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
	setopt(easy, CURLOPT_HTTP_VERSION, picked_http_version(version, 0));
	setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
	setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
	setopt_abort_cb(easy);
	setopt_abort_data(easy, &abort);
	CURLcode const rc = curl_easy_perform(easy);
	REQUIRE(rc == CURLE_WRITE_ERROR);

	CurlEasy curl;
	auto expected = make_expected_request(fx.port(), 0, version, false);
	require_expected(curl.perform(expected.request), expected);
}

#endif // CONFLUX_LIBCURL_STRESS_ONLY

} // namespace

#if CONFLUX_HAS_HTTP2
TEST_CASE(
	"ext/libcurl: H2 expectation admission precedes request content") {
	if (!curl_has_http2()) {
		SKIP("installed libcurl lacks HTTP/2 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.request_timeout_ms = 300;
	conflux::tests::HttpsServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = https_url(server.port(), "/echo");
	request.method = "POST";
	request.body = "expected";
	request.http_version = CURL_HTTP_VERSION_2_0;
	request.headers = {"Expect: 100-continue"};
	auto const response = curl.perform(request);
	require_ok(response, 200, "expected");
	CHECK(response.headers.find("100") != std::string::npos);
	request.headers = {"Expect: unsupported"};
	auto const rejected = curl.perform(request);
	CHECK(rejected.status == 417);
}
#endif
#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
TEST_CASE(
	"ext/libcurl: transformed active deadlines wake and consume notifications across HTTP protocols") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	std::vector<long> versions{CURL_HTTP_VERSION_1_1, CURL_HTTP_VERSION_3ONLY};
	#if CONFLUX_HAS_HTTP2
	if (curl_has_http2()) {
		versions.push_back(CURL_HTTP_VERSION_2_0);
	}
	#endif
	for (auto const version: versions) {
		CAPTURE(version);
		auto source = std::make_shared<conflux::http::DeferredResponse>(std::chrono::seconds{5});
		std::shared_ptr<conflux::http::DeferredResponse> target;
		std::mutex target_mutex;
		conflux::http::Router router;
		router.use(
			[&target,
			 &target_mutex](conflux::http::RequestView const &request, conflux::http::Router::Handler const &next) {
				auto response = next(request);
				std::scoped_lock const lock{target_mutex};
				target = response.deferred_response_ptr();
				return response;
			});
		router.use(conflux::http::etag_middleware());
		router.use(conflux::http::etag_middleware());
		router.get("/shorten", [source](conflux::http::RequestView const &) {
			return conflux::http::Response::deferred(source);
		});
		auto cfg = conflux::http::Config::test();
		cfg.request_timeout_ms = 0;
		cfg.tls_sniff_timeout_ms = 0;
		conflux::tests::Http3ServerFixture const server{cfg, std::move(router)};
		bool consumed = false;
		bool still_pending = false;
		int poll_error = 0;
		std::chrono::steady_clock::time_point shortened_at{};
		std::jthread update{[&] {
			if (!conflux::tests::wait_until([&] {
					std::scoped_lock const lock{target_mutex};
					return target != nullptr;
				})) {
				return;
			}
			std::shared_ptr<conflux::http::DeferredResponse> pending;
			{
				std::scoped_lock const lock{target_mutex};
				pending = target;
			}
			source->set_deadline(std::chrono::steady_clock::now() + std::chrono::seconds{1});
			consumed = conflux::tests::wait_until(
				[&] {
					pollfd descriptor{pending->eventfd_fd(), POLLIN, 0};
					auto const result = ::poll(&descriptor, 1, 0);
					if (result < 0) {
						poll_error = errno;
						std::println("deferred notification poll failed: fd={}, errno={}", descriptor.fd, poll_error);
						return true;
					}
					return result == 0;
				},
				std::chrono::milliseconds{250});
			still_pending = !pending->is_ready();
			shortened_at = std::chrono::steady_clock::now();
			source->set_deadline(shortened_at + std::chrono::milliseconds{20});
		}};
		CurlEasy curl;
		CurlRequest request;
		request.url = version == CURL_HTTP_VERSION_3ONLY ? h3_url(server.port(), "/shorten") :
														   https_url(server.port(), "/shorten");
		request.resolve = localhost_resolve(server.port());
		request.http_version = version;
		auto const response = curl.perform(request);
		auto const completed_at = std::chrono::steady_clock::now();
		update.join();
		CHECK(response.code == CURLE_OK);
		CHECK(response.status == 504);
		CHECK(consumed);
		CHECK(poll_error == 0);
		CHECK(still_pending);
		CHECK(shortened_at != std::chrono::steady_clock::time_point{});
		CHECK(completed_at - shortened_at < std::chrono::milliseconds{500});
	}
}

TEST_CASE(
	"ext/libcurl: H3 expectation admission precedes request content") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.request_timeout_ms = 300;
	conflux::tests::Http3ServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/echo");
	request.method = "POST";
	request.body = "expected";
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.headers = {"Expect: 100-continue"};
	auto const response = curl.perform(request);
	require_ok(response, 200, "expected");
	CHECK(response.headers.find("100") != std::string::npos);
	request.headers = {"Expect: unsupported"};
	auto const rejected = curl.perform(request);
	CHECK(rejected.status == 417);
}
TEST_CASE(
	"ext/libcurl: H3 fallback replaces representation metadata") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	router.get("/unsupported", [](conflux::http::RequestView const &) {
		auto channel = std::make_shared<conflux::http::SseChannel>();
		auto response = conflux::http::Response::sse(channel);
		response.headers["Content-Encoding"] = "gzip";
		response.headers["ETag"] = "\"discarded\"";
		response.headers["Content-Range"] = "bytes 0-1/2";
		return response;
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/unsupported");
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	auto const response = curl.perform(request);
	require_ok(response, 501, "HTTP/3 does not support this response kind yet\n");
	CHECK(response.headers.find("gzip") == std::string::npos);
	CHECK(response.headers.find("discarded") == std::string::npos);
	CHECK(response.headers.find("bytes 0-1/2") == std::string::npos);
}
TEST_CASE(
	"ext/libcurl: H3 enforces per-field and target limits") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto cfg = conflux::http::Config::test();
	cfg.parser_limits.max_header_line_size = 128;
	cfg.parser_limits.max_request_line_size = 96;
	conflux::tests::Http3ServerFixture const server{cfg, make_matrix_router()};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/ping");
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.headers = {"X-Large: " + std::string(128, 'x')};
	CHECK(curl.perform(request).code != CURLE_OK);
	request.headers.clear();
	request.url = h3_url(server.port(), "/ping?" + std::string(100, 'x'));
	CHECK(curl.perform(request).code != CURLE_OK);
	request.url = h3_url(server.port(), "/ping");
	require_ok(curl.perform(request), 200, R"({"ok":true})");
}
#endif

#if CONFLUX_HAS_HTTP3
TEST_CASE(
	"ext/libcurl: zero body caps reject payloads across HTTP protocols") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto invoked = std::make_shared<std::atomic<int>>(0);
	conflux::http::Router router;
	router.post("/body", [invoked](conflux::http::RequestView const &) {
		++*invoked;
		return conflux::http::Response::text("accepted");
	});
	auto cfg = conflux::http::Config::test();
	cfg.max_body_size = 0;
	cfg.http3.max_body_size = 0;
	conflux::tests::Http3ServerFixture const server{cfg, std::move(router)};
	for (long version: {CURL_HTTP_VERSION_1_1, CURL_HTTP_VERSION_2TLS, CURL_HTTP_VERSION_3ONLY}) {
		for (bool omit_length: {false, true}) {
			CAPTURE(version, omit_length);
			CurlEasy curl;
			CurlRequest request;
			request.url =
				version == CURL_HTTP_VERSION_3ONLY ? h3_url(server.port(), "/body") : https_url(server.port(), "/body");
			request.resolve = localhost_resolve(server.port());
			request.http_version = version;
			request.method = "POST";
			request.body = "x";
			if (omit_length) {
				request.headers.push_back("Content-Length:");
				if (version == CURL_HTTP_VERSION_1_1) {
					request.headers.push_back("Transfer-Encoding: chunked");
				}
			}
			auto const response = curl.perform(request);
			CHECK(response.code != CURLE_OPERATION_TIMEDOUT);
			CHECK(response.status != 200);
			CHECK(invoked->load() == 0);
		}
	}
}
TEST_CASE(
	"ext/libcurl: header lookup casing is consistent across HTTP protocols") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(
			std::format("{}|{}", request.headers["Authorization"], request.headers["Content-Type"]));
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	for (long version: {CURL_HTTP_VERSION_1_1, CURL_HTTP_VERSION_2TLS, CURL_HTTP_VERSION_3ONLY}) {
		CurlEasy curl;
		CurlRequest request;
		request.url = version == CURL_HTTP_VERSION_3ONLY ? h3_url(server.port(), "/headers") :
														   https_url(server.port(), "/headers");
		request.resolve = localhost_resolve(server.port());
		request.http_version = version;
		request.headers = {"authorization: Bearer x", "content-type: text/plain"};
		require_ok(curl.perform(request), 200, "Bearer x|text/plain");
	}
}

TEST_CASE(
	"ext/libcurl: replaced response header containers retain HTTP field semantics") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("wire");
		response.headers = {
			{ "content-type",              "application/json"},
			{         "date", "Sun, 06 Nov 1994 08:49:37 GMT"},
			{   "Connection",                 "X-Private-One"},
			{   "connection",                 "X-Private-Two"},
			{"X-Private-One",                    "secret-one"},
			{"X-Private-Two",                    "secret-two"},
			{     "X-Public",                      "retained"}
        };
		return response;
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	for (long version: {CURL_HTTP_VERSION_1_1, CURL_HTTP_VERSION_2TLS, CURL_HTTP_VERSION_3ONLY}) {
		CurlEasy curl;
		CurlRequest request;
		request.url = version == CURL_HTTP_VERSION_3ONLY ? h3_url(server.port(), "/headers") :
														   https_url(server.port(), "/headers");
		request.resolve = localhost_resolve(server.port());
		request.http_version = version;
		auto const response = curl.perform(request);
		require_ok(response, 200, "wire");
		CHECK(response.headers.find("application/json") != std::string::npos);
		CHECK(response.headers.find("Sun, 06 Nov 1994 08:49:37 GMT") != std::string::npos);
		CHECK(response.headers.find("secret-one") == std::string::npos);
		CHECK(response.headers.find("secret-two") == std::string::npos);
		CHECK(response.headers.find("retained") != std::string::npos);
	}
}
#endif

#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
TEST_CASE(
	"ext/libcurl: H3 duplicate Content-Type rejects before dispatch and split Cookies join") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	auto calls = std::make_shared<std::atomic<unsigned>>(0);
	router.post("/fields", [calls](conflux::http::RequestView const &req) {
		calls->fetch_add(1);
		return conflux::http::Response::text(
			std::string{req.cookies["first"]} + ":" + std::string{req.cookies["second"]});
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/fields");
	request.method = "POST";
	request.body = "x";
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	request.headers = {"Content-Type: text/plain", "content-type: application/x-www-form-urlencoded"};
	auto const rejected = curl.perform(request);
	CHECK(rejected.status == 0);
	CHECK(calls->load() == 0);
	request.body.clear();
	request.headers = {"Cookie: first=one", "cookie: second=two"};
	require_ok(curl.perform(request), 200, "one:two");
	CHECK(calls->load() == 1);
}
#endif

#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
TEST_CASE(
	"ext/libcurl: bodyless responses omit content digests across HTTP protocols") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	conflux::http::Router router;
	router.use(conflux::http::response_cache_middleware());
	router.get("/{name}", [](conflux::http::RequestView const &request) {
		auto response = conflux::http::Response::text("abc");
		response.headers["Content-Digest"] = "sha-256=:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=:";
		response.headers["Repr-Digest"] = "sha-256=:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=:";
		response.headers["ETag"] = "\"abc\"";
		response.headers["Cache-Control"] = request.params["name"] == "direct" ? "no-store" : "max-age=300";
		return response;
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	for (long version: {CURL_HTTP_VERSION_1_1, CURL_HTTP_VERSION_2TLS, CURL_HTTP_VERSION_3ONLY}) {
		for (std::string_view path: {"/cached", "/direct"}) {
			CurlEasy curl;
			CurlRequest request;
			request.url =
				version == CURL_HTTP_VERSION_3ONLY ? h3_url(server.port(), path) : https_url(server.port(), path);
			request.resolve = localhost_resolve(server.port());
			request.http_version = version;
			auto const first = curl.perform(request);
			require_ok(first, 200, "abc");
			request.method = "HEAD";
			auto response = curl.perform(request);
			CHECK(response.status == 200);
			CHECK(response.body.empty());
			std::ranges::transform(response.headers, response.headers.begin(), [](unsigned char c) {
				return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
			});
			CHECK(response.headers.find("content-digest:") == std::string::npos);
			CHECK(response.headers.find("repr-digest:") != std::string::npos);
			if (path == "/cached") {
				request.method = "GET";
				request.headers = {"If-None-Match: \"abc\""};
				response = curl.perform(request);
				CHECK(response.status == 304);
				CHECK(response.body.empty());
				std::ranges::transform(response.headers, response.headers.begin(), [](unsigned char c) {
					return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
				});
				CHECK(response.headers.find("content-digest:") == std::string::npos);
				CHECK(response.headers.find("repr-digest:") != std::string::npos);
			}
		}
	}
}
#endif

TEST_CASE(
	"ext/libcurl: delivered upload chunks survive producer rejection until the next read") {
	for (bool const limit_rejection: {false, true}) {
		CAPTURE(limit_rejection);
		auto [gate, source] = conflux::work::root::make_task_source<int>();
		std::atomic_bool delivered{};
		std::atomic_bool preserved{};
		std::atomic<int> observed{-1};
		std::atomic_bool finished{};
		auto app = conflux::http::App::default_server();
		app.post(
			   "/upload",
			   [&](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
				   auto first = co_await body.read();
				   if (!first || !*first) {
					   finished.store(true, std::memory_order_release);
					   co_return conflux::http::Response::internal_error();
				   }
				   auto const borrowed = (*first)->text_view();
				   delivered.store(true, std::memory_order_release);
				   auto const _ = co_await std::move(gate);
				   preserved.store(
					   !borrowed.empty() && borrowed == std::string_view{"abc"}.substr(0, borrowed.size()),
					   std::memory_order_release);
				   auto next = co_await body.read();
				   if (!next) {
					   observed.store(static_cast<int>(next.error().kind), std::memory_order_release);
				   }
				   finished.store(true, std::memory_order_release);
				   co_return conflux::http::Response::text("finished");
			   })
			.max_body_size(3);
		auto cfg = conflux::http::Config::test();
		cfg.request_timeout_ms = 5000;
		conflux::tests::ScopedTestServer const server{cfg, std::move(conflux::http::router(app))};
		conflux::tests::LocalTcpClient client{server.port()};
		client.set_recv_timeout(std::chrono::seconds{2});
		REQUIRE(
			client.send(
				"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
				"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n3\r\nabc\r\n")
			> 0);
		bool const received = conflux::tests::wait_until(
			[&] { return delivered.load(std::memory_order_acquire); },
			std::chrono::seconds{2});
		std::string response;
		if (received) {
			auto const suffix =
				limit_rejection ? std::string_view{"1\r\nd\r\n0\r\n\r\n"} : std::string_view{"invalid\r\n"};
			CHECK(client.send(suffix) == static_cast<ssize_t>(suffix.size()));
			response = client.read_one_response();
		}
		auto const released = source.try_set_value(conflux::work::root::Success<int>{0});
		CHECK(released);
		CHECK(received);
		CHECK(response.starts_with(limit_rejection ? "HTTP/1.1 413" : "HTTP/1.1 400"));
		bool const completed = conflux::tests::wait_until(
			[&] { return finished.load(std::memory_order_acquire); },
			std::chrono::seconds{2});
		CHECK(completed);
		CHECK(preserved.load(std::memory_order_acquire));
		auto const expected = limit_rejection ? conflux::http::UploadErrorKind::body_too_large :
												conflux::http::UploadErrorKind::malformed_body;
		CHECK(observed.load(std::memory_order_acquire) == static_cast<int>(expected));
	}
}

#if CONFLUX_HAS_HTTP3 && defined(CURL_HTTP_VERSION_3ONLY)
TEST_CASE(
	"ext/libcurl: H3 nested deferred responses keep multi-window uploads readable") {
	if (!curl_has_http3()) {
		SKIP("installed libcurl lacks HTTP/3 support");
	}
	auto inner = std::make_shared<conflux::http::Router>();
	inner->add_upload_context_with_timeout(
		"POST",
		"/upload",
		std::make_shared<std::chrono::milliseconds>(2000),
		[](conflux::http::RequestView,
		   conflux::http::RequestContext const &context) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody body{context.upload_body};
			std::uint64_t received{};
			bool valid = true;
			while (true) {
				auto next = co_await body.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				auto const text = (*next)->text_view();
				valid = valid && std::ranges::all_of(text, [](char byte) { return byte == 'x'; });
				received += text.size();
			}
			co_return conflux::http::Response::text(std::format("{}:{}", received, valid));
		});
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/upload",
		nullptr,
		[inner](conflux::http::RequestView request, conflux::http::RequestContext const &context)
			-> conflux::work::Task<conflux::http::Response> {
			auto response = inner->dispatch_context(request, context);
			co_return response ? std::move(*response) : conflux::http::Response::internal_error();
		});
	auto cfg = conflux::http::Config::test();
	cfg.http3.max_stream_data = 32768;
	cfg.http3.max_conn_data = 49152;
	conflux::tests::Http3ServerFixture const server{cfg, std::move(router)};
	CurlEasy curl;
	CurlRequest request;
	request.url = h3_url(server.port(), "/upload");
	request.method = "POST";
	request.body = std::string(128 * 1024, 'x');
	request.http_version = CURL_HTTP_VERSION_3ONLY;
	request.resolve = localhost_resolve(server.port());
	require_ok(curl.perform(request), 200, "131072:true");
}
#endif
