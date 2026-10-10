export module conflux.net.client_wire;

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.request;
import conflux.net.http.parse_helpers;
import conflux.utils;

namespace client_wire_detail {

using namespace conflux::http;

[[nodiscard]] bool serializable_request_header(
	std::string_view name) noexcept {
	return !is_request_controlled_header(name);
}

[[nodiscard]] bool valid_token_char(
	char c) noexcept {
	auto const u = static_cast<unsigned char>(c);
	if (u >= 0x80U) {
		return false;
	}
	return (c >= '0' && c <= '9')
		|| (c >= 'a' && c <= 'z')
		|| (c >= 'A' && c <= 'Z')
		|| c == '!'
		|| c == '#'
		|| c == '$'
		|| c == '%'
		|| c == '&'
		|| c == '\''
		|| c == '*'
		|| c == '+'
		|| c == '-'
		|| c == '.'
		|| c == '^'
		|| c == '_'
		|| c == '`'
		|| c == '|'
		|| c == '~';
}

[[nodiscard]] bool valid_token(
	std::string_view value) noexcept {
	return !value.empty() && std::ranges::all_of(value, valid_token_char);
}

[[nodiscard]] bool valid_field_value(
	std::string_view value) noexcept {
	return std::ranges::none_of(value, [](char c) noexcept {
		auto const u = static_cast<unsigned char>(c);
		return (u < 0x20U && c != '\t') || u == 0x7FU;
	});
}

[[nodiscard]] bool valid_request_target_part(
	std::string_view value) noexcept {
	return std::ranges::none_of(value, [](char c) noexcept {
		auto const u = static_cast<unsigned char>(c);
		return u <= 0x20U || u == 0x7FU;
	});
}

[[nodiscard]] std::size_t decimal_size(
	std::size_t value) noexcept {
	std::size_t n = 1;
	while (value >= 10) {
		value /= 10;
		++n;
	}
	return n;
}

void append_header_line(
	std::string &out,
	std::string_view name,
	std::string_view value) {
	out += name;
	out += ": ";
	out += value;
	out += "\r\n";
}

struct EffectiveRequestHeader {
	std::string_view name;
	std::string_view value;
	bool default_header{};
	bool emit{true};
};

[[nodiscard]] std::optional<HttpError> validate_request_wire_inputs(
	ClientRequest const &req,
	std::span<EffectiveRequestHeader const> effective_headers,
	std::string_view caller_host) {
	auto const &url = req.url();
	if ((url.scheme != "http" && url.scheme != "https") || url.port == 0) {
		return HttpError{
			.kind = HttpErrorKind::protocol,
			.phase = HttpPhase::write,
			.message = "invalid URL scheme or port"};
	}
	if (!valid_token(req.method())) {
		return HttpError{
			.kind = HttpErrorKind::protocol,
			.phase = HttpPhase::write,
			.message = "invalid HTTP request method"};
	}
	bool valid_form = url.path.empty() || url.path.starts_with('/');
	if (req.method() == "OPTIONS" && url.path == "*" && !url.has_query()) {
		valid_form = true;
	}
	if (req.method() == "CONNECT") {
		return HttpError{
			.kind = HttpErrorKind::protocol,
			.phase = HttpPhase::write,
			.message = "CONNECT tunnelling is unsupported"};
	}
	if (!valid_form
		|| url.path.find('#') != std::string::npos
		|| url.query.find('#') != std::string::npos
		|| !valid_request_target_part(url.path)
		|| !valid_request_target_part(url.query)) {
		return HttpError{
			.kind = HttpErrorKind::protocol,
			.phase = HttpPhase::write,
			.message = "invalid HTTP request target"};
	}
	if (url.host.empty()
		|| !is_valid_authority(url.host)
		|| split_authority_host_port(url.host).has_port
		|| !valid_request_target_part(url.host)
		|| url.host.find_first_of("/?#@%") != std::string::npos
		|| (!caller_host.empty() && (!valid_request_target_part(caller_host) || !is_valid_authority(caller_host)))) {
		return HttpError{.kind = HttpErrorKind::protocol, .phase = HttpPhase::write, .message = "invalid Host header"};
	}
	for (auto const &header: effective_headers) {
		if (!header.emit) {
			continue;
		}
		if (!valid_token(header.name)) {
			return HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::write,
				.message = "invalid HTTP header name"};
		}
		if (!valid_field_value(header.value)) {
			return HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::write,
				.message = "invalid HTTP header value"};
		}
	}
	return std::nullopt;
}

