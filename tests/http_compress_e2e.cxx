#include <catch2/catch_test_macros.hpp>

#include <zlib.h>

import std;
import conflux.net.compress;
import conflux.net.config;
import conflux.net.http.types;
import conflux.net.cors;
import conflux.net.router;
import conflux.tests.support;
import conflux.work;

using conflux::http::Config;
using namespace conflux::tests;

namespace {

std::uint16_t g_codec_port = 0;
void ensure_codec_server() {
	static std::once_flag once;
	std::call_once(once, [] {
		Config const cfg{.port = 0, .rings = 1};
		conflux::http::Router router;
		router.use(conflux::http::compress_middleware({.min_body_size = 0}));
		router.get("/data", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text(std::string(512, 'A'));
		});
		router.get("/vary", [](conflux::http::OwnedRequest const &) {
			auto r = conflux::http::Response::text(std::string(512, 'A'));
			r.headers["Vary"] = "X-Test";
			return r;
		});
		g_codec_port = test_servers().start(cfg, std::move(router));
	});
}

std::uint16_t g_default_compress_port = 0;
void ensure_default_compress_server() {
	static std::once_flag once;
	std::call_once(once, [] {
		Config const cfg{.port = 0, .rings = 1};
		conflux::http::Router router;
		router.use(conflux::http::compress_middleware());
		router.get("/big", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::html(std::string(512, 'A'));
		});
		router.get("/small", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::html("hi"); });
		router.get("/bin", [](conflux::http::OwnedRequest const &) {
			conflux::http::Response r;
			r.status = 200;
			r.status_text = "OK";
			r.content_type = "application/octet-stream";
			r.set_text_body(std::string(512, '\x00'));
			return r;
		});
		g_default_compress_port = test_servers().start(cfg, std::move(router));
	});
}

std::uint16_t g_cors_compress_port = 0;
void ensure_cors_compress_server() {
	static std::once_flag once;
	std::call_once(once, [] {
		Config const cfg{.port = 0, .rings = 1};
		conflux::http::Router router;
		router.use(conflux::http::cors_middleware({.allowed_origins = {"https://test.example"}}));
		router.use(conflux::http::compress_middleware({.min_body_size = 0}));
		router.get("/big", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text(std::string(512, 'A'));
		});
		g_cors_compress_port = test_servers().start(cfg, std::move(router));
	});
}

std::string extract_header(
	std::string_view resp,
	std::string_view name) {
	auto needle = std::string{name} + ": ";
	auto pos = resp.find(needle);
	if (pos == std::string_view::npos) {
		return {};
	}
	pos += needle.size();
	auto end = resp.find("\r\n", pos);
	if (end == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos, end - pos)};
}

std::string head_compressed_on(
	std::uint16_t port,
	std::string_view path,
	std::string_view extra_headers) {
	LocalTcpClient const client{port};
	auto const request =
		std::format("HEAD {} HTTP/1.1\r\nHost: localhost\r\n{}Connection: close\r\n\r\n", path, extra_headers);
	auto const sent = client.send(request);
	REQUIRE(sent >= 0);
	REQUIRE(static_cast<std::size_t>(sent) == request.size());
	return client.read_until_close();
}

std::string gzip_decompress(
	std::string_view compressed) {
	z_stream zs{};
	if (inflateInit2(&zs, 15 | 16) != Z_OK) {
		return {};
	}
	zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(compressed.data()));
	zs.avail_in = static_cast<uInt>(compressed.size());

	std::string out;
	std::array<char, 4096> chunk{};
	int rc = Z_OK;
	while (rc == Z_OK) {
		zs.next_out = reinterpret_cast<Bytef *>(chunk.data());
		zs.avail_out = static_cast<uInt>(chunk.size());
		rc = inflate(&zs, Z_NO_FLUSH);
		out.append(chunk.data(), chunk.size() - zs.avail_out);
	}
	inflateEnd(&zs);
	return rc == Z_STREAM_END ? out : std::string{};
}

} // namespace

TEST_CASE(
	"compress: large body with Accept-Encoding gzip is compressed") {
	ensure_default_compress_server();
	auto resp = http_get_on(g_default_compress_port, "/big", "Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Content-Encoding: gzip") != std::string::npos);
	REQUIRE(resp.find("Vary: Accept-Encoding") != std::string::npos);
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	auto body = resp.substr(hdr_end + 4);
	auto decompressed = gzip_decompress(body);
	REQUIRE(decompressed == std::string(512, 'A'));
}

TEST_CASE(
	"compress: large body without Accept-Encoding is not compressed") {
	ensure_default_compress_server();
	auto resp = http_get_on(g_default_compress_port, "/big");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Content-Encoding: gzip") == std::string::npos);
}

