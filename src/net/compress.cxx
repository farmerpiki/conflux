module;
#if CONFLUX_HAS_ZSTD
	#include <zstd.h>
#endif

export module conflux.net.compress;
import std;
import conflux.types;
#if CONFLUX_HAS_ZLIB
import conflux.net.compress.backend.zlib;
#endif
#if CONFLUX_HAS_LIBDEFLATE
import conflux.net.compress.backend.libdeflate;
#endif
#if CONFLUX_HAS_ZLIB_NG
import conflux.net.compress.backend.zlibng;
#endif
#if CONFLUX_HAS_ISAL
import conflux.net.compress.backend.isal;
#endif
import conflux.net.http.types;
import conflux.net.http.parse_helpers;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;

export namespace conflux::http {

struct CompressOptions {
	// Responses smaller than this (in bytes) are not compressed.
	std::size_t min_body_size{256};
};

enum class GzipBackend : std::uint8_t {
	auto_select,
	zlib,
	libdeflate,
	zlib_ng,
	isa_l,
};
[[nodiscard]] std::string_view gzip_backend_name(
	GzipBackend backend) noexcept {
	switch (backend) {
	case GzipBackend::auto_select: return "auto";
	case GzipBackend::zlib       : return "zlib";
	case GzipBackend::libdeflate : return "libdeflate";
	case GzipBackend::zlib_ng    : return "zlib-ng";
	case GzipBackend::isa_l      : return "isa-l";
	}
	return "unknown";
}

enum class CompressionCalibration : std::uint8_t {
	disabled,
	startup,
};

enum class DynamicEncodingPreference : std::uint8_t {
	gzip_first,
	zstd_first,
};
// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

namespace compress_detail {

std::mutex &compression_config_mutex() {
	static auto *mutex = new std::mutex{};
	return *mutex;
}

[[nodiscard]] bool gzip_backend_available(
	GzipBackend backend) noexcept {
	switch (backend) {
	case GzipBackend::auto_select: return true;
	case GzipBackend::zlib:
#if CONFLUX_HAS_ZLIB
		return true;
#else
		return false;
#endif
	case GzipBackend::libdeflate:
#if CONFLUX_HAS_LIBDEFLATE
		return true;
#else
		return false;
#endif
	case GzipBackend::zlib_ng:
#if CONFLUX_HAS_ZLIB_NG
		return true;
#else
		return false;
#endif
	case GzipBackend::isa_l:
#if CONFLUX_HAS_ISAL
		return true;
#else
		return false;
#endif
	}
	return false;
}
std::vector<GzipBackend> available_gzip_backends() {
	std::vector<GzipBackend> backends;
#if CONFLUX_HAS_LIBDEFLATE
	backends.push_back(GzipBackend::libdeflate);
#endif
#if CONFLUX_HAS_ZLIB_NG
	backends.push_back(GzipBackend::zlib_ng);
#endif
#if CONFLUX_HAS_ISAL
	backends.push_back(GzipBackend::isa_l);
#endif
#if CONFLUX_HAS_ZLIB
	backends.push_back(GzipBackend::zlib);
#endif
	return backends;
}
bool gzip_supported() noexcept {
#if CONFLUX_HAS_COMPRESS
	return true;
#else
	return false;
#endif
}
bool zstd_supported() noexcept {
#if CONFLUX_HAS_ZSTD
	return true;
#else
	return false;
#endif
}
bool is_compressible(
	std::string_view content_type) {
	auto const media_type = conflux::http::content_type_media_type(content_type);
	return (media_type.size() >= 5 && conflux::http::ascii_iequals(media_type.substr(0, 5), "text/"))
		|| conflux::http::content_type_is_json_like(media_type)
		|| conflux::http::ascii_iequals(media_type, "application/xml")
		|| conflux::http::ascii_iequals(media_type, "application/javascript")
		|| conflux::http::ascii_iequals(media_type, "image/svg+xml");
}
struct DynamicEncodingQs {
	float gzip{-1.0F};
	float zstd{-1.0F};
};
DynamicEncodingQs header_encoding_q_values(
	conflux::http::AcceptEncodingQs const &accepted) {
	DynamicEncodingQs qs{.gzip = accepted.gzip, .zstd = accepted.zstd};
	if (qs.gzip < 0.0F) {
		qs.gzip = accepted.wildcard;
	}
	if (qs.zstd < 0.0F) {
		qs.zstd = accepted.wildcard;
	}
	return qs;
}
std::string gzip_compress_with_backend(
	GzipBackend backend,
	[[maybe_unused]] std::string_view input) {
	switch (backend) {
#if CONFLUX_HAS_LIBDEFLATE
	case GzipBackend::libdeflate: return conflux::compress_backends::libdeflate_gzip_compress(input);
#endif
#if CONFLUX_HAS_ZLIB_NG
	case GzipBackend::zlib_ng: return conflux::compress_backends::zlib_ng_gzip_compress(input);
#endif
#if CONFLUX_HAS_ISAL
	case GzipBackend::isa_l: return conflux::compress_backends::isal_gzip_compress(input);
#endif
#if CONFLUX_HAS_ZLIB
	case GzipBackend::zlib: return conflux::compress_backends::zlib_gzip_compress(input);
#endif
	case GzipBackend::auto_select: return {};
	default                      : return {};
	}
}
#if CONFLUX_HAS_ZSTD
std::string zstd_compress(std::string_view input);
#endif
GzipBackend benchmark_fastest_gzip_backend() {
	auto const backends = available_gzip_backends();
	if (backends.empty()) {
		return GzipBackend::auto_select;
	}
	if (backends.size() == 1) {
		return backends.front();
	}

	std::string const sample(4096, 'x');
	GzipBackend winner = backends.front();
	auto best = std::chrono::steady_clock::duration::max();
	for (auto const backend: backends) {
		auto const start = std::chrono::steady_clock::now();
		for (int i = 0; i < 32; ++i) {
			auto compressed = gzip_compress_with_backend(backend, sample);
			if (compressed.empty()) {
				continue;
			}
		}
		auto const elapsed = std::chrono::steady_clock::now() - start;
		if (elapsed < best) {
			best = elapsed;
			winner = backend;
		}
	}
	return winner;
}
CompressionCalibration &gzip_calibration_policy() {
	static CompressionCalibration policy = CompressionCalibration::startup;
	return policy;
}
GzipBackend default_gzip_backend() {
	auto const backends = available_gzip_backends();
	if (backends.empty()) {
		return GzipBackend::auto_select;
	}
	if (backends.size() == 1) {
		return backends.front();
	}

	std::array preferred{
		GzipBackend::isa_l,
		GzipBackend::zlib_ng,
		GzipBackend::libdeflate,
		GzipBackend::zlib,
	};
	for (auto const backend: preferred) {
		if (gzip_backend_available(backend)) {
			return backend;
		}
	}
	return backends.front();
}
GzipBackend &configured_gzip_backend() {
	static GzipBackend backend = [] {
		auto const backends = available_gzip_backends();
		if (backends.size() <= 1) {
			return default_gzip_backend();
		}
		if (gzip_calibration_policy() == CompressionCalibration::startup) {
			return benchmark_fastest_gzip_backend();
		}
		return default_gzip_backend();
	}();
	return backend;
}
GzipBackend resolve_gzip_backend() {
	std::scoped_lock lk{compression_config_mutex()};
	return configured_gzip_backend();
}
DynamicEncodingPreference benchmark_dynamic_encoding_preference(
	[[maybe_unused]] GzipBackend gzip_backend) {
	if (!gzip_supported()) {
		return DynamicEncodingPreference::zstd_first;
	}
	if (!zstd_supported()) {
		return DynamicEncodingPreference::gzip_first;
	}

#if !CONFLUX_HAS_ZSTD
	return DynamicEncodingPreference::gzip_first;
#else
	std::string const sample(4096, 'x');

	auto const gzip_start = std::chrono::steady_clock::now();
	for (int i = 0; i < 32; ++i) {
		auto compressed = gzip_compress_with_backend(gzip_backend, sample);
		if (compressed.empty()) {
			break;
		}
	}
	auto const gzip_elapsed = std::chrono::steady_clock::now() - gzip_start;

	auto const zstd_start = std::chrono::steady_clock::now();
	for (int i = 0; i < 32; ++i) {
		auto compressed = zstd_compress(sample);
		if (compressed.empty()) {
			break;
		}
	}
	auto const zstd_elapsed = std::chrono::steady_clock::now() - zstd_start;
	return (gzip_elapsed <= zstd_elapsed) ? DynamicEncodingPreference::gzip_first :
											DynamicEncodingPreference::zstd_first;
#endif
}
DynamicEncodingPreference default_dynamic_encoding_preference(
	GzipBackend gzip_backend) {
	if (!gzip_supported()) {
		return DynamicEncodingPreference::zstd_first;
	}
	if (!zstd_supported()) {
		return DynamicEncodingPreference::gzip_first;
	}

	switch (gzip_backend) {
	case GzipBackend::isa_l:
	case GzipBackend::zlib_ng    : return DynamicEncodingPreference::gzip_first;
	case GzipBackend::libdeflate :
	case GzipBackend::zlib       :
	case GzipBackend::auto_select: return DynamicEncodingPreference::zstd_first;
	}
	return DynamicEncodingPreference::zstd_first;
}
DynamicEncodingPreference &configured_dynamic_encoding_preference() {
	static DynamicEncodingPreference pref = [] {
		if (!(gzip_supported() && zstd_supported())) {
			return default_dynamic_encoding_preference(configured_gzip_backend());
		}
		if (gzip_calibration_policy() == CompressionCalibration::startup) {
			return benchmark_dynamic_encoding_preference(configured_gzip_backend());
		}
		return default_dynamic_encoding_preference(configured_gzip_backend());
	}();
	return pref;
}
DynamicEncodingPreference resolve_dynamic_encoding_preference() {
	std::scoped_lock lk{compression_config_mutex()};
	return configured_dynamic_encoding_preference();
}
// Parse Accept-Encoding header and return the best dynamic codec available.
// Dynamic responses only consider gzip and zstd. Brotli is intentionally left
// out of this path and should be reserved for cached/static responses.
std::string pick_encoding(
	conflux::http::AcceptEncodingQs const &accepted) {
	auto const qs = header_encoding_q_values(accepted);
	float const q_gzip = gzip_supported() ? qs.gzip : -1.0F;
	float const q_zstd = zstd_supported() ? qs.zstd : -1.0F;

	if (accepted.identity > std::max(q_gzip, q_zstd)) {
		return {};
	}
	if (q_gzip <= 0.0F && q_zstd <= 0.0F) {
		return {};
	}

	auto const preference = resolve_dynamic_encoding_preference();
	if (preference == DynamicEncodingPreference::gzip_first) {
		if (q_gzip >= q_zstd && q_gzip > 0.0F) {
			return "gzip";
		}
		if (q_zstd > 0.0F) {
			return "zstd";
		}
		if (q_gzip > 0.0F) {
			return "gzip";
		}
		return {};
	}

	if (q_zstd >= q_gzip && q_zstd > 0.0F) {
		return "zstd";
	}
	if (q_gzip > 0.0F) {
		return "gzip";
	}
	if (q_zstd > 0.0F) {
		return "zstd";
	}
	return {};
}
#if CONFLUX_HAS_ZSTD
std::string zstd_compress(
	std::string_view input) {
	std::size_t const bound = ZSTD_compressBound(input.size());
	std::string out(bound, '\0');
	std::size_t const result = ZSTD_compress(
		out.data(),
		bound,
		input.data(),
		input.size(),
		3); // level 3: good ratio/speed tradeoff
	if (ZSTD_isError(result) != 0U) {
		return {};
	}
	out.resize(result);
	return out;
}
#endif // CONFLUX_HAS_ZSTD

} // namespace compress_detail
[[nodiscard]] std::vector<GzipBackend> available_gzip_backends() {
	return compress_detail::available_gzip_backends();
}
[[nodiscard]] GzipBackend current_gzip_backend() {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	return compress_detail::configured_gzip_backend();
}
[[nodiscard]] DynamicEncodingPreference current_dynamic_encoding_preference() {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	return compress_detail::configured_dynamic_encoding_preference();
}
[[nodiscard]] CompressionCalibration compression_calibration() {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	return compress_detail::gzip_calibration_policy();
}
void set_compression_calibration(
	CompressionCalibration policy) {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	compress_detail::gzip_calibration_policy() = policy;
	auto const backends = compress_detail::available_gzip_backends();
	if (backends.size() <= 1) {
		auto const backend = compress_detail::default_gzip_backend();
		compress_detail::configured_gzip_backend() = backend;
		compress_detail::configured_dynamic_encoding_preference() =
			compress_detail::default_dynamic_encoding_preference(backend);
		return;
	}
	if (policy == CompressionCalibration::startup) {
		auto const backend = compress_detail::benchmark_fastest_gzip_backend();
		compress_detail::configured_gzip_backend() = backend;
		compress_detail::configured_dynamic_encoding_preference() =
			compress_detail::benchmark_dynamic_encoding_preference(backend);
	} else {
		auto const backend = compress_detail::default_gzip_backend();
		compress_detail::configured_gzip_backend() = backend;
		compress_detail::configured_dynamic_encoding_preference() =
			compress_detail::default_dynamic_encoding_preference(backend);
	}
}
void calibrate_gzip_backend() {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	auto const backends = compress_detail::available_gzip_backends();
	if (backends.size() <= 1) {
		auto const backend = compress_detail::default_gzip_backend();
		compress_detail::configured_gzip_backend() = backend;
		compress_detail::configured_dynamic_encoding_preference() =
			compress_detail::default_dynamic_encoding_preference(backend);
		return;
	}
	auto const backend = compress_detail::benchmark_fastest_gzip_backend();
	compress_detail::configured_gzip_backend() = backend;
	compress_detail::configured_dynamic_encoding_preference() =
		compress_detail::benchmark_dynamic_encoding_preference(backend);
}
bool set_gzip_backend(
	GzipBackend backend) {
	std::scoped_lock lk{compress_detail::compression_config_mutex()};
	if (backend != GzipBackend::auto_select && !compress_detail::gzip_backend_available(backend)) {
		return false;
	}
	if (backend == GzipBackend::auto_select) {
		backend = compress_detail::benchmark_fastest_gzip_backend();
		compress_detail::configured_gzip_backend() = backend;
	} else {
		compress_detail::configured_gzip_backend() = backend;
	}
	compress_detail::configured_dynamic_encoding_preference() =
		compress_detail::default_dynamic_encoding_preference(backend);
	return true;
}
// ---------------------------------------------------------------------------
// Middleware
// ---------------------------------------------------------------------------

// Compress responses using the best encoding the client accepts.
// Supports zstd and gzip depending on what was compiled in. Brotli is reserved
// for precompressed static sidecars.
// Skips small responses, SSE streams, and non-compressible MIME types.

namespace compress_detail {

template<class Fields>
[[nodiscard]] Response compress_response(
	Response resp,
	CompressOptions const &opts,
	Fields const &request_headers,
	bool head_request) {
	if (!resp.is_text()
		|| resp.status == 205
		|| must_not_have_body(resp.status)
		|| resp.status == 206
		|| !resp.headers.header_value("Content-Range").empty()
		|| !resp.headers.header_value("Content-Encoding").empty()) {
		return resp;
	}
	std::string encodings;
	auto const accepted = parse_accept_encoding_qs(combined_http_field(request_headers, "accept-encoding", encodings));
	bool const identity_allowed = accepted.identity >= 0.0F ? accepted.identity > 0.0F : accepted.wildcard != 0.0F;
	auto not_acceptable = [head_only = head_request || resp.head_only] {
		Response response{.status = 406, .status_text = "Not Acceptable", .head_only = head_only};
		response.content_type.clear();
		response.append_vary("Accept-Encoding");
		return response;
	};
	resp.append_vary("Accept-Encoding");
	if ((head_request || resp.head_only) && resp.text_body().empty() && resp.content_length_hint != 0) {
		return identity_allowed ? std::move(resp) : not_acceptable();
	}
	if (resp.text_body().size() < opts.min_body_size && identity_allowed) {
		return resp;
	}
	auto const explicit_type = resp.headers.header_value("Content-Type");
	auto const effective_type = explicit_type.empty() ? std::string_view{resp.content_type} : explicit_type;
	if (!compress_detail::is_compressible(effective_type)) {
		return identity_allowed ? std::move(resp) : not_acceptable();
	}
	std::string response_control;
	std::string request_control;
	if (cache_control_has_directive(
			combined_http_field(request_headers, "cache-control", request_control),
			"no-transform")
		|| cache_control_has_directive(
			combined_http_field(resp.headers, "cache-control", response_control),
			"no-transform")) {
		return identity_allowed ? std::move(resp) : not_acceptable();
	}
	auto enc = compress_detail::pick_encoding(accepted);
	if (enc.empty()) {
		return identity_allowed ? std::move(resp) : not_acceptable();
	}

	std::string compressed;
#if CONFLUX_HAS_ZSTD
	if (enc == "zstd") {
		compressed = compress_detail::zstd_compress(resp.text_body());
	}
#endif
#if CONFLUX_HAS_COMPRESS
	if (enc == "gzip") {
		compressed =
			compress_detail::gzip_compress_with_backend(compress_detail::resolve_gzip_backend(), resp.text_body());
	}
#endif

	if (compressed.empty()) {
		return identity_allowed ? std::move(resp) : not_acceptable();
	} // fall back to uncompressed

	auto const remove_integrity_fields = [](HttpFields &fields) {
		for (auto const name: {"Content-Digest", "Repr-Digest", "Digest", "Content-MD5"}) {
			for (;;) {
				auto const it =
					std::ranges::find_if(fields, [&](auto const &field) { return ascii_iequals(field.first, name); });
				if (it == fields.end()) {
					break;
				}
				auto const key = it->first;
				fields.erase(key);
			}
		}
	};
	remove_integrity_fields(resp.headers);
	remove_integrity_fields(resp.trailers);
	resp.set_text_body(std::move(compressed));
	resp.content_length_hint = 0;
	for (auto &[name, value]: resp.headers) {
		if (conflux::http::ascii_iequals(name, "etag") && !value.starts_with("W/")) {
			value.insert(0, "W/");
		}
	}
	resp.headers["Content-Encoding"] = enc;
	return resp;
}

}
Router::Middleware compress_middleware(
	CompressOptions opts = {}) {
	return [opts](RequestView const &req, Router::Handler const &next) -> Response {
		auto response = next(req);
		if (!response.is_deferred()) {
			return compress_detail::compress_response(std::move(response), opts, req.headers, req.method == "HEAD");
		}
		HttpFields headers{true};
		for (auto const name: {"accept-encoding", "cache-control"}) {
			req.headers.for_each_value(name, [&](std::string_view value) { headers.append(name, std::string{value}); });
		}
		return DeferredResponse::transform(
			std::move(response),
			[opts, headers = std::move(headers), head_request = req.method == "HEAD"](Response ready) {
				return compress_detail::compress_response(std::move(ready), opts, headers, head_request);
			});
	};
}

} // namespace conflux::http