[[nodiscard]] std::vector<EffectiveRequestHeader> make_effective_request_headers(
	conflux::http::HttpFields const &defaults,
	conflux::http::HttpFields const &headers) {
	std::vector<EffectiveRequestHeader> out;
	out.reserve(defaults.size() + headers.size());
	for (auto const &[k, v]: defaults) {
		if (serializable_request_header(k)) {
			out.push_back(EffectiveRequestHeader{.name = k, .value = v, .default_header = true});
		}
	}
	auto const default_entries = std::span{out};
	for (auto const &[k, v]: headers) {
		if (!serializable_request_header(k)) {
			continue;
		}
		auto match = std::ranges::find_if(default_entries, [&](EffectiveRequestHeader const &candidate) {
			return candidate.emit && candidate.default_header && ascii_iequals(candidate.name, k);
		});
		if (match == default_entries.end()) {
			out.push_back(EffectiveRequestHeader{.name = k, .value = v});
			continue;
		}
		match->value = v;
		match->default_header = false;
		auto const first_name = match->name;
		for (auto it = std::next(match); it != default_entries.end(); ++it) {
			if (it->default_header && ascii_iequals(it->name, first_name)) {
				it->emit = false;
			}
		}
	}
	return out;
}

[[nodiscard]] std::expected<std::size_t, HttpError> parse_content_length(
	std::string_view value,
	std::size_t max_body_bytes) {
	while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
		value.remove_prefix(1);
	}
	while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
		value.remove_suffix(1);
	}
	if (value.empty()) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "invalid Content-Length"});
	}
	auto parsed = conflux::http::parse_content_length_value(value);
	if (!parsed) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = std::format("invalid Content-Length '{}'", value)});
	}
	if (*parsed > max_body_bytes) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::body_too_large,
				.phase = HttpPhase::first_byte,
				.message = std::format("Content-Length {} exceeds limit {}", *parsed, max_body_bytes)});
	}
	return *parsed;
}

[[nodiscard]] inline bool request_has_generated_content_length(
	ClientRequest const &req) noexcept {
	auto const method = req.method();
	return !req.body().empty() || method == "POST" || method == "PUT" || method == "PATCH";
}

[[nodiscard]] std::size_t estimate_request_wire_size(
	ClientRequest const &req,
	std::span<EffectiveRequestHeader const> effective_headers,
	std::string_view caller_host,
	bool keep_alive) noexcept {
	auto const &url = req.url();
	std::size_t n = req.method().size()
				  + 1
				  + url.origin_form_target_size()
				  + sizeof(" HTTP/1.1\r\nHost: ")
				  - 1
				  + url.host_header_value_size(caller_host)
				  + 2;
	for (auto const &header: effective_headers) {
		if (header.emit) {
			n += header.name.size() + 2 + header.value.size() + 2;
		}
	}
	n += keep_alive ? sizeof("Connection: keep-alive\r\n") - 1 : sizeof("Connection: close\r\n") - 1;
	if (request_has_generated_content_length(req)) {
		n += sizeof("Content-Length: \r\n") - 1 + decimal_size(req.body().size());
	}
	n += 2;
	return n;
}

} // namespace client_wire_detail

