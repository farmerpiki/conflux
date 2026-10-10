module;
#include <ctime>

export module conflux.net.http_server_helpers;

export import conflux.net.http.parse_helpers;

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.server_types;
import conflux.net.http.response;
import conflux.net.http.json_string;
import conflux.utils;

using namespace std::string_view_literals;

namespace conflux::http {

export [[nodiscard]] conflux::http::Response make_rejection_response(
	conflux::http::HttpRejectReason reason) {
	return conflux::http::Response::problem_json(
		conflux::http::detail::ProblemBodyBuilder{}
			.member("code", conflux::http::reject_reason_code(reason))
			.member("diagnostic_code", conflux::http::reject_reason_diagnostic_code(reason))
			.member("detail", conflux::http::reject_reason_detail(reason))
			.finish(),
		conflux::http::reject_reason_status(reason));
}

export void note_rejection(
	conflux::http::HttpRejectionMetrics &metrics,
	conflux::http::HttpRejectReason reason) noexcept {
	switch (reason) {
	case conflux::http::HttpRejectReason::malformed_request       : ++metrics.malformed_request; break;
	case conflux::http::HttpRejectReason::request_line_too_large  : ++metrics.request_line_too_large; break;
	case conflux::http::HttpRejectReason::header_line_too_large   : ++metrics.header_line_too_large; break;
	case conflux::http::HttpRejectReason::header_block_too_large  : ++metrics.header_block_too_large; break;
	case conflux::http::HttpRejectReason::too_many_headers        : ++metrics.too_many_headers; break;
	case conflux::http::HttpRejectReason::missing_host            : ++metrics.missing_host; break;
	case conflux::http::HttpRejectReason::duplicate_host          : ++metrics.duplicate_host; break;
	case conflux::http::HttpRejectReason::malformed_content_length: ++metrics.malformed_content_length; break;
	case conflux::http::HttpRejectReason::duplicate_content_length: ++metrics.duplicate_content_length; break;
	case conflux::http::HttpRejectReason::content_length_with_transfer_encoding:
		++metrics.content_length_with_transfer_encoding;
		break;
	case conflux::http::HttpRejectReason::unsupported_transfer_encoding: ++metrics.unsupported_transfer_encoding; break;
	case conflux::http::HttpRejectReason::invalid_transfer_encoding    : ++metrics.invalid_transfer_encoding; break;
	case conflux::http::HttpRejectReason::invalid_chunk                : ++metrics.invalid_chunk; break;
	case conflux::http::HttpRejectReason::body_too_large               : ++metrics.body_too_large; break;
	case conflux::http::HttpRejectReason::expectation_failed           : ++metrics.expectation_failed; break;
	case conflux::http::HttpRejectReason::header_timeout               : ++metrics.header_timeout; break;
	case conflux::http::HttpRejectReason::body_timeout                 : ++metrics.body_timeout; break;
	case conflux::http::HttpRejectReason::none                         : break;
	}
}

[[nodiscard]] static bool is_valid_reason_phrase(
	std::string_view value) noexcept {
	for (auto c: value) {
		auto const u = static_cast<unsigned char>(c);
		if (u < 0x20 && u != '\t') {
			return false;
		}
		if (u == 0x7F) {
			return false;
		}
	}
	return true;
}

static void append_sv(
	std::string &out,
	std::string_view value) {
	out.append(value.data(), value.size());
}

[[nodiscard]] static std::size_t response_reserve_hint(
	conflux::http::Response const &r,
	std::string_view alt_svc,
	bool include_body) {
	std::size_t n = 128 + r.status_text.size() + r.content_type.size() + alt_svc.size();
	if (include_body) {
		n += r.text_body().size();
	}
	for (auto const &[k, v]: r.headers) {
		n += k.size() + v.size() + 4;
	}
	for (auto const &sc: r.set_cookies) {
		n += sc.size() + 14;
	}
	return n;
}

export std::string format_response(
	conflux::http::Response const &r,
	std::string_view alt_svc = {},
	bool close = false,
	bool http10 = false) {
	if (r.is_ws_upgrade() && r.ws_upgrade_ptr()) {
		auto const &accept = r.ws_upgrade_ptr()->accept_key;
		std::string out;
		out.reserve(
			sizeof("HTTP/1.1 101 Switching Protocols\r\n"
				   "Upgrade: websocket\r\n"
				   "Connection: Upgrade\r\n"
				   "Sec-WebSocket-Accept: ")
			+ accept.size()
			+ 4);
		append_sv(out, "HTTP/1.1 101 Switching Protocols\r\n"sv);
		append_sv(out, "Upgrade: websocket\r\n"sv);
		append_sv(out, "Connection: Upgrade\r\n"sv);
		append_sv(out, "Sec-WebSocket-Accept: "sv);
		out += accept;
		append_sv(out, "\r\n"sv);
		auto const connection = r.headers.header_value("connection");
		bool const repeated_connection = r.headers.header_count("connection") > 1;
		for (auto const &[name, value]: r.headers) {
			if (ascii_iequals(name, "Content-Digest")
				|| is_response_framing_header(name)
				|| ascii_iequals(name, "upgrade")
				|| ascii_iequals(name, "sec-websocket-accept")
				|| is_connection_nominated_header(r.headers, name, connection, repeated_connection)
				|| !is_valid_header_name(name)
				|| !is_valid_header_value(value)) {
				continue;
			}
			out += name;
			append_sv(out, ": "sv);
			out += value;
			append_sv(out, "\r\n"sv);
		}
		for (auto const &cookie: r.set_cookies) {
			if (!is_valid_header_value(cookie)) {
				continue;
			}
			append_sv(out, "Set-Cookie: "sv);
			out += cookie;
			append_sv(out, "\r\n"sv);
		}
		append_sv(out, "\r\n"sv);
		return out;
	}
	bool const status_no_body = must_not_have_body(r.status);
	bool const suppress_body = status_no_body || r.status == 205 || r.head_only;
	bool const is_sse = r.is_sse() && !suppress_body;
	bool const include_body = !suppress_body && !r.is_mapped_file() && !r.is_streamed_file() && !is_sse;
	std::string out;
	out.reserve(response_reserve_hint(r, alt_svc, include_body));
	append_sv(out, http10 ? "HTTP/1.0 "sv : "HTTP/1.1 "sv);
	conflux::http::detail::append_decimal(out, r.status);
	out += ' ';
	if (is_valid_reason_phrase(r.status_text)) {
		out += r.status_text;
	}
	append_sv(out, "\r\nDate: "sv);
	auto const supplied_date = r.headers.header_value("Date");
	append_sv(out, supplied_date.empty() || !is_valid_header_value(supplied_date) ? http_date_now() : supplied_date);
	append_sv(out, "\r\n"sv);
	auto const supplied_type = r.headers.header_value("Content-Type");
	auto const content_type = supplied_type.empty() ? std::string_view{r.content_type} : supplied_type;
	if (!content_type.empty() && is_valid_header_value(content_type)) {
		append_sv(out, "Content-Type: "sv);
		out += content_type;
		append_sv(out, "\r\n"sv);
	}
	if (is_sse) {
		if (!http10) {
			append_sv(out, "Transfer-Encoding: chunked\r\n"sv);
		}
		if (r.headers.header_value("Cache-Control").empty()) {
			append_sv(out, "Cache-Control: no-cache\r\n"sv);
		}
	} else if (r.status == 205) {
		append_sv(out, "Content-Length: 0\r\n"sv);
	} else if (r.status == 304) {
		if (r.content_length_hint != 0) {
			append_sv(out, "Content-Length: "sv);
			conflux::http::detail::append_decimal(out, r.content_length_hint);
			append_sv(out, "\r\n"sv);
		}
	} else if (!status_no_body) {
		append_sv(out, "Content-Length: "sv);
		conflux::http::detail::append_decimal(out, r.content_length());
		append_sv(out, "\r\n"sv);
	}
	auto const connection = r.headers.header_value("connection");
	bool const multiple_connection_fields = r.headers.header_count("connection") > 1;
	for (auto const &[k, v]: r.headers) {
		if (conflux::http::is_response_framing_header(k)
			|| (suppress_body && ascii_iequals(k, "Content-Digest"))
			|| ascii_iequals(k, "date")
			|| ascii_iequals(k, "content-type")
			|| is_connection_nominated_header(r.headers, k, connection, multiple_connection_fields)) {
			continue;
		}
		if (!is_valid_header_name(k) || !is_valid_header_value(v)) {
			continue;
		}
		out += k;
		append_sv(out, ": "sv);
		out += v;
		append_sv(out, "\r\n"sv);
	}
	for (auto const &sc: r.set_cookies) {
		if (!is_valid_header_value(sc)) {
			continue;
		}
		append_sv(out, "Set-Cookie: "sv);
		out += sc;
		append_sv(out, "\r\n"sv);
	}
	if (!alt_svc.empty()) {
		append_sv(out, "Alt-Svc: "sv);
		append_sv(out, alt_svc);
		append_sv(out, "\r\n"sv);
	}
	append_sv(out, close ? "Connection: close\r\n\r\n"sv : "Connection: keep-alive\r\n\r\n"sv);
	if (include_body) {
		append_sv(out, r.text_body());
	}
	return out;
}

export std::string format_sse_headers(
	bool close) {
	std::string out{"HTTP/1.1 200 OK\r\nDate: "};
	out += http_date_now();
	out += "\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n";
	out += close ? "Connection: close\r\n\r\n" : "Connection: keep-alive\r\n\r\n";
	return out;
}

export [[nodiscard]] std::string format_http_chunk(
	std::string_view payload) {
	std::string out;
	out.reserve(2 * sizeof(std::size_t) + 4 + payload.size());
	conflux::http::detail::append_hex(out, payload.size());
	out += "\r\n";
	append_sv(out, payload);
	out += "\r\n";
	return out;
}

[[nodiscard]] std::string_view trim_cookie_ows(
	std::string_view s) noexcept {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
		s.remove_prefix(1);
	}
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
		s.remove_suffix(1);
	}
	return s;
}

