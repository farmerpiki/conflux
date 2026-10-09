module;
#include <cerrno>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <unistd.h>
module conflux.net.http.static_async;

import std;
import conflux.types;
import conflux.utils;
import conflux.work;
import conflux.uring.handle;
import conflux.file_io;
import conflux.file_io_sync;
import conflux.file_map;
import conflux.net.http.types;
import conflux.net.http.parse_helpers;
import conflux.net.http.server_types;
import conflux.net.http.static_files;
import conflux.net.http.response;
import conflux.net.http.static_core;

namespace http_detail = conflux::http::detail;
using conflux::errnum;
using conflux::http::kHttpCreated;
using conflux::http::kHttpForbidden;
using conflux::http::kHttpNoContent;
using conflux::http::kHttpNotModified;
using conflux::http::kHttpOk;
using conflux::http::kHttpPartialContent;
using conflux::http::kHttpRangeNotSatisfiable;
using conflux::uring::FileHandle;

namespace {

template<class Fn>
[[nodiscard]] conflux::http::Response defer_static_work(
	conflux::work::WorkPool &pool,
	Fn &&fn) {
	auto deferred = std::make_shared<conflux::http::DeferredResponse>();
	bool const enqueued = pool.enqueue([deferred, work = std::decay_t<Fn>(std::forward<Fn>(fn))]() mutable {
		try {
			deferred->complete(work());
		} catch (...) { deferred->complete(conflux::http::Response::internal_error()); }
	});
	if (!enqueued) {
		return conflux::http::Response::internal_error("offload queue full");
	}
	return conflux::http::Response::deferred(std::move(deferred));
}

void append_html_escaped(
	std::string &out,
	std::string_view value) {
	for (char const c: value) {
		switch (c) {
		case '&' : out += "&amp;"; break;
		case '<' : out += "&lt;"; break;
		case '>' : out += "&gt;"; break;
		case '"' : out += "&quot;"; break;
		case '\'': out += "&#39;"; break;
		default  : out += c; break;
		}
	}
}

int contained_static_open(
	int root_fd,
	char const *relative,
	int flags,
	mode_t mode = 0) noexcept {
	std::string_view rel{relative == nullptr ? "" : relative};
	if (rel.empty() || rel == ".") {
		return ::openat(root_fd, ".", flags | O_CLOEXEC, mode);
	}
	auto fd = conflux::file_io_sync::blocking_openat_contained(root_fd, rel, flags, mode);
	if (!fd) {
		errno = fd.error().code().value();
		return -1;
	}
	return fd->release();
}

struct DirDeleter {
	void operator ()(
		DIR *dir) const noexcept {
		auto const _ = ::closedir(dir);
	}
};
using UniqueDir = std::unique_ptr<DIR, DirDeleter>;

struct StaticAcceptedEncodings {
	float br{};
	float gzip{};
	float identity{1.0F};
	bool identity_explicit{};
};

[[nodiscard]] StaticAcceptedEncodings parse_static_accept_encoding(
	std::string_view ae) {
	auto const qs = conflux::http::parse_accept_encoding_qs(ae, conflux::http::AcceptEncodingMerge::first);
	return StaticAcceptedEncodings{
		.br = qs.br >= 0.0F ? qs.br : std::max(0.0F, qs.wildcard),
		.gzip = qs.gzip >= 0.0F ? qs.gzip : std::max(0.0F, qs.wildcard),
		.identity = qs.identity >= 0.0F ? qs.identity :
					qs.wildcard == 0.0F ? 0.0F :
										  1.0F,
		.identity_explicit = qs.identity >= 0.0F};
}

[[nodiscard]] std::string static_file_etag(
	struct ::stat const &st) {
	std::string out;
	out.reserve(2 + 7 * (sizeof(std::uint64_t) * 2 + 1));
	out.push_back('"');
	for (auto const value: std::array<std::uint64_t, 7>{
			 static_cast<std::uint64_t>(st.st_size),
			 static_cast<std::uint64_t>(st.st_mtim.tv_sec),
			 static_cast<std::uint64_t>(st.st_mtim.tv_nsec),
			 static_cast<std::uint64_t>(st.st_ctim.tv_sec),
			 static_cast<std::uint64_t>(st.st_ctim.tv_nsec),
			 static_cast<std::uint64_t>(st.st_dev),
			 static_cast<std::uint64_t>(st.st_ino)}) {
		if (out.size() > 1) {
			out.push_back('-');
		}
		conflux::http::detail::append_hex(out, value);
	}
	out.push_back('"');
	return out;
}

std::mutex static_mutation_mutex;
std::unordered_set<std::string> static_mutations;

struct StaticMutationLease {
	std::string path;
	bool active{};
	explicit StaticMutationLease(
		std::string value)
		: path(std::move(value)) {
		std::scoped_lock lock{static_mutation_mutex};
		active = static_mutations.insert(path).second;
	}
	~StaticMutationLease() {
		if (active) {
			std::scoped_lock lock{static_mutation_mutex};
			static_mutations.erase(path);
		}
	}
};

[[nodiscard]] std::optional<std::string> static_mutation_key(
	int root_fd,
	std::string_view relative) {
	auto const slash = relative.rfind('/');
	conflux::file_io_sync::UniqueFd parent;
	auto directory_fd = root_fd;
	if (slash != std::string_view::npos) {
		auto const path = std::string{relative.substr(0, slash)};
		parent = conflux::file_io_sync::UniqueFd{
			contained_static_open(root_fd, path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
		if (!parent.valid()) {
			return std::nullopt;
		}
		directory_fd = parent.fd();
	}
	struct ::stat directory{};
	if (::fstat(directory_fd, &directory) != 0) {
		conflux::utils::eprintln(std::format("static mutation directory fstat failed: errno={}", errno));
		return std::nullopt;
	}
	auto const filename = slash == std::string_view::npos ? relative : relative.substr(slash + 1);
	std::string key;
	http_detail::append_hex(key, static_cast<std::uint64_t>(directory.st_dev));
	key.push_back(':');
	http_detail::append_hex(key, static_cast<std::uint64_t>(directory.st_ino));
	key.push_back(':');
	key += filename;
	return key;
}

[[nodiscard]] bool static_mutation_preconditions(
	conflux::http::RequestView const &req,
	struct ::stat const *st) {
	bool has_match = false;
	bool match = false;
	bool has_none_match = false;
	bool none_match = false;
	auto const etag = st ? static_file_etag(*st) : std::string{};
	for (auto const &[name, value]: req.headers) {
		if (conflux::http::ascii_iequals(name, "if-match")) {
			has_match = true;
			match = match || (st && conflux::http::entity_tag_matches(value, etag, false));
		} else if (conflux::http::ascii_iequals(name, "if-none-match")) {
			has_none_match = true;
			none_match = none_match || (st && conflux::http::entity_tag_matches(value, etag));
		}
	}
	if (has_match && !match) {
		return false;
	}
	if (!has_match && st) {
		for (auto const &[name, value]: req.headers) {
			if (conflux::http::ascii_iequals(name, "if-unmodified-since")) {
				auto const since = conflux::http::parse_http_date(value);
				if (since && st->st_mtime > *since) {
					return false;
				}
			}
		}
	}
	return !has_none_match || !none_match;
}

[[nodiscard]] std::string static_last_modified(
	time_t mtime) {
	// Thread-local cache keyed on mtime: hot directories commonly serve many
	// files sharing a handful of mtimes, so strftime runs once per mtime value
	// per thread.
	thread_local time_t last_mtime_cached = 0;
	thread_local std::string last_modified_cached;
	if (mtime == last_mtime_cached && !last_modified_cached.empty()) {
		return last_modified_cached;
	}
	last_modified_cached = conflux::http::http_date(mtime);
	last_mtime_cached = mtime;
	return last_modified_cached;
}

[[nodiscard]] conflux::http::Response static_not_modified() {
	conflux::http::Response resp;
	resp.status = kHttpNotModified;
	resp.status_text = "Not Modified";
	resp.content_type.clear();
	resp.set_text_body({});
	return resp;
}

[[nodiscard]] conflux::http::Response static_write_result_response(
	bool existed) {
	conflux::http::Response resp;
	resp.status = existed ? kHttpNoContent : kHttpCreated;
	resp.status_text = existed ? "No Content" : "Created";
	return resp;
}

[[nodiscard]] std::optional<conflux::http::Response> static_conditional_not_modified(
	http_detail::StaticRequest const &request,
	std::string_view etag,
	time_t mtime) {
	if (!request.if_none_match.empty()) {
		return conflux::http::entity_tag_matches(request.if_none_match, etag) ? std::optional{static_not_modified()} :
																				std::nullopt;
	}
	if (auto const since = conflux::http::parse_http_date(request.if_modified_since); since && mtime <= *since) {
		return static_not_modified();
	}
	return std::nullopt;
}

[[nodiscard]] std::string static_content_range(
	std::size_t first,
	std::size_t last,
	std::size_t total) {
	std::string out;
	out.reserve(32 + 3 * 20);
	out += "bytes ";
	conflux::http::detail::append_decimal(out, first);
	out.push_back('-');
	conflux::http::detail::append_decimal(out, last);
	out.push_back('/');
	conflux::http::detail::append_decimal(out, total);
	return out;
}

[[nodiscard]] std::string static_unsatisfied_content_range(
	std::size_t total) {
	std::string out;
	out.reserve(16 + 20);
	out += "bytes */";
	conflux::http::detail::append_decimal(out, total);
	return out;
}

struct StaticRangeParseResult {
	bool range_request{};
	bool unsatisfiable{};
	std::size_t start{};
	std::size_t end{};
};

struct StaticSelectedSidecar {
	std::string rel_path;
	std::string full_path;
	struct ::stat stat{};
	conflux::file_io_sync::UniqueFd fd{};
	std::string_view content_encoding;
};

struct StaticResolvedTarget {
	std::string file_param;
	std::string full_path;
	std::string rel_path;
	struct ::stat stat{};
	conflux::file_io_sync::UniqueFd fd{};
};

struct StaticTargetResult {
	std::optional<StaticResolvedTarget> target;
	std::optional<conflux::http::Response> response;
};

struct StaticRangeSelection {
	std::size_t start{};
	std::size_t end{};
	bool is_range_request{};
};

[[nodiscard]] bool parse_static_range_size(
	std::string_view text,
	std::size_t &out) noexcept {
	if (text.empty()) {
		return false;
	}
	auto const *first = text.data();
	auto const *last = std::ranges::next(text.data(), ssize(text));
	auto [ptr, ec] = std::from_chars(first, last, out);
	return ec == std::errc{} && ptr == last;
}

[[nodiscard]] StaticRangeParseResult parse_static_range_request(
	std::string_view range_header,
	std::size_t file_size) noexcept {
	StaticRangeParseResult result{.start = 0, .end = file_size == 0 ? 0 : file_size - 1};
	if (range_header.empty() || !range_header.starts_with("bytes=")) {
		return result;
	}
	auto const spec = range_header.substr(6);
	auto const dash = spec.find('-');
	if (dash == std::string_view::npos) {
		return result;
	}
	auto const start_text = spec.substr(0, dash);
	auto const end_text = spec.substr(dash + 1);
	std::size_t start = 0;
	std::size_t end = result.end;
	bool ok = true;
	bool satisfiable = false;

	if (start_text.empty()) {
		std::size_t suffix_len = 0;
		ok = parse_static_range_size(end_text, suffix_len);
		if (ok && suffix_len > 0) {
			start = suffix_len >= file_size ? 0 : file_size - suffix_len;
			end = result.end;
			satisfiable = file_size != 0;
		}
	} else {
		ok = parse_static_range_size(start_text, start);
		if (ok && !end_text.empty()) {
			ok = parse_static_range_size(end_text, end);
			if (ok && end < start) {
				return result;
			}
		}
		if (ok) {
			end = std::min(end, result.end);
			satisfiable = start < file_size && start <= end;
		}
	}

	if (!ok) {
		return result;
	}
	if (!satisfiable) {
		result.unsatisfiable = true;
		return result;
	}
	result.range_request = true;
	result.start = start;
	result.end = end;
	return result;
}

[[nodiscard]] std::optional<StaticSelectedSidecar> probe_static_sidecar(
	int root_fd,
	std::string const &base_full_path,
	std::string const &rel_path,
	std::string_view suffix,
	std::string_view content_encoding,
	struct ::stat const &original_stat) {
	auto sidecar_rel = rel_path + std::string{suffix};
	conflux::file_io_sync::UniqueFd sidecar_fd{
		contained_static_open(root_fd, sidecar_rel.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
	if (!sidecar_fd) {
		return std::nullopt;
	}
	struct ::stat sidecar_stat{};
	if (::fstat(sidecar_fd.fd(), &sidecar_stat) != 0 || !S_ISREG(sidecar_stat.st_mode)) {
		return std::nullopt;
	}
	auto const newer_or_equal = [](timespec a, timespec b) {
		return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec >= b.tv_nsec);
	};
	if (!newer_or_equal(sidecar_stat.st_mtim, original_stat.st_mtim)
		|| !newer_or_equal(sidecar_stat.st_ctim, original_stat.st_ctim)) {
		return std::nullopt;
	}
	return StaticSelectedSidecar{
		.rel_path = std::move(sidecar_rel),
		.full_path = base_full_path + std::string{suffix},
		.stat = sidecar_stat,
		.fd = std::move(sidecar_fd),
		.content_encoding = content_encoding};
}

[[nodiscard]] std::optional<StaticSelectedSidecar> select_static_precompressed_sidecar(
	int root_fd,
	std::string const &base_full_path,
	std::string const &rel_path,
	StaticAcceptedEncodings const &accepted,
	struct ::stat const &original_stat) {
	bool const gzip_first = accepted.gzip > accepted.br;
	if (gzip_first && accepted.gzip > 0.0F) {
		if (auto sidecar = probe_static_sidecar(root_fd, base_full_path, rel_path, ".gz", "gzip", original_stat)) {
			return sidecar;
		}
	}
	if (accepted.br > 0.0F) {
		if (auto sidecar = probe_static_sidecar(root_fd, base_full_path, rel_path, ".br", "br", original_stat)) {
			return sidecar;
		}
	}
	if (!gzip_first && accepted.gzip > 0.0F) {
		if (auto sidecar = probe_static_sidecar(root_fd, base_full_path, rel_path, ".gz", "gzip", original_stat)) {
			return sidecar;
		}
	}
	return std::nullopt;
}

[[nodiscard]] std::string_view static_mime_type(
	std::string_view file_param) noexcept {
	auto const ext_pos = file_param.rfind('.');
	if (ext_pos == std::string_view::npos) {
		return "application/octet-stream";
	}
	auto const ext = file_param.substr(ext_pos);
	if (ext == ".html" || ext == ".htm") {
		return "text/html; charset=utf-8";
	}
	if (ext == ".css") {
		return "text/css; charset=utf-8";
	}
	if (ext == ".js" || ext == ".mjs") {
		return "application/javascript; charset=utf-8";
	}
	if (ext == ".json") {
		return "application/json";
	}
	if (ext == ".xml") {
		return "application/xml";
	}
	if (ext == ".txt") {
		return "text/plain; charset=utf-8";
	}
	if (ext == ".svg") {
		return "image/svg+xml";
	}
	if (ext == ".png") {
		return "image/png";
	}
	if (ext == ".jpg" || ext == ".jpeg") {
		return "image/jpeg";
	}
	if (ext == ".gif") {
		return "image/gif";
	}
	if (ext == ".webp") {
		return "image/webp";
	}
	if (ext == ".ico") {
		return "image/x-icon";
	}
	if (ext == ".woff") {
		return "font/woff";
	}
	if (ext == ".woff2") {
		return "font/woff2";
	}
	if (ext == ".ttf") {
		return "font/ttf";
	}
	if (ext == ".otf") {
		return "font/otf";
	}
	if (ext == ".pdf") {
		return "application/pdf";
	}
	if (ext == ".gz") {
		return "application/gzip";
	}
	if (ext == ".zip") {
		return "application/zip";
	}
	if (ext == ".wasm") {
		return "application/wasm";
	}
	return "application/octet-stream";
}

void add_static_cached_headers(
	conflux::http::Response &resp,
	http_detail::StaticCacheEntry const &entry,
	std::string_view cache_control) {
	resp.headers["ETag"] = entry.etag;
	resp.headers["Last-Modified"] = entry.last_modified;
	resp.headers["Accept-Ranges"] = "bytes";
	resp.append_vary("Accept-Encoding");
	if (!entry.content_encoding.empty()) {
		resp.headers["Content-Encoding"] = entry.content_encoding;
	}
	if (!cache_control.empty()) {
		resp.headers["Cache-Control"] = cache_control;
	}
}

void add_static_file_headers(
	conflux::http::Response &resp,
	std::string_view etag,
	std::string_view last_modified,
	std::string_view content_encoding,
	std::string_view cache_control) {
	resp.headers["ETag"] = etag;
	resp.headers["Last-Modified"] = last_modified;
	resp.headers["Accept-Ranges"] = "bytes";
	resp.append_vary("Accept-Encoding");
	if (!content_encoding.empty()) {
		resp.headers["Content-Encoding"] = content_encoding;
	}
	if (!cache_control.empty()) {
		resp.headers["Cache-Control"] = cache_control;
	}
}

[[nodiscard]] conflux::http::Response make_static_file_response(
	int status,
	std::string_view status_text,
	std::string_view mime,
	std::string_view etag,
	std::string_view last_modified,
	std::string_view content_encoding,
	std::string_view cache_control) {
	auto resp = conflux::http::Response{
		.status = status,
		.status_text = std::string{status_text},
		.content_type = std::string{mime}};
	add_static_file_headers(resp, etag, last_modified, content_encoding, cache_control);
	return resp;
}

[[nodiscard]] conflux::http::Response make_static_cached_response(
	http_detail::StaticCacheEntry const &entry,
	std::string_view cache_control) {
	auto resp = conflux::http::Response{.status = kHttpOk, .status_text = "OK", .content_type = entry.mime};
	add_static_cached_headers(resp, entry, cache_control);
	resp.set_text_body(entry.body);
	return resp;
}

[[nodiscard]] conflux::http::Response make_static_cached_range_response(
	http_detail::StaticCacheEntry const &entry,
	std::string_view cache_control,
	std::size_t range_start,
	std::size_t range_end,
	std::size_t file_size) {
	auto const send_sz = range_end - range_start + 1;
	auto resp = conflux::http::Response{
		.status = kHttpPartialContent,
		.status_text = "Partial Content",
		.content_type = entry.mime};
	add_static_cached_headers(resp, entry, cache_control);
	resp.headers["Content-Range"] = static_content_range(range_start, range_end, file_size);
	resp.set_text_body(entry.body.substr(range_start, send_sz));
	return resp;
}

[[nodiscard]] conflux::http::Response make_static_range_not_satisfiable_response(
	std::size_t file_size) {
	auto resp = conflux::http::Response{
		.status = kHttpRangeNotSatisfiable,
		.status_text = "Range Not Satisfiable",
		.content_type = "text/plain; charset=utf-8"};
	resp.headers["Content-Range"] = static_unsatisfied_content_range(file_size);
	return resp;
}

[[nodiscard]] StaticRangeSelection select_static_range(
	http_detail::StaticRequest const &request,
	std::string_view content_encoding,
	std::size_t file_size,
	std::optional<conflux::http::Response> &early_response) {
	StaticRangeSelection selection{.start = 0, .end = file_size == 0 ? 0 : file_size - 1};
	if (!content_encoding.empty()) {
		return selection;
	}
	auto const range = parse_static_range_request(request.range, file_size);
	if (range.unsatisfiable) {
		early_response = make_static_range_not_satisfiable_response(file_size);
		return selection;
	}
	if (range.range_request) {
		selection.start = range.start;
		selection.end = range.end;
		selection.is_range_request = true;
	}
	return selection;
}

[[nodiscard]] conflux::http::Response make_static_mapped_response(
	conflux::file_map::MappedFileLease lease,
	std::string_view mime,
	std::string_view etag,
	std::string_view last_modified,
	std::string_view content_encoding,
	std::string_view cache_control,
	std::size_t range_start,
	std::size_t range_end,
	std::size_t file_size,
	bool is_range_request) {
	auto const send_off = is_range_request ? range_start : std::size_t{0};
	auto const send_sz = is_range_request ? (range_end - range_start + 1) : file_size;
	auto resp = make_static_file_response(
		is_range_request ? kHttpPartialContent : kHttpOk,
		is_range_request ? "Partial Content" : "OK",
		mime,
		etag,
		last_modified,
		content_encoding,
		cache_control);
	if (is_range_request) {
		resp.headers["Content-Range"] = static_content_range(range_start, range_end, file_size);
	}
	resp.set_mapped_file(
		std::make_shared<conflux::file_map::MappedBody>(
			conflux::file_map::MappedBody{.lease = std::move(lease), .offset = send_off, .size = send_sz}));
	return resp;
}

[[nodiscard]] std::optional<conflux::http::Response> try_serve_static_cached_file(
	conflux::http::StaticOptions const &static_options,
	http_detail::StaticCacheStore &static_cache,
	std::string_view full_path,
	std::string_view content_encoding,
	struct ::stat const &st,
	int fd,
	std::string_view mime,
	std::string_view etag,
	std::string_view last_modified,
	std::size_t range_start,
	std::size_t range_end,
	std::size_t file_size,
	bool is_range_request) {
	if (!static_options.file_cache.enabled || file_size > static_options.file_cache.small_file_max_bytes) {
		return std::nullopt;
	}
	auto make_cached_response = [&](http_detail::StaticCacheEntry const &entry) {
		if (is_range_request) {
			return make_static_cached_range_response(
				entry,
				static_options.cache_control,
				range_start,
				range_end,
				file_size);
		}
		return make_static_cached_response(entry, static_options.cache_control);
	};
	if (auto cached =
			static_cache.with_cached(full_path, content_encoding, st, [&](http_detail::StaticCacheEntry const &entry) {
				return make_cached_response(entry);
			})) {
		return std::move(*cached);
	}
	std::string body(file_size, '\0');
	std::size_t off = 0;
	while (off < body.size()) {
		ssize_t const n = ::read(fd, body.data() + off, body.size() - off);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			return conflux::http::Response::internal_error();
		}
		if (n == 0) {
			break;
		}
		off += static_cast<std::size_t>(n);
	}
	if (off != body.size()) {
		body.resize(off);
	}
	http_detail::StaticCacheEntry entry{
		.body = std::move(body),
		.mime = std::string{mime},
		.etag = std::string{etag},
		.last_modified = std::string{last_modified},
		.content_encoding = std::string{content_encoding},
		.size = st.st_size,
		.mtime = st.st_mtime,
		.mtime_nsec = st.st_mtim.tv_nsec,
		.ctime = st.st_ctime,
		.ctime_nsec = st.st_ctim.tv_nsec,
		.dev = st.st_dev,
		.ino = st.st_ino};
	auto resp = make_cached_response(entry);
	static_cache.put(
		std::string{full_path},
		std::string{content_encoding},
		std::move(entry),
		static_options.file_cache.max_total_bytes);
	return resp;
}

[[nodiscard]] conflux::http::Response static_forbidden() {
	return conflux::http::Response::html(
		"<html><body><h1>403 Forbidden</h1></body></html>",
		kHttpForbidden,
		"Forbidden");
}

[[nodiscard]] std::optional<conflux::http::Response> render_static_directory_listing(
	int root_fd,
	std::string const &rel_path,
	std::string_view file_param) {
	conflux::file_io_sync::UniqueFd dfd{
		rel_path.empty() ? contained_static_open(root_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) :
						   contained_static_open(root_fd, rel_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
	if (!dfd) {
		return std::nullopt;
	}
	UniqueDir dir{::fdopendir(dfd.fd())};
	if (!dir) {
		return std::nullopt;
	}
	(void)dfd.release();

	std::string html;
	html.reserve(128 + file_param.size() * 2);
	html += "<html><head><title>Index of ";
	append_html_escaped(html, file_param);
	html += "</title></head><body><h1>Index of ";
	append_html_escaped(html, file_param);
	html += "</h1><ul>";
	if (!file_param.empty() && file_param != "/") {
		html += "<li><a href=\"../\">..</a></li>";
	}
	struct ::dirent *ent{};
	std::vector<std::string> names;
	while ((ent = ::readdir(dir.get())) != nullptr) {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-A-to-pointer-decay,hicpp-no-A-decay): POSIX exposes d_name as an
		// array field.
		std::string_view const name{ent->d_name};
		if (name == "." || name == "..") {
			continue;
		}
		names.emplace_back(name);
	}
	std::ranges::sort(names);
	for (auto const &name: names) {
		html += "<li><a href=\"";
		conflux::http::append_url_percent_encoded(html, name);
		html += "\">";
		append_html_escaped(html, name);
		html += "</a></li>";
	}
	html += "</ul></body></html>";
	return conflux::http::Response::html(std::move(html));
}

[[nodiscard]] StaticTargetResult resolve_static_target(
	std::string const &rd,
	int root_fd,
	conflux::http::StaticOptions const &static_options,
	http_detail::StaticRequest const &request) {
	StaticResolvedTarget target{
		.file_param = std::string{request.file_param},
	};
	target.full_path = rd + target.file_param;
	std::string_view rel_path = std::string_view{target.file_param};
	if (rel_path.starts_with('/')) {
		rel_path.remove_prefix(1);
	}
	target.rel_path = std::string{rel_path};

	conflux::file_io_sync::UniqueFd probe_fd{
		target.rel_path.empty() ?
			contained_static_open(root_fd, ".", O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_DIRECTORY) :
			contained_static_open(root_fd, target.rel_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
	if (!probe_fd) {
		return StaticTargetResult{.response = conflux::http::Response::not_found(target.file_param)};
	}
	if (::fstat(probe_fd.fd(), &target.stat) != 0) {
		return StaticTargetResult{.response = conflux::http::Response::not_found(target.file_param)};
	}
	target.fd = std::move(probe_fd);

	if (S_ISDIR(target.stat.st_mode)) {
		if (!request.request_path.empty() && !request.request_path.ends_with('/')) {
			if (request.request_path.starts_with("//") || request.request_path.contains('\\')) {
				return StaticTargetResult{.response = conflux::http::Response::bad_request()};
			}
			auto location = std::string{request.request_path} + "/";
			if (request.has_query()) {
				location += '?';
				location += request.query;
			}
			return StaticTargetResult{.response = conflux::http::Response::redirect(location, 308)};
		}
		auto index_rel = target.rel_path.empty() ? std::string{"index.html"} : target.rel_path + "/index.html";
		conflux::file_io_sync::UniqueFd idx_fd{
			contained_static_open(root_fd, index_rel.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
		if (idx_fd) {
			if (::fstat(idx_fd.fd(), &target.stat) != 0 || !S_ISREG(target.stat.st_mode)) {
				return StaticTargetResult{.response = conflux::http::Response::not_found(target.file_param)};
			}
			target.full_path = rd + "/" + index_rel;
			target.file_param += "/index.html";
			target.rel_path = std::move(index_rel);
			target.fd = std::move(idx_fd);
		} else if (static_options.directory_listing) {
			if (parse_static_accept_encoding(request.accept_encoding).identity <= 0.0F) {
				conflux::http::Response response{.status = 406, .status_text = "Not Acceptable"};
				response.content_type.clear();
				response.append_vary("Accept-Encoding");
				return StaticTargetResult{.response = std::move(response)};
			}
			auto listing = render_static_directory_listing(root_fd, target.rel_path, target.file_param);
			if (!listing) {
				return StaticTargetResult{.response = static_forbidden()};
			}
			listing->append_vary("Accept-Encoding");
			return StaticTargetResult{.response = std::move(*listing)};
		} else {
			return StaticTargetResult{.response = static_forbidden()};
		}
	}

	return StaticTargetResult{.target = std::move(target)};
}

[[nodiscard]] bool select_static_variant(
	StaticResolvedTarget &target,
	std::string &content_encoding,
	int root_fd,
	bool precompressed,
	std::string_view accept_encoding) {
	auto const accepted = parse_static_accept_encoding(accept_encoding);
	if (!precompressed || (accepted.identity_explicit && accepted.identity > std::max(accepted.br, accepted.gzip))) {
		return accepted.identity > 0.0F;
	}
	if (auto sidecar =
			select_static_precompressed_sidecar(root_fd, target.full_path, target.rel_path, accepted, target.stat)) {
		target.full_path = std::move(sidecar->full_path);
		target.stat = sidecar->stat;
		target.fd = std::move(sidecar->fd);
		content_encoding = sidecar->content_encoding;
		target.rel_path = std::move(sidecar->rel_path);
		return true;
	}
	return accepted.identity > 0.0F;
}

} // namespace

namespace conflux::http {

conflux::work::root::Task<void> do_save_static_file(
	conflux::file_io::FileReader *fr,
	std::shared_ptr<std::string> body_owned,
	std::shared_ptr<std::string> fp,
	bool existed,
	std::shared_ptr<http_detail::StaticCacheStore> static_cache,
	std::shared_ptr<conflux::http::DeferredResponse> dr,
	std::string rel_path,
	std::shared_ptr<StaticMutationLease> mutation,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> root_dir_fd);
conflux::work::root::Task<void> do_delete_static_file(
	std::shared_ptr<conflux::http::DeferredResponse> dr,
	std::shared_ptr<std::string> fp,
	std::shared_ptr<http_detail::StaticCacheStore> static_cache,
	conflux::file_io::FileReader *fr,
	std::string rel_path,
	std::shared_ptr<StaticMutationLease> mutation,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> root_dir_fd);

[[nodiscard]] std::optional<conflux::http::Response> try_static_streamed_file_response(
	conflux::file_io_sync::UniqueFd &fd,
	std::string_view mime,
	std::string_view etag,
	std::string_view last_modified,
	std::string_view content_encoding,
	std::string_view cache_control,
	StaticRangeSelection range,
	std::size_t file_size) {
	if (auto *fr = conflux::file_io::current_file_reader(); fr != nullptr && content_encoding.empty()) {
		auto base = make_static_file_response(
			range.is_range_request ? kHttpPartialContent : kHttpOk,
			range.is_range_request ? "Partial Content" : "OK",
			mime,
			etag,
			last_modified,
			content_encoding,
			cache_control);
		if (range.is_range_request) {
			base.headers["Content-Range"] = static_content_range(range.start, range.end, file_size);
		}
		auto const send_off = range.is_range_request ? range.start : std::size_t{0};
		auto const send_sz = range.is_range_request ? (range.end - range.start + 1) : file_size;
		auto streamed = std::make_shared<conflux::http::StreamedFile>();
		streamed->handle =
			conflux::http::StreamedFileHandle::from(std::make_shared<FileHandle>(FileHandle::from_fd(fd.release())));
		streamed->send_offset = send_off;
		streamed->send_size = send_sz;
		streamed->total_size = file_size;
		base.set_streamed_file(std::move(streamed));
		return base;
	}
	return std::nullopt;
}

conflux::http::Response handle_static_get_request(
	std::string const &rd,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> const &root_dir_fd,
	conflux::http::StaticOptions const &sopts,
	conflux::http::RequestView const &req,
	std::shared_ptr<http_detail::StaticCacheStore> const &static_cache) {
	auto const root_fd = root_dir_fd->fd();
	try {
		auto norm = http_detail::normalize_static_path(req.params["file"]);
		if (!norm) {
			return static_forbidden();
		}

		std::string encodings;
		std::string matches;
		std::string nonmatches;
		http_detail::StaticRequest const sreq{
			.file_param = *norm,
			.request_path = req.path,
			.query = req.query_string,
			.method = req.method,
			.accept_encoding = conflux::http::combined_http_field(req.headers, "accept-encoding", encodings),
			.if_match = conflux::http::combined_http_field(req.headers, "if-match", matches),
			.if_unmodified_since = req.headers["if-unmodified-since"],
			.if_none_match = conflux::http::combined_http_field(req.headers, "if-none-match", nonmatches),
			.if_modified_since = std::as_const(req.headers)["if-modified-since"],
			.range = req.headers["range"],
			.if_range = req.headers["if-range"],
			.tls = req.is_tls,
			.query_present = req.has_query(),
		};

		if (sopts.offload_pool) {
			auto owned_sreq = http_detail::StaticRequestStorage::from(sreq);
			auto worker_options = sopts;
			worker_options.offload_pool.reset();
			return defer_static_work(
				*sopts.offload_pool,
				[rd,
				 root_fd,
				 sopts = std::move(worker_options),
				 sreq = std::move(owned_sreq),
				 static_cache,
				 root_dir_fd]() mutable { return handle_static_get(rd, root_fd, sopts, sreq.view(), *static_cache); });
		}

		return handle_static_get(rd, root_fd, sopts, sreq, *static_cache);
	} catch (...) { return conflux::http::Response::internal_error(); }
}

conflux::http::Response handle_static_put(
	std::string const &rd,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> const &root_dir_fd,
	conflux::http::StaticOptions const &sopts,
	conflux::http::RequestView const &req,
	std::shared_ptr<http_detail::StaticCacheStore> const &static_cache) {
	auto const root_fd = root_dir_fd->fd();
	try {
		auto norm = http_detail::normalize_static_path(req.params["file"]);
		if (!norm) {
			return static_forbidden();
		}
		auto full_path = rd + *norm;
		std::string_view rel_sv = std::string_view{*norm};
		if (rel_sv.starts_with('/')) {
			rel_sv.remove_prefix(1);
		}
		std::string rel{rel_sv};
		auto key = static_mutation_key(root_fd, rel);
		if (!key) {
			return conflux::http::Response::forbidden();
		}
		auto mutation = std::make_shared<StaticMutationLease>(std::move(*key));
		if (!mutation->active) {
			auto response = conflux::http::Response::text("Static write in progress", 503);
			response.headers["Retry-After"] = "1";
			return response;
		}

		conflux::file_io_sync::UniqueFd probe{contained_static_open(root_fd, rel.c_str(), O_PATH | O_CLOEXEC)};
		bool const existed = probe.valid();
		if (!existed && errno != ENOENT) {
			return conflux::http::Response::forbidden();
		}
		struct ::stat current{};
		if (existed && (::fstat(probe.fd(), &current) != 0 || !S_ISREG(current.st_mode))) {
			return conflux::http::Response::forbidden();
		}
		if (!static_mutation_preconditions(req, existed ? &current : nullptr)) {
			return conflux::http::Response::text("Precondition Failed", 412);
		}
		probe.reset();

		if (auto *fr = conflux::file_io::current_file_reader(); fr != nullptr) {
			auto body_owned = std::make_shared<std::string>(req.body);
			auto dr = std::make_shared<conflux::http::DeferredResponse>();
			auto fp = std::make_shared<std::string>(full_path);
			do_save_static_file(
				fr,
				body_owned,
				fp,
				existed,
				static_cache,
				dr,
				std::string{rel},
				std::move(mutation),
				root_dir_fd)
				.detach();
			return conflux::http::Response::deferred(std::move(dr));
		}

		if (sopts.offload_pool) {
			auto body_owned = std::make_shared<std::string>(req.body);
			auto rfd = root_fd;
			return defer_static_work(
				*sopts.offload_pool,
				[full_path = std::move(full_path),
				 rel = std::move(rel),
				 rfd,
				 body_owned,
				 existed,
				 mutation = std::move(mutation),
				 static_cache,
				 root_dir_fd]() mutable {
					auto written = conflux::file_io_sync::blocking_write_text_file_atomic_at(
						rfd,
						std::string_view{rel},
						std::string_view{*body_owned});
					if (!written) {
						return conflux::http::Response::internal_error();
					}
					static_cache->evict_path_and_sidecars(full_path);
					mutation.reset();
					return static_write_result_response(existed);
				});
		}

		if (!conflux::file_io_sync::blocking_write_text_file_atomic_at(
				root_fd,
				std::string_view{rel},
				std::string_view{req.body})) {
			return conflux::http::Response::internal_error();
		}
		static_cache->evict_path_and_sidecars(full_path);
		return static_write_result_response(existed);
	} catch (...) { return conflux::http::Response::internal_error(); }
}

conflux::http::Response handle_static_delete(
	std::string const &rd,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> const &root_dir_fd,
	conflux::http::StaticOptions const &sopts,
	conflux::http::RequestView const &req,
	std::shared_ptr<http_detail::StaticCacheStore> const &static_cache) {
	auto const root_fd = root_dir_fd->fd();
	try {
		auto norm = http_detail::normalize_static_path(req.params["file"]);
		if (!norm) {
			return static_forbidden();
		}
		auto full_path = rd + *norm;
		std::string_view rel_sv = std::string_view{*norm};
		if (rel_sv.starts_with('/')) {
			rel_sv.remove_prefix(1);
		}
		std::string rel{rel_sv};
		auto key = static_mutation_key(root_fd, rel);
		if (!key) {
			return conflux::http::Response::forbidden();
		}
		auto mutation = std::make_shared<StaticMutationLease>(std::move(*key));
		if (!mutation->active) {
			auto response = conflux::http::Response::text("Static write in progress", 503);
			response.headers["Retry-After"] = "1";
			return response;
		}

		conflux::file_io_sync::UniqueFd probe{contained_static_open(root_fd, rel.c_str(), O_PATH | O_CLOEXEC)};
		bool const existed = probe.valid();
		if (!existed && errno != ENOENT) {
			return conflux::http::Response::forbidden();
		}
		struct ::stat current{};
		if (existed && (::fstat(probe.fd(), &current) != 0 || !S_ISREG(current.st_mode))) {
			return conflux::http::Response::forbidden();
		}
		if (!static_mutation_preconditions(req, existed ? &current : nullptr)) {
			return conflux::http::Response::text("Precondition Failed", 412);
		}
		if (!existed) {
			return conflux::http::Response::not_found(*norm);
		}
		probe.reset();

		if (auto *fr = conflux::file_io::current_file_reader(); fr != nullptr) {
			auto dr = std::make_shared<conflux::http::DeferredResponse>();
			auto fp = std::make_shared<std::string>(full_path);
			do_delete_static_file(dr, fp, static_cache, fr, std::move(rel), std::move(mutation), root_dir_fd).detach();
			return conflux::http::Response::deferred(std::move(dr));
		}

		if (sopts.offload_pool) {
			auto rfd = root_fd;
			return defer_static_work(
				*sopts.offload_pool,
				[full_path = std::move(full_path),
				 rel = std::move(rel),
				 rfd,
				 mutation = std::move(mutation),
				 static_cache,
				 root_dir_fd]() mutable {
					auto unlinked = conflux::file_io_sync::blocking_unlink_file_at(rfd, rel);
					if (!unlinked) {
						auto const err = errnum(unlinked);
						return err == ENOENT ? conflux::http::Response::not_found(full_path) :
											   conflux::http::Response::internal_error();
					}
					static_cache->evict_path_and_sidecars(full_path);
					mutation.reset();
					return conflux::http::Response::no_content();
				});
		}

		auto unlinked = conflux::file_io_sync::blocking_unlink_file_at(root_fd, rel);
		if (!unlinked) {
			auto const err = errnum(unlinked);
			return err == ENOENT ? conflux::http::Response::not_found(*norm) :
								   conflux::http::Response::internal_error();
		}
		static_cache->evict_path_and_sidecars(full_path);
		return conflux::http::Response::no_content();
	} catch (...) { return conflux::http::Response::internal_error(); }
}

conflux::http::Response handle_static_get(
	std::string const &rd,
	int root_fd,
	conflux::http::StaticOptions const &static_options,
	http_detail::StaticRequest const &request,
	http_detail::StaticCacheStore &static_cache) {
	auto r = request;
	try {
		auto resolved = resolve_static_target(rd, root_fd, static_options, r);
		if (resolved.response) {
			return std::move(*resolved.response);
		}
		auto target = std::move(*resolved.target);

		std::string content_encoding;
		if (!select_static_variant(
				target,
				content_encoding,
				root_fd,
				static_options.precompressed,
				r.accept_encoding)) {
			conflux::http::Response response{.status = 406, .status_text = "Not Acceptable"};
			response.content_type.clear();
			response.append_vary("Accept-Encoding");
			return response;
		}
		if (!S_ISREG(target.stat.st_mode)) {
			return static_forbidden();
		}

		auto etag = static_file_etag(target.stat);

		if (!r.if_match.empty()) {
			if (!conflux::http::entity_tag_matches(r.if_match, etag, false)) {
				return conflux::http::Response::text("Precondition Failed", 412);
			}
		} else if (auto const since = conflux::http::parse_http_date(r.if_unmodified_since);
				   since && target.stat.st_mtime > *since) {
			return conflux::http::Response::text("Precondition Failed", 412);
		}
		auto last_modified = static_last_modified(target.stat.st_mtime);

		if (auto not_modified = static_conditional_not_modified(r, etag, target.stat.st_mtime)) {
			not_modified->headers["ETag"] = etag;
			not_modified->headers["Last-Modified"] = last_modified;
			if (!static_options.cache_control.empty()) {
				not_modified->headers["Cache-Control"] = static_options.cache_control;
			}
			not_modified->append_vary("Accept-Encoding");
			return std::move(*not_modified);
		}

		if (!r.if_range.empty()) {
			auto const validator = conflux::utils::trim(r.if_range);
			bool const matches =
				validator.starts_with('"') ?
					validator == etag :
					(!validator.starts_with("W/")
					 && conflux::http::parse_http_date(validator) == std::optional{target.stat.st_mtime});
			if (!matches) {
				r.range = {};
			}
		}

		auto const mime = static_mime_type(target.file_param);

		auto file_size = static_cast<std::size_t>(target.stat.st_size);

		if (r.method == "HEAD") {
			auto resp = make_static_file_response(
				kHttpOk,
				"OK",
				mime,
				etag,
				last_modified,
				content_encoding,
				static_options.cache_control);
			resp.head_only = true;
			resp.content_length_hint = file_size;
			return resp;
		}

		if (file_size == 0) {
			std::optional<conflux::http::Response> range_response;
			(void)select_static_range(r, content_encoding, file_size, range_response);
			if (range_response) {
				return std::move(*range_response);
			}
			return make_static_file_response(
				kHttpOk,
				"OK",
				mime,
				etag,
				last_modified,
				content_encoding,
				static_options.cache_control);
		}

		std::optional<conflux::http::Response> range_response;
		auto const range = select_static_range(r, content_encoding, file_size, range_response);
		if (range_response) {
			return std::move(*range_response);
		}

		if (auto cached = try_serve_static_cached_file(
				static_options,
				static_cache,
				target.full_path,
				content_encoding,
				target.stat,
				target.fd.fd(),
				mime,
				etag,
				last_modified,
				range.start,
				range.end,
				file_size,
				range.is_range_request)) {
			return std::move(*cached);
		}

		if (auto async_response = try_static_streamed_file_response(
				target.fd,
				mime,
				etag,
				last_modified,
				content_encoding,
				static_options.cache_control,
				range,
				file_size)) {
			return std::move(*async_response);
		}

		auto lease = conflux::file_map::blocking_map_fd_readonly(
			target.fd.fd(),
			conflux::file_io_sync::FileStat{.size = static_cast<std::uint64_t>(file_size)});
		if (!lease) {
			return conflux::http::Response::internal_error();
		}
		if (lease->size() != file_size) {
			return conflux::http::Response::internal_error();
		}

		if (range.is_range_request) {
			return make_static_mapped_response(
				std::move(*lease),
				mime,
				etag,
				last_modified,
				content_encoding,
				static_options.cache_control,
				range.start,
				range.end,
				file_size,
				true);
		}

		return make_static_mapped_response(
			std::move(*lease),
			mime,
			etag,
			last_modified,
			content_encoding,
			static_options.cache_control,
			range.start,
			range.end,
			file_size,
			false);
	} catch (...) { return conflux::http::Response::internal_error(); }
}

conflux::work::root::Task<void> do_serve_static_file(
	std::shared_ptr<conflux::http::DeferredResponse> dr,
	conflux::http::Response base,
	std::size_t send_off,
	std::size_t send_sz,
	std::size_t total_size,
	conflux::work::root::Task<FileHandle> open_task) {
	try {
		auto fh = co_await std::move(open_task);
		auto streamed = std::make_shared<conflux::http::StreamedFile>();
		streamed->handle = conflux::http::StreamedFileHandle::from(std::make_shared<FileHandle>(std::move(fh)));
		streamed->send_offset = send_off;
		streamed->send_size = send_sz;
		streamed->total_size = total_size;
		base.set_streamed_file(std::move(streamed));
		dr->complete(std::move(base));
	} catch (...) { dr->complete(conflux::http::Response::not_found("async open failed")); }
}
conflux::work::root::Task<void> do_save_static_file(
	conflux::file_io::FileReader *fr,
	std::shared_ptr<std::string> body_owned,
	std::shared_ptr<std::string> fp,
	bool existed,
	std::shared_ptr<http_detail::StaticCacheStore> static_cache,
	std::shared_ptr<conflux::http::DeferredResponse> dr,
	std::string rel_path,
	std::shared_ptr<StaticMutationLease> mutation,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> root_dir_fd) {
	try {
		co_await fr->async_atomic_write(root_dir_fd->fd(), std::move(rel_path), std::as_bytes(std::span{*body_owned}));
		static_cache->evict_path_and_sidecars(*fp);
		mutation.reset();
		dr->complete(static_write_result_response(existed));
	} catch (...) { dr->complete(conflux::http::Response::internal_error()); }
}

conflux::work::root::Task<void> do_delete_static_file(
	std::shared_ptr<conflux::http::DeferredResponse> dr,
	std::shared_ptr<std::string> fp,
	std::shared_ptr<http_detail::StaticCacheStore> static_cache,
	conflux::file_io::FileReader *fr,
	std::string rel_path,
	std::shared_ptr<StaticMutationLease> mutation,
	std::shared_ptr<conflux::file_io_sync::UniqueFd> root_dir_fd) {
	try {
		auto const slash = rel_path.rfind('/');
		if (slash == std::string::npos) {
			co_await fr->async_unlink(root_dir_fd->fd(), std::move(rel_path));
		} else {
			auto basename = rel_path.substr(slash + 1);
			rel_path.resize(slash);
			open_how how{};
			how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
			how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
			auto parent = co_await fr->async_openat2(root_dir_fd->fd(), std::move(rel_path), how);
			co_await fr->async_unlink(parent.raw_fd(), std::move(basename));
		}
		static_cache->evict_path_and_sidecars(*fp);
		mutation.reset();
		dr->complete(conflux::http::Response::no_content());
	} catch (conflux::IoError const &e) {
		dr->complete(
			e.code().value() == ENOENT ? conflux::http::Response::not_found(*fp) :
										 conflux::http::Response::internal_error());
	} catch (...) { dr->complete(conflux::http::Response::internal_error()); }
}

} // namespace conflux::http