export namespace conflux::http::client_wire {

struct ParsedResponseHead {
	int status{502};
	std::string status_text{};
	conflux::http::HttpFields headers = conflux::http::HttpFields(true);
	std::vector<std::string> set_cookies{};
	std::size_t content_length{0};
	bool has_content_length{false};
	bool chunked{false};
	bool http_1_1{false};
	bool connection_close{false};
	bool connection_keep_alive{false};
};

[[nodiscard]] bool is_redirect_status(
	int status) noexcept {
	return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

[[nodiscard]] bool same_origin(
	Url const &a,
	Url const &b) noexcept {
	return a.scheme == b.scheme && ascii_iequals(a.host, b.host) && a.port == b.port;
}

[[nodiscard]] bool is_redirect_sensitive_request_header(
	std::string_view name,
	std::span<std::string const> extra_sensitive_headers = {}) noexcept {
	return ascii_iequals(name, "authorization")
		|| ascii_iequals(name, "cookie")
		|| ascii_iequals(name, "proxy-authorization")
		|| ascii_iequals(name, "x-api-key")
		|| ascii_iequals(name, "x-api-token")
		|| ascii_iequals(name, "x-auth-token")
		|| ascii_iequals(name, "x-csrf-token")
		|| std::ranges::any_of(extra_sensitive_headers, [&](std::string_view extra) {
			   return ascii_iequals(name, extra);
		   });
}

void strip_redirect_sensitive_request_headers(
	conflux::http::HttpFields &headers,
	std::span<std::string const> extra_sensitive_headers = {}) {
	for (auto it = headers.begin(); it != headers.end();) {
		if (is_redirect_sensitive_request_header(it->first, extra_sensitive_headers)) {
			auto const name = it->first;
			auto _ = headers.erase(name);
			it = headers.begin();
		} else {
			++it;
		}
	}
}

[[nodiscard]] std::optional<Url> resolve_redirect_target(
	Url const &base,
	std::string_view location) {
	return resolve_url_reference(base, location);
}

[[nodiscard]] bool is_redirect_body_header(
	std::string_view name) noexcept {
	return (name.size() >= 8 && ascii_iequals(name.substr(0, 8), "content-"))
		|| ascii_iequals(name, "digest")
		|| ascii_iequals(name, "repr-digest")
		|| ascii_iequals(name, "expect")
		|| ascii_iequals(name, "trailer")
		|| ascii_iequals(name, "transfer-encoding");
}

void strip_redirect_body_headers(
	conflux::http::HttpFields &headers) {
	for (auto it = headers.begin(); it != headers.end();) {
		if (is_redirect_body_header(it->first)) {
			auto const name = it->first;
			auto _ = headers.erase(name);
			it = headers.begin();
		} else {
			++it;
		}
	}
}

[[nodiscard]] std::expected<std::optional<ClientRequest>, HttpError> follow_redirect_request(
	ClientRequest const &req,
	int status,
	conflux::http::HttpFields const &response_headers,
	std::span<std::string const> extra_sensitive_headers = {}) {
	if (!is_redirect_status(status)) {
		return std::nullopt;
	}
	auto const location = response_headers.header_value("location");
	if (location.empty()) {
		return std::nullopt;
	}
	if (!req.follows_redirects()) {
		return std::nullopt;
	}
	if (req.max_redirects() <= 0) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::redirect_limit,
				.phase = HttpPhase::first_byte,
				.message = "redirect limit exceeded"});
	}
	auto next_url = resolve_redirect_target(req.url(), location);
	if (!next_url) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "invalid redirect URL"});
	}
	bool const cross_origin = !same_origin(req.url(), *next_url);
	bool const drop_body = status == 303;
	conflux::http::HttpFields next_headers{req.headers().case_insensitive()};
	next_headers.clear();
	for (auto const &[k, v]: req.headers()) {
		if (ascii_iequals(k, "host")) {
			continue;
		}
		if (cross_origin && is_redirect_sensitive_request_header(k, extra_sensitive_headers)) {
			continue;
		}
		if (drop_body && is_redirect_body_header(k)) {
			continue;
		}
		next_headers.append(k, v);
	}
	auto parsed = Url::parse(next_url->str());
	if (!parsed) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = std::format("invalid redirect URL: {}", parsed.error().message)});
	}
	auto builder =
		ClientRequest::Builder{drop_body && req.method() != "HEAD" ? "GET" : req.method(), std::move(*parsed)};
	builder.headers(next_headers).verify_peer(req.verify_peer());
	if (req.has_timeouts()) {
		builder.timeouts(req.timeouts());
	}
	if (!drop_body && !req.body().empty()) {
		builder.body(req.body());
	}
	if (!cross_origin && !req.server_name().empty()) {
		builder.server_name(req.server_name());
	}
	builder.follow_redirects(req.max_redirects() - 1);
	return std::move(builder).build();
}

