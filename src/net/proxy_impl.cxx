module;

module conflux.net.proxy;

import std;
import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.http.request;
import conflux.net.http.parse_helpers;
import conflux.net.client;
import conflux.net.async_client;
import conflux.utils;

namespace http = conflux::http;
using http::HttpClient;
using http::HttpClientOptions;
using http::HttpTimeouts;

namespace conflux::http::proxy_detail {

[[nodiscard]] static bool path_prefix_matches_segment(
	std::string_view path,
	std::string_view prefix) noexcept {
	return !prefix.empty()
		&& prefix != "/"
		&& (path == prefix || (path.starts_with(prefix) && path[prefix.size()] == '/'));
}

[[nodiscard]] static std::string build_upstream_url(
	std::string_view path,
	std::string_view query,
	bool query_present,
	conflux::http::ProxyOptions const &opts) {
	std::string up_path{path};
	if (path_prefix_matches_segment(up_path, opts.path_prefix)) {
		up_path.erase(0, opts.path_prefix.size());
	}
	if (up_path.empty()) {
		up_path = "/";
	}
	if (query_present) {
		up_path.push_back('?');
		up_path.append(query);
	}
	std::string_view const scheme = opts.upstream_tls ? "https" : "http";
	if (opts.upstream_host.contains(':') && !opts.upstream_host.starts_with('[')) {
		return std::format("{}://[{}]:{}{}", scheme, opts.upstream_host, opts.upstream_port, up_path);
	}
	return std::format("{}://{}:{}{}", scheme, opts.upstream_host, opts.upstream_port, up_path);
}

[[nodiscard]] static HttpClientOptions make_client_opts(
	conflux::http::ProxyOptions const &opts) {
	HttpTimeouts t{};
	t.resolve = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds{opts.timeout_sec});
	t.connect = t.resolve;
	t.tls = t.resolve;
	t.write = t.connect;
	t.first_byte = t.resolve;
	t.between_bytes = t.resolve;
	HttpClientOptions co{};
	co.default_timeouts = t;
	return co;
}

[[nodiscard]] static Response terminal_response(
	std::string_view method) {
	return Response{
		.status = method == "OPTIONS" ? 204 : 501,
		.status_text = method == "OPTIONS" ? "No Content" : "Not Implemented",
		.content_type = {}};
}

[[nodiscard]] static std::expected<std::optional<std::uint64_t>, Response> forwarding_limit(
	RequestView const &req,
	ProxyOptions const &opts) {
	if (!is_valid_header_name(opts.via_pseudonym)) {
		return std::unexpected(Response::internal_error());
	}
	if (req.headers.header_count("authorization") > 1
		|| req.headers.header_count("content-type") > 1
		|| req.headers.header_count("cookie") > 1) {
		return std::unexpected(Response::bad_request("Ambiguous request fields"));
	}
	if (req.method != "OPTIONS" && req.method != "TRACE") {
		return std::optional<std::uint64_t>{};
	}
	auto const count = req.headers.header_count("max-forwards");
	if (count == 0) {
		return std::optional<std::uint64_t>{};
	}
	auto const value = req.headers.header_value("max-forwards");
	if (count != 1 || value.empty() || !std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; })) {
		return std::unexpected(Response::bad_request("Invalid Max-Forwards"));
	}
	std::uint64_t limit{};
	auto const [end, error] = std::from_chars(value.data(), value.data() + value.size(), limit);
	if (error == std::errc::result_out_of_range) {
		return std::optional{std::numeric_limits<std::uint64_t>::max()};
	}
	if (error != std::errc{} || end != value.data() + value.size()) {
		return std::unexpected(Response::bad_request("Invalid Max-Forwards"));
	}
	if (limit == 0) {
		return std::unexpected(terminal_response(req.method));
	}
	return std::optional{limit - 1};
}

[[nodiscard]] static std::string via_value(
	std::string_view version,
	std::string_view pseudonym) {
	if (version.empty()) {
		version = "HTTP/1.1";
	}
	return std::format("{} {}", version.starts_with("HTTP/") ? version.substr(5) : version, pseudonym);
}

