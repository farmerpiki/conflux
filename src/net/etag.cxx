// ETag middleware: computes a strong ETag for dynamic responses and
// handles conditional GET (If-None-Match → 304 Not Modified).
// Only applied to responses that do not already carry an ETag header and that
// have a non-empty body.  Responses with mapped_file (static files) are skipped
// because serve_static already sets ETags based on size+mtime.
module;
#include <cstdint>

export module conflux.net.etag;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
export namespace conflux::http {

struct ETagOptions {
	// Use weak ETags (W/"hash"). Weak ETags are semantically equivalent
	// but tolerate minor std::byte-level differences (e.g. gzip vary).
	bool weak{false};
	std::function<std::optional<std::string>(RequestView const &)> current_etag{};
};
Router::Middleware etag_middleware(
	ETagOptions opts = {}) {
	return [opts](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		if (req.method != "GET" && req.method != "HEAD") {
			auto const condition = req.headers["if-none-match"];
			if (opts.current_etag && !condition.empty()) {
				auto const current = opts.current_etag(req);
				if (current && entity_tag_matches(condition, *current)) {
					return Response{.status = 412, .status_text = "Precondition Failed"};
				}
			}
			return next(req);
		}
		auto resp = next(req);
		if (resp.status < 200 || resp.status >= 300) {
			return resp;
		}

		// Skip: already has ETag, empty body, SSE/WS, or mmap response.
		if (!std::as_const(resp.headers)["ETag"].empty()) {
			return resp;
		}
		if (!resp.is_text()) {
			return resp;
		}
		if (resp.text_body().empty()) {
			return resp;
		}

		std::uint64_t const hash_value = conflux::support::fnv1a64(resp.text_body());

		auto etag = opts.weak ? std::format("W/\"{:x}\"", hash_value) : std::format("\"{:x}\"", hash_value);
		resp.headers["ETag"] = etag;

		// Check If-None-Match (comma-separated list of ETags).
		auto inm = req.headers["if-none-match"];
		if (!inm.empty()) {
			if (entity_tag_matches(inm, etag)) {
				auto not_modified = conflux::http::Response::not_modified(etag);
				for (auto const name: {"Cache-Control", "Content-Location", "Date", "Expires", "Vary"}) {
					auto const value = std::as_const(resp.headers)[name];
					if (!value.empty()) {
						not_modified.headers[name] = std::string{value};
					}
				}
				return not_modified;
			}
		}
		return resp;
	};
}

} // namespace conflux::http