void accumulate_telemetry(
	HttpTelemetry &total,
	HttpTelemetry const &hop) {
	total.dns += hop.dns;
	total.connect += hop.connect;
	total.tls += hop.tls;
	total.ttfb += hop.ttfb;
	total.body += hop.body;
	if (hop.pool_wait) {
		total.pool_wait = total.pool_wait ? *total.pool_wait + *hop.pool_wait : hop.pool_wait;
	}
	total.bytes_sent += hop.bytes_sent;
	total.bytes_received += hop.bytes_received;
	total.reused_connection = hop.reused_connection;
	total.negotiated_protocol = hop.negotiated_protocol;
	total.tls_cipher = hop.tls_cipher;
	total.tls_version = hop.tls_version;
	total.tls_verified = hop.tls_verified;
	total.peer_addr = hop.peer_addr;
	total.decoded_encoding = hop.decoded_encoding;
}

[[nodiscard]] std::expected<ParsedResponseHead, HttpError> parse_http1_response_head(
	std::string_view headers_str,
	std::size_t max_body_bytes,
	std::string_view method = {}) {
	ParsedResponseHead parsed;
	std::string connection_options;
	auto const nl = headers_str.find("\r\n");
	auto const status_line = (nl != std::string_view::npos) ? headers_str.substr(0, nl) : headers_str;
	auto const sp1 = status_line.find(' ');
	if (sp1 == std::string_view::npos) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "malformed status line"});
	}
	auto const version = status_line.substr(0, sp1);
	if (version != "HTTP/1.1" && version != "HTTP/1.0") {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "unsupported HTTP version"});
	}
	parsed.http_1_1 = version == "HTTP/1.1";
	auto const rest = status_line.substr(sp1 + 1);
	auto const sp2 = rest.find(' ');
	auto const code_sv = (sp2 != std::string_view::npos) ? rest.substr(0, sp2) : rest;
	int status = 0;
	auto const [ptr, ec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), status);
	if (code_sv.size() != 3
		|| ec != std::errc{}
		|| ptr != code_sv.data() + code_sv.size()
		|| status < 100
		|| status > 599) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = std::format("invalid status code '{}'", code_sv)});
	}
	parsed.status = status;
	if (sp2 != std::string_view::npos) {
		auto const reason = rest.substr(sp2 + 1);
		if (!client_wire_detail::valid_field_value(reason)) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "invalid reason phrase"});
		}
		parsed.status_text = std::string{reason};
	}
	std::size_t pos = (nl != std::string_view::npos) ? nl + 2 : headers_str.size();
	while (pos < headers_str.size()) {
		auto const end = headers_str.find("\r\n", pos);
		auto const hdr = (end != std::string_view::npos) ? headers_str.substr(pos, end - pos) : headers_str.substr(pos);
		auto const colon = hdr.find(':');
		if (colon == std::string_view::npos) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "malformed response header"});
		}
		auto k = hdr.substr(0, colon);
		auto v = hdr.substr(colon + 1);
		if (!client_wire_detail::valid_token(k) || !client_wire_detail::valid_field_value(v)) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "invalid response header"});
		}
		v = conflux::utils::trim(v);
		if (ascii_iequals(k, "content-length")) {
			auto parsed_content_length =
				client_wire_detail::parse_content_length(v, std::numeric_limits<std::size_t>::max());
			if (!parsed_content_length) {
				return std::unexpected(std::move(parsed_content_length).error());
			}
			if (parsed.has_content_length && parsed.content_length != *parsed_content_length) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::protocol,
						.phase = HttpPhase::first_byte,
						.message = "conflicting Content-Length headers"});
			}
			parsed.content_length = *parsed_content_length;
			parsed.has_content_length = true;
			std::array<char, 20> length_buffer{};
			auto const [length_end, length_error] =
				std::to_chars(length_buffer.data(), length_buffer.data() + length_buffer.size(), parsed.content_length);
			auto _ = length_error;
			parsed.headers.set(std::string{k}, std::string{length_buffer.data(), length_end});
		} else if (ascii_iequals(k, "transfer-encoding")) {
			if (!ascii_iequals(v, "chunked")) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::protocol,
						.phase = HttpPhase::first_byte,
						.message = "unsupported Transfer-Encoding"});
			}
			if (parsed.chunked) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::protocol,
						.phase = HttpPhase::first_byte,
						.message = "duplicate Transfer-Encoding"});
			}
			parsed.chunked = true;
		} else if (ascii_iequals(k, "connection")) {
			parsed.connection_close = parsed.connection_close || header_token_contains(v, "close");
			parsed.connection_keep_alive = parsed.connection_keep_alive || header_token_contains(v, "keep-alive");
			if (!connection_options.empty()) {
				connection_options += ',';
			}
			connection_options += v;
		} else if (ascii_iequals(k, "set-cookie")) {
			parsed.set_cookies.push_back(std::string{v});
		} else if (!conflux::http::is_hop_by_hop_header(k)) {
			parsed.headers.append(std::string{k}, std::string{v});
		}
		pos = (end != std::string_view::npos) ? end + 2 : headers_str.size();
	}
	if (parsed.has_content_length && parsed.chunked) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "response has both Content-Length and chunked Transfer-Encoding"});
	}
	if (parsed.chunked && !parsed.http_1_1) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "HTTP/1.0 response has Transfer-Encoding"});
	}
	if (method != "HEAD"
		&& !must_not_have_body(parsed.status)
		&& parsed.has_content_length
		&& parsed.content_length > max_body_bytes) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::body_too_large,
				.phase = HttpPhase::first_byte,
				.message = std::format("Content-Length {} exceeds limit {}", parsed.content_length, max_body_bytes)});
	}
	for (auto const name: header_tokens(connection_options)) {
		if (ascii_iequals(name, "set-cookie")) {
			parsed.set_cookies.clear();
		}
		auto _ = parsed.headers.erase(name);
	}
	return parsed;
}