export void parse_cookies(
	std::string_view cookie_header,
	conflux::http::HttpFieldsView &out) {
	std::size_t pos = 0;
	while (pos < cookie_header.size()) {
		auto sep = cookie_header.find(';', pos);
		auto P = trim_cookie_ows(
			sep == std::string_view::npos ? cookie_header.substr(pos) : cookie_header.substr(pos, sep - pos));
		if (auto eq = P.find('='); eq != std::string_view::npos) {
			auto name = trim_cookie_ows(P.substr(0, eq));
			auto value = trim_cookie_ows(P.substr(eq + 1));
			if (!name.empty()) {
				out.emplace_back(name, value);
			}
		} else if (!P.empty()) {
			out.emplace_back(P, {});
		}
		if (sep == std::string_view::npos) {
			break;
		}
		pos = sep + 1;
	}
}

export [[nodiscard]] bool has_connection_token(
	conflux::http::HttpFieldsView const &headers,
	std::string_view wanted) {
	return headers.any_value("connection", [&](std::string_view header_value) {
		return conflux::http::header_token_contains(header_value, wanted);
	});
}

export enum class ExpectState : std::uint8_t {
	none,
	continue_100,
	unsupported,
};

export [[nodiscard]] ExpectState parse_expect_value(
	std::string_view header_value) {
	bool saw_continue = false;
	for (auto const token: conflux::http::header_tokens(header_value)) {
		if (token.empty()) {
			continue;
		}
		if (!conflux::http::ascii_iequals(token, "100-continue")) {
			return ExpectState::unsupported;
		}
		saw_continue = true;
	}
	return saw_continue ? ExpectState::continue_100 : ExpectState::none;
}