TEST_CASE(
	"compress: body smaller than min_body_size is not compressed") {
	ensure_default_compress_server();
	auto resp = http_get_on(g_default_compress_port, "/small", "Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Content-Encoding: gzip") == std::string::npos);
}

TEST_CASE(
	"compress: non-compressible MIME type is not compressed") {
	ensure_default_compress_server();
	auto resp = http_get_on(g_default_compress_port, "/bin", "Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("Content-Encoding: gzip") == std::string::npos);
}

TEST_CASE(
	"compress negotiation header: brotli is ignored for dynamic responses") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: br, gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress negotiation header: zstd accepted when client prefers it") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: zstd;q=1, gzip;q=0.5\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_ZSTD
	REQUIRE(resp.find("Content-Encoding: zstd\r\n") != std::string::npos);
#elif CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress negotiation header: gzip returned when only gzip offered") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress negotiation header: Accept-Encoding token matching is case-insensitive") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: GZip;Q=1\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress: appends Accept-Encoding to existing Vary") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/vary", "Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Vary: X-Test, Accept-Encoding\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Vary: X-Test\r\n") != std::string::npos);
#endif
}

TEST_CASE(
	"compress negotiation header: q=0 exclusion: gzip;q=0 gives zstd") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: gzip;q=0, zstd\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_ZSTD
	REQUIRE(resp.find("Content-Encoding: zstd\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress: backend names expose stable labels") {
	CHECK(conflux::http::gzip_backend_name(conflux::http::GzipBackend::auto_select) == "auto");
	CHECK(conflux::http::gzip_backend_name(conflux::http::GzipBackend::zlib) == "zlib");
	CHECK(conflux::http::gzip_backend_name(conflux::http::GzipBackend::libdeflate) == "libdeflate");
	CHECK(conflux::http::gzip_backend_name(conflux::http::GzipBackend::zlib_ng) == "zlib-ng");
	CHECK(conflux::http::gzip_backend_name(conflux::http::GzipBackend::isa_l) == "isa-l");
}

TEST_CASE(
	"compress negotiation header: wildcard * selects preferred dynamic codec") {
	ensure_codec_server();
	auto resp = http_get_on(g_codec_port, "/data", "Accept-Encoding: *\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
#if CONFLUX_HAS_COMPRESS && CONFLUX_HAS_ZSTD
	if (conflux::http::current_dynamic_encoding_preference() == conflux::http::DynamicEncodingPreference::gzip_first) {
		REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
	} else {
		REQUIRE(resp.find("Content-Encoding: zstd\r\n") != std::string::npos);
	}
#elif CONFLUX_HAS_ZSTD
	REQUIRE(resp.find("Content-Encoding: zstd\r\n") != std::string::npos);
#elif CONFLUX_HAS_COMPRESS
	REQUIRE(resp.find("Content-Encoding: gzip\r\n") != std::string::npos);
#else
	REQUIRE(resp.find("Content-Encoding:") == std::string::npos);
#endif
}

TEST_CASE(
	"compress+cors: Vary header accumulates both Origin and Accept-Encoding") {
	ensure_cors_compress_server();
	auto resp = http_get_on(
		g_cors_compress_port,
		"/big",
		"Origin: https://test.example\r\n"
		"Accept-Encoding: gzip\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto vary = extract_header(resp, "Vary");
	REQUIRE(vary.find("Origin") != std::string::npos);
	REQUIRE(vary.find("Accept-Encoding") != std::string::npos);
}

TEST_CASE(
	"compress: existing content coding is preserved without recompression") {
	conflux::http::Router router;
	router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	router.get("/encoded", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text(std::string(512, 'A'));
		response.headers["Content-Encoding"] = "custom";
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const response = http_get_on(server.port(), "/encoded", "Accept-Encoding: gzip\r\n");
	CHECK(response.find("Content-Encoding: custom\r\n") != std::string::npos);
	CHECK(response.ends_with(std::string(512, 'A')));
}

TEST_CASE(
	"compress: identity responses preserve encoding variation") {
	ensure_codec_server();
	auto const response = http_get_on(g_codec_port, "/data", "Accept-Encoding: identity\r\n");
	CHECK(response.find("Content-Encoding:") == std::string::npos);
	CHECK(extract_header(response, "Vary").find("Accept-Encoding") != std::string::npos);
}

TEST_CASE(
	"compress: ranges retain identity and compressed representations weaken validators") {
	conflux::http::Router router;
	router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	router.get("/representation", [](conflux::http::RequestView const &request) {
		auto response = conflux::http::Response::text(std::string(512, 'A'));
		response.headers["ETag"] = "\"original\"";
		if (!request.headers["range"].empty()) {
			response.status = 206;
			response.status_text = "Partial Content";
			response.headers["Content-Range"] = "bytes 0-511/1024";
		}
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto const range = http_get_on(server.port(), "/representation", "Accept-Encoding: gzip\r\nRange: bytes=0-511\r\n");
	CHECK(range.starts_with("HTTP/1.1 206"));
	CHECK(extract_header(range, "Content-Encoding").empty());
	CHECK(range.substr(range.find("\r\n\r\n") + 4) == std::string(512, 'A'));
	auto const compressed = http_get_on(server.port(), "/representation", "Accept-Encoding: gzip\r\n");
	CHECK(extract_header(compressed, "Content-Encoding") == "gzip");
	CHECK(extract_header(compressed, "ETag") == "W/\"original\"");
}

TEST_CASE(
	"compress: repeated request and response no-transform directives are honored") {
	conflux::http::Router router;
	router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	router.get("/data", [](conflux::http::RequestView const &req) {
		auto response = conflux::http::Response::text(std::string(512, 'x'));
		response.headers.append("Cache-Control", "public");
		if (req.headers["x-response-no-transform"] == "yes") {
			response.headers.append("Cache-Control", "No-Transform");
		}
		return response;
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view headers:
		 {"Cache-Control: max-age=30\r\nCache-Control: no-transform\r\n", "X-Response-No-Transform: yes\r\n"}) {
		auto response = http_get_on(server.port(), "/data", std::string{headers} + "Accept-Encoding: gzip\r\n");
		CHECK(extract_header(response, "Content-Encoding").empty());
		auto offset = response.find("\r\n\r\n");
		REQUIRE(offset != std::string::npos);
		CHECK(response.substr(offset + 4) == std::string(512, 'x'));
	}
}

TEST_CASE(
	"compress: repeated encodings and forbidden identity are negotiated") {
	ensure_codec_server();
	auto repeated = http_get_on(g_codec_port, "/data", "Accept-Encoding: gzip;q=0\r\nAccept-Encoding: zstd\r\n");
	CHECK(extract_header(repeated, "Content-Encoding") == "zstd");
	for (std::string_view header: {"identity;q=0, gzip;q=0, zstd;q=0", "*;q=0", "identity;q=0, gzip;q=nan, zstd;q=2"}) {
		auto response = http_get_on(g_codec_port, "/data", std::format("Accept-Encoding: {}\r\n", header));
		CHECK(response.starts_with("HTTP/1.1 406"));
	}
	auto coded = http_get_on(g_codec_port, "/data", "Accept-Encoding: identity;q=0, gzip\r\n");
	CHECK(coded.starts_with("HTTP/1.1 200"));
	CHECK(extract_header(coded, "Content-Encoding") == "gzip");
	auto identity = http_get_on(g_codec_port, "/data", "Accept-Encoding: identity;q=1, gzip;q=0.1\r\n");
	CHECK(identity.starts_with("HTTP/1.1 200"));
	CHECK(extract_header(identity, "Content-Encoding").empty());
}

TEST_CASE(
	"compress: qvalue grammar controls coding and identity negotiation",
	"[compress][qvalue]") {
	ensure_codec_server();
	for (std::string_view const quality: {"0.001", "0.5", "0.999", "1", "1.", "1.000"}) {
		CAPTURE(quality);
		auto const response = http_get_on(
			g_codec_port,
			"/data",
			std::format("Accept-Encoding: gzip;q={}, identity;q=0, *;q=0\r\n", quality));
		REQUIRE(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(response, "Content-Encoding") == "gzip");
	}
	for (std::string_view const quality:
		 {"0", "0.", "0.000", "1e0", "0e0", ".5", "0.1234", "1.0000", "1.001", "+0.5", "-0", "00", "", "\"0.5\""}) {
		CAPTURE(quality);
		auto const forbidden = http_get_on(
			g_codec_port,
			"/data",
			std::format("Accept-Encoding: gzip;q={}, identity;q=0, *;q=0\r\n", quality));
		CHECK(forbidden.starts_with("HTTP/1.1 406"));
		auto const identity = http_get_on(
			g_codec_port,
			"/data",
			std::format("Accept-Encoding: gzip;q={}, identity;q=1, *;q=0\r\n", quality));
		REQUIRE(identity.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(identity, "Content-Encoding").empty());
	}
}

TEST_CASE(
	"compress: deferred text responses enforce the requested content coding") {
	auto pool = std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	conflux::http::Router router;
	router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	router.get("/later", [pool](conflux::http::RequestView const &) {
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		if (!pool->enqueue([pending] {
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
				pending->complete(conflux::http::Response::text(std::string(512, 'A')));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(pending);
	});
	ScopedTestServer server{mw_config(), std::move(router)};
	auto compressed = http_get_on(server.port(), "/later", "Accept-Encoding: identity;q=0, gzip;q=1\r\n");
	CHECK(compressed.starts_with("HTTP/1.1 200"));
	CHECK(compressed.find("Content-Encoding: gzip\r\n") != std::string::npos);
	auto unacceptable = http_get_on(server.port(), "/later", "Accept-Encoding: identity;q=0, *;q=0\r\n");
	CHECK(unacceptable.starts_with("HTTP/1.1 406"));
}

TEST_CASE(
	"compress: explicit Content-Type determines compressibility") {
	for (bool deferred: {false, true}) {
		conflux::http::Router router;
		router.use(conflux::http::compress_middleware());
		router.get("/typed", [deferred](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::string(1024, 'x'));
			response.content_type = "application/octet-stream";
			response.headers.set("Content-Type", "text/plain");
			if (!deferred) {
				return response;
			}
			auto pending = std::make_shared<conflux::http::DeferredResponse>();
			pending->complete(std::move(response));
			return conflux::http::Response::deferred(pending);
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const response = http_get_on(server.port(), "/typed", "Accept-Encoding: identity;q=0, gzip\r\n");
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(response, "Content-Type") == "text/plain");
		CHECK(extract_header(response, "Content-Encoding") == "gzip");
	}
}

TEST_CASE(
	"compress: transformed representations discard stale integrity headers and trailers") {
	for (bool deferred: {false, true}) {
		auto trailers_valid = std::make_shared<std::atomic_bool>(false);
		conflux::http::Router router;
		router.use(
			[trailers_valid](conflux::http::RequestView const &request, conflux::http::Router::Handler const &next) {
				auto response = next(request);
				auto const compressed = request.headers["accept-encoding"] == "gzip";
				return conflux::http::DeferredResponse::transform(
					std::move(response),
					[trailers_valid, compressed](conflux::http::Response ready) {
						trailers_valid->store(
							ready.trailers.size() == (compressed ? 1 : 6)
							&& ready.trailers.header_value("X-Integrity-Test") == "retained");
						return ready;
					});
			});
		router.use(conflux::http::compress_middleware());
		router.get("/integrity", [deferred](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::string(1024, 'x'));
			response.headers = conflux::http::HttpFields{false};
			response.trailers = conflux::http::HttpFields{false};
			for (auto *fields: {&response.headers, &response.trailers}) {
				fields->append("Content-Digest", "sha-256=:SavWW79/fkDHBVCT7S4/118vYC8sX8+VXCE+MTXrA/c=:");
				fields->append("content-digest", "sha-256=:SavWW79/fkDHBVCT7S4/118vYC8sX8+VXCE+MTXrA/c=:");
				fields->append("Repr-Digest", "sha-256=:SavWW79/fkDHBVCT7S4/118vYC8sX8+VXCE+MTXrA/c=:");
				fields->append("Digest", "sha-256=SavWW79/fkDHBVCT7S4/118vYC8sX8+VXCE+MTXrA/c=");
				fields->append("Content-MD5", "cmX00hG1aHOjgdMh9YbkqQ==");
			}
			response.trailers.append("X-Integrity-Test", "retained");
			if (!deferred) {
				return response;
			}
			auto pending = std::make_shared<conflux::http::DeferredResponse>();
			pending->complete(std::move(response));
			return conflux::http::Response::deferred(pending);
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const identity = http_get_on(server.port(), "/integrity", "Accept-Encoding: identity\r\n");
		CHECK(
			identity.find("Content-Digest: sha-256=:SavWW79/fkDHBVCT7S4/118vYC8sX8+VXCE+MTXrA/c=:")
			!= std::string::npos);
		CHECK(identity.find("Content-MD5: cmX00hG1aHOjgdMh9YbkqQ==") != std::string::npos);
		CHECK(trailers_valid->load());
		trailers_valid->store(false);
		auto const compressed = http_get_on(server.port(), "/integrity", "Accept-Encoding: gzip\r\n");
		REQUIRE(compressed.starts_with("HTTP/1.1 200"));
		REQUIRE(extract_header(compressed, "Content-Encoding") == "gzip");
		for (auto const name: {"Content-Digest", "content-digest", "Repr-Digest", "Digest", "Content-MD5"}) {
			CHECK(compressed.find(std::format("{}:", name)) == std::string::npos);
		}
		CHECK(trailers_valid->load());
		auto const offset = compressed.find("\r\n\r\n");
		REQUIRE(offset != std::string::npos);
		CHECK(gzip_decompress(std::string_view{compressed}.substr(offset + 4)) == std::string(1024, 'x'));
	}
}

TEST_CASE(
	"compression negotiation treats media type names and JSON suffixes without regard to case") {
	for (std::string_view media_type:
		 {"text/plain", "TEXT/PLAIN", "application/vnd.example+json", "APPLICATION/VND.EXAMPLE+JSON"}) {
		conflux::http::Router router;
		router.use(conflux::http::compress_middleware({.min_body_size = 0}));
		auto const payload = std::string(512, 'A');
		router.get("/type", [media_type, payload](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(payload);
			response.headers["Content-Type"] = media_type;
			return response;
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const response = http_get_on(server.port(), "/type", "Accept-Encoding: gzip, identity;q=0\r\n");
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(response, "Content-Encoding") == "gzip");
		CHECK(gzip_decompress(response.substr(response.find("\r\n\r\n") + 4)) == payload);
	}
}

TEST_CASE(
	"compress: explicit metadata-only HEAD retains identity or rejects forced encoding") {
	for (auto const min_body_size: {std::size_t{0}, std::size_t{256}}) {
		for (bool const deferred: {false, true}) {
			conflux::http::Router router;
			router.use(conflux::http::compress_middleware({.min_body_size = min_body_size}));
			router.add("HEAD", "/metadata", [deferred](conflux::http::RequestView const &) {
				auto response = conflux::http::Response::text("");
				response.content_length_hint = 1024;
				response.headers["ETag"] = "\"identity\"";
				if (!deferred) {
					return response;
				}
				auto pending = std::make_shared<conflux::http::DeferredResponse>();
				pending->complete(std::move(response));
				return conflux::http::Response::deferred(std::move(pending));
			});
			ScopedTestServer server{mw_config(), std::move(router)};
			auto const identity = head_compressed_on(server.port(), "/metadata", "Accept-Encoding: gzip\r\n");
			REQUIRE(identity.starts_with("HTTP/1.1 200"));
			CHECK(extract_header(identity, "Content-Encoding").empty());
			CHECK(extract_header(identity, "Content-Length") == "1024");
			CHECK(extract_header(identity, "ETag") == "\"identity\"");
			CHECK(extract_header(identity, "Vary") == "Accept-Encoding");
			CHECK(identity.ends_with("\r\n\r\n"));
			auto const forced =
				head_compressed_on(server.port(), "/metadata", "Accept-Encoding: gzip, identity;q=0\r\n");
			REQUIRE(forced.starts_with("HTTP/1.1 406"));
			CHECK(extract_header(forced, "Content-Encoding").empty());
			CHECK(extract_header(forced, "Content-Length") == "0");
			CHECK(extract_header(forced, "Vary") == "Accept-Encoding");
			CHECK(forced.ends_with("\r\n\r\n"));
		}
	}
}

TEST_CASE(
	"compress: HEAD retaining its full buffered representation matches encoded GET metadata") {
	for (bool const deferred: {false, true}) {
		conflux::http::Router router;
		router.use(conflux::http::compress_middleware({.min_body_size = 0}));
		router.get("/buffered", [deferred](conflux::http::RequestView const &) {
			auto response = conflux::http::Response::text(std::string(1024, 'A'));
			response.headers["ETag"] = "\"buffered\"";
			if (!deferred) {
				return response;
			}
			auto pending = std::make_shared<conflux::http::DeferredResponse>();
			pending->complete(std::move(response));
			return conflux::http::Response::deferred(std::move(pending));
		});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const headers = "Accept-Encoding: gzip, identity;q=0\r\n";
		auto const get = http_get_on(server.port(), "/buffered", headers);
		auto const head = head_compressed_on(server.port(), "/buffered", headers);
		REQUIRE(get.starts_with("HTTP/1.1 200"));
		REQUIRE(head.starts_with("HTTP/1.1 200"));
		CHECK(extract_header(get, "Content-Encoding") == "gzip");
		for (auto const field: {"Content-Length", "Content-Encoding", "Content-Type", "ETag", "Vary"}) {
			CHECK(extract_header(head, field) == extract_header(get, field));
		}
		auto const body_start = get.find("\r\n\r\n");
		REQUIRE(body_start != std::string::npos);
		CHECK(gzip_decompress(std::string_view{get}.substr(body_start + 4)) == std::string(1024, 'A'));
		CHECK(head.ends_with("\r\n\r\n"));
	}
}
