// ETag middleware: computes a strong ETag for dynamic responses and
// handles conditional GET (If-None-Match → 304 Not Modified).
// Only applied to responses that do not already carry an ETag header and that
// have a non-empty body.  Responses with mapped_file (static files) are skipped
// because serve_static already sets ETags based on size+mtime.
module;
#include <cstdint>

export module conflux.net.etag;
import std;
import conflux.utils;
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
namespace etag_detail {

[[nodiscard]] Response conditional_response(
	Response resp,
	bool weak,
	std::string_view inm) {
	if (resp.status < 200 || resp.status >= 300) {
		return resp;
	}

	auto const wildcard = conflux::utils::trim(inm) == "*";
	auto etag = resp.headers.header_value("ETag");
	if (etag.empty()) {
		if (resp.status == 206 || !resp.is_text() || resp.text_body().empty()) {
			if (!wildcard) {
				return resp;
			}
		} else {
			std::uint64_t const hash_value = conflux::support::fnv1a64(resp.text_body());
			auto generated = weak ? std::format("W/\"{:x}\"", hash_value) : std::format("\"{:x}\"", hash_value);
			resp.headers["ETag"] = std::move(generated);
			etag = resp.headers.header_value("ETag");
		}
	}

	if (!inm.empty()) {
		if (wildcard || entity_tag_matches(inm, etag)) {
			auto not_modified = conflux::http::Response::not_modified(etag);
			for (auto &[name, value]: resp.headers) {
				auto const body_field = std::ranges::any_of(
					std::array<std::string_view, 7>{
						"ETag",
						"Content-Length",
						"Transfer-Encoding",
						"Trailer",
						"Content-Range",
						"Content-Digest",
						"Content-MD5"},
					[&](std::string_view excluded) { return ascii_iequals(name, excluded); });
				if (!body_field) {
					not_modified.headers.append(std::move(name), std::move(value));
				}
			}
			not_modified.set_cookies = std::move(resp.set_cookies);
			return not_modified;
		}
	}
	return resp;
}

}
Router::Middleware etag_middleware(
	ETagOptions opts = {}) {
	return [opts](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		if (req.method != "GET" && req.method != "HEAD") {
			std::string conditions;
			auto const condition = combined_http_field(req.headers, "if-none-match", conditions);
			if (opts.current_etag && !condition.empty()) {
				auto const current = opts.current_etag(req);
				if (current && entity_tag_matches(condition, *current)) {
					return Response{.status = 412, .status_text = "Precondition Failed"};
				}
			}
			return next(req);
		}
		auto response = next(req);
		std::string combined;
		auto const condition = combined_http_field(req.headers, "if-none-match", combined);
		if (!response.is_deferred()) {
			return etag_detail::conditional_response(std::move(response), opts.weak, condition);
		}
		return DeferredResponse::transform(
			std::move(response),
			[weak = opts.weak, condition = std::string{condition}](Response ready) {
				return etag_detail::conditional_response(std::move(ready), weak, condition);
			});
	};
}

} // namespace conflux::http