export [[nodiscard]] ExpectState parse_expect_header(
	conflux::http::HttpFieldsView const &headers) {
	bool saw_continue = false;
	bool unsupported = false;
	headers.for_each_value_until("expect", [&](std::string_view header_value) {
		auto const value_state = parse_expect_value(header_value);
		if (value_state == ExpectState::unsupported) {
			unsupported = true;
			return false;
		}
		if (value_state == ExpectState::continue_100) {
			saw_continue = true;
		}
		return true;
	});
	if (unsupported) {
		return ExpectState::unsupported;
	}
	return saw_continue ? ExpectState::continue_100 : ExpectState::none;
}

export [[nodiscard]] bool has_valid_chunked_transfer_encoding(
	conflux::http::HttpFieldsView const &headers) {
	std::size_t token_count = 0;
	bool valid = true;
	headers.for_each_value_until("transfer-encoding", [&](std::string_view header_value) {
		for (auto const token: conflux::http::header_tokens(header_value)) {
			if (token.empty() || !conflux::http::ascii_iequals(token, "chunked")) {
				valid = false;
				break;
			}
			++token_count;
		}
		return valid;
	});
	return valid && token_count == 1;
}

struct MultipartBoundaryMatch {
	std::size_t delim_pos{};
	std::size_t content_end{};
	std::size_t after_line{};
	bool final{};
};