[[nodiscard]] static http::ClientRequest::Builder apply_headers(
	http::ClientRequest::Builder builder,
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts,
	std::optional<std::uint64_t> max_forwards) {
	HttpFields headers{true};
	auto const connection = req.headers["connection"];
	bool const multiple_connection_fields = req.headers.count("connection") > 1;
	for (auto const &[name, value]: req.headers) {
		if (conflux::http::is_request_controlled_header(name)
			|| conflux::http::is_connection_nominated_header(
				req.headers,
				name,
				connection,
				multiple_connection_fields)) {
			continue;
		}
		headers.append(std::string{name}, std::string{value});
	}
	if (max_forwards) {
		std::string decremented;
		detail::append_decimal(decremented, *max_forwards);
		headers.set("Max-Forwards", std::move(decremented));
	}
	headers.append("Via", via_value(req.version, opts.via_pseudonym));
	builder.headers(headers);
	builder.header("X-Forwarded-For", req.remote_addr);
	if (opts.preserve_host) {
		builder.header("Host", req.headers["host"]);
	}
	if (!req.body.empty()) {
		builder.body_view(req.body);
	}
	return builder;
}

[[nodiscard]] static conflux::http::Response build_response(
	http::ClientResponse &&r,
	std::string_view method,
	ProxyOptions const &opts) {
	conflux::http::Response out;
	out.status = r.head.status;
	out.status_text = std::move(r.head.status_text);
	out.headers = std::move(r.head.headers);
	out.headers.append("Via", via_value(r.head.version, opts.via_pseudonym));
	out.set_cookies = std::move(r.head.set_cookies);
	if (auto const ct = out.headers["content-type"]; !ct.empty()) {
		out.content_type = std::string{ct};
	}
	out.set_text_body(std::move(r.body));
	if (method == "HEAD" || out.status == 304) {
		auto const length = conflux::http::parse_content_length_value(std::as_const(out.headers)["content-length"]);
		if (length) {
			out.content_length_hint = *length;
		}
	}
	return out;
}

[[nodiscard]] conflux::http::Response perform_proxy_request(
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts,
	HttpClient &client) {
	auto limit = forwarding_limit(req, opts);
	if (!limit) {
		return std::move(limit).error();
	}
	auto builder = apply_headers(
		http::ClientRequest::method(req.method, build_upstream_url(req.path, req.query_string, req.has_query(), opts)),
		req,
		opts,
		*limit);
	builder.timeouts(make_client_opts(opts).default_timeouts);
	auto result = client.blocking_send(std::move(builder).build());
	if (!result) {
		return conflux::http::Response::bad_gateway();
	}
	return build_response(std::move(*result), req.method, opts);
}

[[nodiscard]] wroot::Task<conflux::http::Response> perform_proxy_request_async(
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts,
	SocketTaskRing &ring) {
	auto limit = forwarding_limit(req, opts);
	if (!limit) {
		co_return std::move(limit).error();
	}
	auto co = make_client_opts(opts);
	co.default_timeouts.write = co.default_timeouts.connect;
	HttpClient client{std::move(co)};
	auto builder = apply_headers(
		http::ClientRequest::method(req.method, build_upstream_url(req.path, req.query_string, req.has_query(), opts)),
		req,
		opts,
		*limit);
	builder.timeouts(client.options().default_timeouts);
	auto result = co_await http::async_send(client, ring, std::move(builder).build());
	if (!result) {
		co_return conflux::http::Response::bad_gateway();
	}
	co_return build_response(std::move(*result), req.method, opts);
}

} // namespace conflux::http::proxy_detail

namespace conflux::http {

conflux::http::Response blocking_proxy(
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts) {
	auto co = proxy_detail::make_client_opts(opts);
	co.default_timeouts.write = co.default_timeouts.connect;
	HttpClient client{std::move(co)};
	return blocking_proxy(req, opts, client);
}

conflux::http::Response blocking_proxy(
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts,
	HttpClient &client) {
	return proxy_detail::perform_proxy_request(req, opts, client);
}

wroot::Task<conflux::http::Response> async_proxy(
	conflux::http::RequestView const &req,
	conflux::http::ProxyOptions const &opts,
	SocketTaskRing &ring) {
	co_return co_await proxy_detail::perform_proxy_request_async(req, opts, ring);
}

} // namespace conflux::http
