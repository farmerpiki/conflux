export module conflux.net.request_id;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;
export namespace conflux::http {

struct RequestIdOptions {
	// Header to read/write the request ID on.
	std::string header{"X-Request-ID"};

	// If true and the client sends the header, echo it through unchanged.
	// If false, always generate a fresh ID regardless.
	bool trust_incoming{true};
};
namespace request_id_detail {

using conflux::utils::fast_random_bytes;

std::string generate_uuid() {
	std::array<unsigned char, 16> bytes{};
	fast_random_bytes(bytes);

	// Set UUID v4 version and std::variant bits.
	bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40); // version 4
	bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80); // std::variant 1

	// Format as xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx.
	static constexpr char kHex[] = "0123456789abcdef";
	std::string out;
	out.reserve(36);
	for (std::size_t i = 0; i < 16; ++i) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			out += '-';
		}
		out += kHex[bytes[i] >> 4];
		out += kHex[bytes[i] & 0xF];
	}
	return out;
}

} // namespace request_id_detail
// Middleware factory: stamp X-Request-ID (or configured header) on every
// request/response. Echoes an existing header from the client when
// trust_incoming is true; generates a UUID v4 otherwise.
Router::Middleware request_id_middleware(
	RequestIdOptions opts = {}) {
	// Lowercase header name for lookup in req.headers (keys are lowercased).
	std::string lower_header = ascii_lower(opts.header);

	return [opts = std::move(opts), lower_header = std::move(lower_header)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		std::string id;
		if (opts.trust_incoming && req.headers.header_count(lower_header) == 1) {
			auto existing = req.headers.header_value(lower_header);
			if (!existing.empty()) {
				id = std::string{existing};
			}
		}
		if (id.empty()) {
			id = request_id_detail::generate_uuid();
		}

		if (req.headers.header_count(lower_header) == 1 && req.headers.header_value(lower_header) == id) {
			auto resp = next(req);
			resp.headers.erase_header(opts.header);
			resp.headers.append(opts.header, id);
			return resp;
		}
		auto headers = std::make_shared<HttpFields>(true);
		headers->reserve(req.headers.size() + 1);
		for (auto const &[name, value]: req.headers) {
			if (!ascii_iequals(name, lower_header)) {
				headers->append(std::string{name}, std::string{value});
			}
		}
		headers->append(lower_header, id);
		auto enriched = req;
		enriched.headers = HttpFieldsView{*headers};
		auto resp = next(enriched);
		if (auto const &deferred = resp.deferred_response_ptr()) {
			deferred->keep_alive(headers);
		}
		resp.headers.erase_header(opts.header);
		resp.headers.append(opts.header, id);
		return resp;
	};
}

} // namespace conflux::http