[[nodiscard]] static std::optional<MultipartBoundaryMatch> find_multipart_boundary_line(
	std::string_view body,
	std::string_view delim,
	std::size_t from) noexcept {
	std::size_t search = from;
	while (search < body.size()) {
		auto const pos = body.find(delim, search);
		if (pos == std::string_view::npos) {
			return std::nullopt;
		}
		bool const at_start = pos == 0;
		bool const after_crlf = pos >= 2 && body.substr(pos - 2, 2) == "\r\n";
		bool const after_lf = !after_crlf && pos >= 1 && body[pos - 1] == '\n';
		if (at_start || after_crlf || after_lf) {
			auto const after = pos + delim.size();
			bool incomplete{};
			bool excessive_padding{};
			auto const suffix =
				detail::parse_multipart_boundary_suffix(body.substr(after), true, incomplete, excessive_padding, true);
			if (excessive_padding) {
				return {};
			}
			if (suffix) {
				return MultipartBoundaryMatch{
					.delim_pos = pos,
					.content_end = after_crlf ? pos - 2 : (after_lf ? pos - 1 : pos),
					.after_line = after + suffix->consumed,
					.final = suffix->final};
			}
		}
		search = pos + 1;
	}
	return std::nullopt;
}

export bool parse_multipart(
	std::string_view body,
	std::string_view boundary,
	conflux::http::HttpFieldsView &form,
	std::vector<conflux::http::UploadedFile> &files,
	std::size_t max_fields = 1000) {
	if (!detail::valid_multipart_boundary(boundary)) {
		return false;
	}
	auto parsed_form = form;
	std::vector<conflux::http::UploadedFile> parsed_files;
	std::string delim;
	delim.reserve(boundary.size() + 2);
	delim += "--";
	delim += boundary;
	auto first = find_multipart_boundary_line(body, delim, 0);
	if (!first) {
		return false;
	}
	auto current = *first;
	std::size_t pos{};

	static constexpr std::size_t kMaxPartHeaderBytes = std::size_t{16} * 1024;
	std::size_t part_count = 0;
	while (true) {
		if (current.final) {
			form = std::move(parsed_form);
			if (files.empty()) {
				files = std::move(parsed_files);
			} else {
				files.append_range(std::move(parsed_files) | std::views::as_rvalue);
			}
			return true;
		}
		if (++part_count > max_fields) {
			return false;
		}
		pos = current.after_line;

		auto headers_end = body.find("\r\n\r\n", pos);
		if (headers_end == std::string_view::npos) {
			return false;
		}
		if (headers_end < pos || headers_end - pos > kMaxPartHeaderBytes) {
			return false;
		}

		auto part_headers_sv = body.substr(pos, headers_end - pos);
		auto content_start = headers_end + 4;

		auto next_boundary = find_multipart_boundary_line(body, delim, content_start);
		if (!next_boundary) {
			return false;
		}

		auto content_end = next_boundary->content_end;
		if (content_end < content_start) {
			return false;
		}
		auto content = body.substr(content_start, content_end - content_start);

		std::string_view disposition;
		std::size_t disposition_count{};
		std::size_t content_type_count{};
		std::string_view part_ct = "text/plain";
		std::size_t h = 0;
		while (h < part_headers_sv.size()) {
			auto le = part_headers_sv.find("\r\n", h);
			auto line = le == std::string_view::npos ? part_headers_sv.substr(h) : part_headers_sv.substr(h, le - h);
			if (auto colon = line.find(':'); colon != std::string_view::npos) {
				auto key = line.substr(0, colon);
				auto val = conflux::utils::trim(line.substr(colon + 1));
				if (!conflux::http::is_valid_header_name(key)
					|| !conflux::http::is_valid_header_value(line.substr(colon + 1))) {
					return false;
				}
				if (conflux::http::ascii_iequals(key, "content-disposition")) {
					if (++disposition_count != 1) {
						return false;
					}
					disposition = val;
				} else if (conflux::http::ascii_iequals(key, "content-type")) {
					if (++content_type_count != 1) {
						return false;
					}
					part_ct = val;
				}
			} else {
				return false;
			}
			if (le == std::string_view::npos) {
				break;
			}
			h = le + 2;
		}

		if (disposition_count != 1 || !detail::valid_form_data_disposition(disposition)) {
			return false;
		}
		std::string decoded_name;
		std::string decoded_filename;
		auto const name = extract_param(disposition, "name", decoded_name).value();
		auto const filename = extract_param(disposition, "filename", decoded_filename);
		if (filename) {
			auto file = conflux::http::UploadedFile::borrowed(name, *filename, part_ct, content);
			if (!decoded_name.empty() || !decoded_filename.empty()) {
				file.owned_name = decoded_name.empty() ? std::string{name} : std::move(decoded_name);
				file.owned_filename = decoded_filename.empty() ? std::string{*filename} : std::move(decoded_filename);
				file.owned_content_type = part_ct;
				file.name = file.owned_name;
				file.filename = file.owned_filename;
				file.content_type = file.owned_content_type;
				file.owns_metadata = true;
			}
			parsed_files.push_back(std::move(file));
		} else if (!decoded_name.empty()) {
			parsed_form.emplace_back_owned_name(std::move(decoded_name), content);
		} else {
			parsed_form.emplace_back(name, content);
		}
		current = *next_boundary;
	}
}