[[nodiscard]] std::expected<std::string, HttpError> build_http1_request_wire(
	ClientRequest const &req,
	conflux::http::HttpFields const &default_headers,
	bool keep_alive = false) {
	using namespace client_wire_detail;
	auto const &url = req.url();
	auto const caller_host = req.headers()["host"];
	auto const effective_headers = make_effective_request_headers(default_headers, req.headers());
	if (auto invalid = validate_request_wire_inputs(req, effective_headers, caller_host); invalid) {
		return std::unexpected(std::move(*invalid));
	}
	std::string wire;
	wire.reserve(estimate_request_wire_size(req, effective_headers, caller_host, keep_alive));
	wire += req.method();
	wire += ' ';
	url.append_origin_form_target(wire);
	wire += " HTTP/1.1\r\nHost: ";
	url.append_host_header_value(wire, caller_host);
	wire += "\r\n";

	for (auto const &header: effective_headers) {
		if (header.emit) {
			append_header_line(wire, header.name, header.value);
		}
	}
	wire += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
	if (request_has_generated_content_length(req)) {
		wire += "Content-Length: ";
		conflux::http::detail::append_decimal(wire, req.body().size());
		wire += "\r\n";
	}
	wire += "\r\n";
	return wire;
}

} // namespace conflux::http::client_wire