export bool populate_request_parts(
	conflux::http::PathQueryView const &target,
	conflux::http::HttpFieldsView const &headers,
	std::string_view body,
	conflux::http::HttpFieldsView &query,
	conflux::http::HttpFieldsView &form,
	conflux::http::HttpFieldsView &cookies,
	std::vector<conflux::http::UploadedFile> &files,
	std::size_t max_fields = 1024,
	bool parse_body = true) {
	if (headers.header_count("content-type") > 1 || headers.header_count("cookie") > 1) {
		return false;
	}
	if (!target.query_suffix.empty()) {
		if (!conflux::http::parse_urlencoded(target.query, query, max_fields)) {
			return false;
		}
	}

	auto const content_type = headers.header_value("content-type");
	if (parse_body && conflux::http::content_type_is_form_urlencoded(content_type)) {
		if (!conflux::http::parse_urlencoded(body, form, max_fields)) {
			return false;
		}
	}
	if (parse_body && conflux::http::content_type_is_multipart_form_data(content_type)) {
		std::string decoded_boundary;
		auto const boundary = extract_param(content_type, "boundary", decoded_boundary);
		if (!boundary || boundary->empty() || !parse_multipart(body, *boundary, form, files, max_fields)) {
			return false;
		}
	}

	if (auto const cookie = headers.header_value("cookie"); !cookie.empty()) {
		parse_cookies(cookie, cookies);
	}
	return true;
}

} // namespace conflux::http
