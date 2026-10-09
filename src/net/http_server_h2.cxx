module;
#include <cstddef> // must precede openssl/nghttp2: establishes C++ linkage for __is_constant_evaluated before extern "C" blocks re-include c++config.h

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
#endif
#if CONFLUX_HAS_HTTP2
	#include <nghttp2/nghttp2.h>
#endif
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

module conflux.net.http_server:h2;

import std;
import conflux.types;
import std.compat;

import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.router;
import conflux.file_map;
import conflux.net.detail.direct_slot_pool;
import conflux.net.vhost;
import conflux.net.config;
import conflux.net.http1_parser;
import conflux.net.http.parse_helpers;
import conflux.net.http_server_helpers;
import conflux.net.http_server_config;
import conflux.uring;
import conflux.uring.completion;
import conflux.work;
import conflux.file_io;
import conflux.socket_io;
import conflux.utils;
#if CONFLUX_HAS_HTTP2
import conflux.net.http2;
#endif
#if CONFLUX_HAS_HTTP3
import conflux.net.http3;
#endif
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
import :state;
using namespace conflux::socket_io;

#if CONFLUX_HTTP_TRACE
	#define HTTP_TRACE(MSG) conflux::utils::eprintln(std::format("http_trace {}", (MSG)))
#else
	#define HTTP_TRACE(MSG) ((void)0)
#endif

#if CONFLUX_HAS_HTTP2
static constexpr std::size_t kH2PendingSendCap = std::size_t{64} * 1024;
struct H2RequestLease {
	std::string method{};
	std::string path{};
	conflux::http::HttpFields headers{};
	std::string body{};
	conflux::http::HttpFieldsView query{};
	conflux::http::HttpFieldsView form{};
	conflux::http::HttpFieldsView cookies{};
	std::vector<conflux::http::UploadedFile> files{};
};

[[nodiscard]] bool h2_request_pseudo_headers_complete(
	H2Stream &stream) {
	auto const host = std::as_const(stream.headers)["host"];
	if (stream.headers.count("host") > 1
		|| (!host.empty() && !conflux::http::is_valid_authority(host))
		|| (stream.seen_authority
			&& (stream.authority.empty() || !conflux::http::is_valid_authority(stream.authority)))) {
		return false;
	}
	if (stream.seen_authority) {
		if (!host.empty() && !conflux::http::ascii_iequals(host, stream.authority)) {
			return false;
		}
		stream.headers.set("host", stream.authority);
	}
	return stream.seen_method
		&& stream.seen_path
		&& stream.seen_scheme
		&& !stream.method.empty()
		&& !stream.path.empty()
		&& !stream.scheme.empty();
}

// ---------------------------------------------------------------------------
void Ring::h2_reject_stream(
	H2ConnCtx const &ctx,
	nghttp2_session *session,
	H2Stream &stream,
	std::int32_t stream_id,
	std::uint32_t error_code) {
	stream.rejected = true;
	auto const submitted = nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, stream_id, error_code);
	if (submitted != 0) {
		conflux::utils::eprintln(
			std::format("HTTP/2 stream {} reset failed: {}", stream_id, nghttp2_strerror(submitted)));
		ctx.ring->queue_close(ctx.fd);
	}
}

[[nodiscard]] bool Ring::h2_receive_client_frames(
	Conn &conn,
	std::string_view incoming) {
	if (conn.h2_session == nullptr) {
		return true;
	}
	bool const buffered = !conn.h2_prevalidate_pending.empty();
	if (!buffered && !incoming.empty()) {
		conn.h2_frame_started = std::chrono::steady_clock::now();
	}
	if (buffered) {
		conn.h2_prevalidate_pending.append(incoming);
	}
	std::string_view const bytes = buffered ? std::string_view{conn.h2_prevalidate_pending} : incoming;
	std::size_t offset = 0;
	std::size_t forwarded = 0;
	auto receive_until = [&](std::size_t end) {
		if (end == forwarded) {
			return true;
		}
		auto const consumed = nghttp2_session_mem_recv(
			conn.h2_session.get(),
			reinterpret_cast<std::uint8_t const *>(bytes.data() + forwarded),
			end - forwarded);
		if (consumed < 0) {
			queue_close(conn.fd);
			return false;
		}
		forwarded = end;
		return true;
	};
	constexpr std::string_view client_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
	if (!conn.h2_client_preface_seen) {
		if (!client_preface.starts_with(bytes.substr(0, std::min(bytes.size(), client_preface.size())))) {
			queue_close(conn.fd);
			return false;
		}
		if (bytes.size() < client_preface.size()) {
			if (!buffered) {
				conn.h2_prevalidate_pending.assign(bytes);
			}
			return true;
		}
		offset = client_preface.size();
		conn.h2_client_preface_seen = true;
	}
	while (bytes.size() - offset >= 9) {
		auto const *frame = reinterpret_cast<unsigned char const *>(bytes.data() + offset);
		auto const length = (std::size_t{frame[0]} << 16U) | (std::size_t{frame[1]} << 8U) | std::size_t{frame[2]};
		if (length > nghttp2_session_get_local_settings(conn.h2_session.get(), NGHTTP2_SETTINGS_MAX_FRAME_SIZE)) {
			auto const submitted = nghttp2_session_terminate_session(conn.h2_session.get(), NGHTTP2_FRAME_SIZE_ERROR);
			if (submitted != 0) {
				conflux::utils::eprintln(
					std::format("HTTP/2 GOAWAY submission failed: {}", nghttp2_strerror(submitted)));
				queue_close(conn.fd);
			}
			return false;
		}
		if (bytes.size() - offset - 9 < length) {
			break;
		}
		auto const type = frame[3];
		auto const stream_id = static_cast<std::int32_t>(
			(std::uint32_t{frame[5] & 0x7fU} << 24U)
			| (std::uint32_t{frame[6]} << 16U)
			| (std::uint32_t{frame[7]} << 8U)
			| std::uint32_t{frame[8]});
		if (type == NGHTTP2_HEADERS && (frame[4] & NGHTTP2_FLAG_END_HEADERS) == 0) {
			conn.h2_continuation_stream = stream_id;
		} else if (
			type == NGHTTP2_CONTINUATION
			&& conn.h2_continuation_stream == stream_id
			&& (frame[4] & NGHTTP2_FLAG_END_HEADERS) != 0) {
			conn.h2_continuation_stream = 0;
		}

		if (type == NGHTTP2_PRIORITY) {
			if (stream_id == 0) {
				auto const submitted = nghttp2_session_terminate_session(conn.h2_session.get(), NGHTTP2_PROTOCOL_ERROR);
				if (submitted != 0) {
					conflux::utils::eprintln(
						std::format("HTTP/2 GOAWAY submission failed: {}", nghttp2_strerror(submitted)));
					queue_close(conn.fd);
				}
				return false;
			}
			if (length != 5 && conn.h2_continuation_stream == 0) {
				if (!receive_until(offset)) {
					return false;
				}
				auto const result = nghttp2_submit_rst_stream(
					conn.h2_session.get(),
					NGHTTP2_FLAG_NONE,
					stream_id,
					NGHTTP2_FRAME_SIZE_ERROR);
				if (result != 0) {
					conflux::utils::eprintln(
						std::format("HTTP/2 PRIORITY rejection failed: {}", nghttp2_strerror(result)));
					queue_close(conn.fd);
					return false;
				}
				offset += 9 + length;
				forwarded = offset;
				continue;
			}
		}
		if (type == NGHTTP2_RST_STREAM && stream_id != 0) {
			conn.h2_closed_streams.insert(stream_id);
			if (conn.h2_closed_streams.size() > 256) {
				conn.h2_closed_streams.erase(conn.h2_closed_streams.begin());
			}
		}

		if (type == NGHTTP2_HEADERS && stream_id != 0 && conn.h2_closed_streams.contains(stream_id)) {
			auto const submitted = nghttp2_session_terminate_session(conn.h2_session.get(), NGHTTP2_STREAM_CLOSED);
			if (submitted != 0) {
				conflux::utils::eprintln(
					std::format("HTTP/2 GOAWAY submission failed: {}", nghttp2_strerror(submitted)));
				queue_close(conn.fd);
			}
			return false;
		}

		offset += 9 + length;
	}
	if (!receive_until(offset)) {
		return false;
	}
	if (buffered) {
		conn.h2_prevalidate_pending.erase(0, offset);
	} else {
		conn.h2_prevalidate_pending.assign(bytes.substr(offset));
	}
	if (conn.h2_prevalidate_pending.empty()) {
		conn.h2_frame_started = {};
	} else if (offset != 0) {
		conn.h2_frame_started = std::chrono::steady_clock::now();
	}
	return true;
}

[[nodiscard]] bool Ring::h2_valid_regular_header_name(
	std::string_view name) noexcept {
	if (!conflux::http::is_valid_header_name(name)) {
		return false;
	}
	for (char const c: name) {
		if (c >= 'A' && c <= 'Z') {
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool Ring::h2_forbidden_connection_header(
	std::string_view name) noexcept {
	return name == "connection"
		|| name == "keep-alive"
		|| name == "proxy-connection"
		|| name == "transfer-encoding"
		|| name == "upgrade";
}

ssize_t Ring::h2_send_cb(
	nghttp2_session * /*unused*/,
	std::uint8_t const *data,
	std::size_t length,
	int /*unused*/,
	void *user_data) {
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	if (conn.h2_pending_send.size() >= kH2PendingSendCap) {
		return NGHTTP2_ERR_WOULDBLOCK;
	}
	auto const available = kH2PendingSendCap - conn.h2_pending_send.size();
	auto const to_copy = std::min(length, available);
	conn.h2_pending_send.append(reinterpret_cast<char const *>(data), to_copy);
	return static_cast<ssize_t>(to_copy);
}

int Ring::h2_on_begin_headers_cb(
	nghttp2_session * /*unused*/,
	nghttp2_frame const *frame,
	void *user_data) {
	if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
		return 0;
	}
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	conn.h2_streams.emplace(frame->hd.stream_id, H2Stream{.request_started = std::chrono::steady_clock::now()});
	return 0;
}

// Populate H2Stream fields from pseudo-headers and regular headers.
int Ring::h2_on_header_cb(
	nghttp2_session *session,
	nghttp2_frame const *frame,
	std::uint8_t const *name,
	std::size_t namelen,
	std::uint8_t const *header_value,
	std::size_t valuelen,
	std::uint8_t /*unused*/,
	void *user_data) {
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	auto it = conn.h2_streams.find(frame->hd.stream_id);
	if (it == conn.h2_streams.end()) {
		return 0;
	}
	auto &stream = it->second;
	if (stream.rejected) {
		return 0;
	}
	std::string_view const n{reinterpret_cast<char const *>(name), namelen};
	std::string_view const v{reinterpret_cast<char const *>(header_value), valuelen};
	if (stream.header_count == std::numeric_limits<std::size_t>::max()
		|| namelen > std::numeric_limits<std::size_t>::max() - valuelen
		|| stream.header_list_size > std::numeric_limits<std::size_t>::max() - namelen - valuelen) {
		h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
		return 0;
	}
	constexpr std::size_t kHeaderLineSeparatorSize = 2;
	++stream.header_count;
	stream.header_list_size += namelen + valuelen;
	if (stream.header_count > ctx->ring->parser_limits.max_headers
		|| stream.header_list_size > ctx->ring->parser_limits.max_header_block_size
		|| ctx->ring->parser_limits.max_header_line_size < kHeaderLineSeparatorSize
		|| namelen > ctx->ring->parser_limits.max_header_line_size - kHeaderLineSeparatorSize
		|| valuelen > ctx->ring->parser_limits.max_header_line_size - kHeaderLineSeparatorSize - namelen
		|| (n == ":path" && valuelen > ctx->ring->parser_limits.max_request_line_size)) {
		h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
		return 0;
	}
	if (frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
		if (n.starts_with(":") || !h2_valid_regular_header_name(n) || h2_forbidden_connection_header(n)) {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
		}
		return 0;
	}
	if (n.starts_with(":")) {
		if (stream.regular_header_seen) {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
		if (n == ":method") {
			if (stream.seen_method) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			stream.seen_method = true;
			stream.method = std::string{v};
			stream.head_only = v == "HEAD";
		} else if (n == ":path") {
			if (stream.seen_path) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			stream.seen_path = true;
			stream.path = std::string{v};
		} else if (n == ":scheme") {
			if (stream.seen_scheme) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			stream.seen_scheme = true;
			stream.scheme = std::string{v};
		} else if (n == ":authority") {
			if (stream.seen_authority) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			stream.seen_authority = true;
			stream.authority = std::string{v};
		} else {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
	} else {
		stream.regular_header_seen = true;
		if (!h2_valid_regular_header_name(n) || h2_forbidden_connection_header(n)) {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
		if (n == "te" && !conflux::http::ascii_iequals(v, "trailers")) {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
		if (n == "content-type") {
			if (std::exchange(stream.seen_content_type, true)) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
		}
		if (n == "content-length") {
			if (stream.seen_content_length) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			auto parsed_content_length = conflux::http::parse_content_length_limited(v, ctx->ring->max_body_size);
			if (parsed_content_length) {
				stream.expected_body_size = *parsed_content_length;
			} else {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_CANCEL);
				return 0;
			}
			stream.seen_content_length = true;
		}
		if (n == "cookie") {
			auto &cookies = stream.headers["cookie"];
			if (!cookies.empty()) {
				cookies += "; ";
			}
			cookies += v;
		} else {
			stream.headers.emplace_back(std::string{n}, std::string{v});
		}
	}
	return 0;
}

int Ring::h2_on_data_chunk_cb(
	nghttp2_session *session,
	std::uint8_t /*unused*/,
	std::int32_t stream_id,
	std::uint8_t const *data,
	std::size_t len,
	void *user_data) {
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	auto it = conn.h2_streams.find(stream_id);
	if (it != conn.h2_streams.end()) {
		auto &stream = it->second;
		if (stream.rejected || stream.cancel_upload_after_response) {
			return 0;
		}
		if (len > ctx->ring->max_body_size || stream.body_received > ctx->ring->max_body_size - len) {
			if (stream.upload_body) {
				stream.upload_body->fail(
					conflux::http::UploadError{
						.kind = conflux::http::UploadErrorKind::body_too_large,
						.detail = "HTTP/2 upload exceeds configured body limit"});
				std::scoped_lock lk{ctx->ring->metrics_mu_};
				++ctx->ring->upload_counters_.body_too_large;
			}
			h2_reject_stream(*ctx, session, stream, stream_id, NGHTTP2_CANCEL);
			return 0;
		}
		if (stream.seen_content_length && len > stream.expected_body_size - stream.body_received) {
			if (stream.upload_body) {
				stream.upload_body->fail(
					conflux::http::UploadError{
						.kind = conflux::http::UploadErrorKind::content_length_mismatch,
						.detail = "HTTP/2 upload exceeds content-length"});
				std::scoped_lock lk{ctx->ring->metrics_mu_};
				++ctx->ring->upload_counters_.content_length_mismatch;
			}
			h2_reject_stream(*ctx, session, stream, stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
		stream.body_received += len;
		if (stream.upload_body) {
			{
				std::scoped_lock lk{ctx->ring->metrics_mu_};
				ctx->ring->upload_counters_.bytes_received += len;
			}
			if (len > 0) {
				auto pushed = stream.upload_body->push(std::string{reinterpret_cast<char const *>(data), len});
				if (!pushed) {
					{
						std::scoped_lock lk{ctx->ring->metrics_mu_};
						switch (pushed.error().kind) {
						case conflux::http::UploadErrorKind::body_too_large:
							++ctx->ring->upload_counters_.body_too_large;
							break;
						case conflux::http::UploadErrorKind::content_length_mismatch:
							++ctx->ring->upload_counters_.content_length_mismatch;
							break;
						case conflux::http::UploadErrorKind::disconnected:
							++ctx->ring->upload_counters_.disconnected;
							break;
						case conflux::http::UploadErrorKind::io_error:
							++ctx->ring->upload_counters_.queue_backpressure_events;
							break;
						case conflux::http::UploadErrorKind::malformed_body:
						case conflux::http::UploadErrorKind::timeout:
						case conflux::http::UploadErrorKind::cancelled     : break;
						}
					}
					stream.upload_body->fail(std::move(pushed).error());
					stream.cancel_upload_after_response = true;
				}
			}
			return 0;
		}
		auto const budget = ctx->ring->max_h2_buffered_body_bytes;
		if (len > budget || conn.h2_buffered_body_bytes > budget - len) {
			h2_reject_stream(*ctx, session, stream, stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
			return 0;
		}
		stream.body.append(reinterpret_cast<char const *>(data), len);
		stream.buffered_body_bytes += len;
		conn.h2_buffered_body_bytes += len;
	}
	return 0;
}

// Data provider: feed response body bytes to nghttp2's framing layer.
// Handles both static responses and SSE streaming.
[[nodiscard]] int finish_h2_data(
	nghttp2_session *session,
	std::int32_t stream_id,
	H2Stream &stream,
	std::uint32_t *data_flags) {
	*data_flags |= NGHTTP2_DATA_FLAG_EOF;
	if (stream.response_trailers.empty()) {
		return 0;
	}
	*data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
	std::vector<nghttp2_nv> nva;
	nva.reserve(stream.response_trailers.size());
	for (auto const &[n, v]: stream.response_trailers) {
		if (!conflux::http::is_valid_header_name(n)
			|| !conflux::http::is_valid_header_value(v)
			|| conflux::http::is_response_framing_header(n)) {
			continue;
		}
		nva.push_back(
			{reinterpret_cast<std::uint8_t *>(const_cast<char *>(n.data())),
			 reinterpret_cast<std::uint8_t *>(const_cast<char *>(v.data())),
			 n.size(),
			 v.size(),
			 NGHTTP2_NV_FLAG_NONE});
	}
	auto const submitted = nghttp2_submit_trailer(session, stream_id, nva.data(), nva.size());
	if (submitted != 0) {
		return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
	}
	stream.response_trailers.clear();
	return 0;
}

ssize_t Ring::h2_read_cb(
	nghttp2_session *session,
	std::int32_t stream_id,
	std::uint8_t *buf,
	std::size_t length,
	std::uint32_t *data_flags,
	nghttp2_data_source *source,
	void * /*user_data*/) {
	auto &stream = *static_cast<H2Stream *>(source->ptr);

	// SSE streaming path: drain from the channel, defer when empty.
	if (stream.sse_channel) {
		if (stream.h2_sse_off >= stream.h2_sse_buf.size()) {
			stream.h2_sse_buf = stream.sse_channel->drain();
			stream.h2_sse_off = 0;
		}
		if (stream.h2_sse_off >= stream.h2_sse_buf.size()) {
			stream.h2_sse_buf.clear();
			stream.h2_sse_off = 0;
			if (stream.sse_channel->is_closed()) {
				return finish_h2_data(session, stream_id, stream, data_flags);
			}
			return NGHTTP2_ERR_DEFERRED;
		}
		auto const remaining = stream.h2_sse_buf.size() - stream.h2_sse_off;
		auto const to_copy = std::min(remaining, length);
		std::copy_n(stream.h2_sse_buf.data() + stream.h2_sse_off, to_copy, buf);
		stream.h2_sse_off += to_copy;
		if (stream.h2_sse_off >= stream.h2_sse_buf.size()) {
			stream.h2_sse_buf.clear();
			stream.h2_sse_off = 0;
		}
		// Don't set EOF — channel may produce more events.
		return static_cast<ssize_t>(to_copy);
	}

	// Static response body path.
	auto remaining = stream.response_body.size() - stream.response_off;
	auto to_copy = std::min(remaining, length);
	memcpy(buf, std::span{stream.response_body}.subspan(stream.response_off).data(), to_copy);
	stream.response_off += to_copy;
	if (to_copy != 0) {
		stream.response_progress = std::chrono::steady_clock::now();
	}
	if (stream.response_off >= stream.response_body.size()) {
		// If the response carries trailers, suppress the END_STREAM flag on the
		// DATA frame so we can send a HEADERS frame with the trailers after.
		if (auto const rc = finish_h2_data(session, stream_id, stream, data_flags); rc != 0) {
			return rc;
		}
	}
	return static_cast<ssize_t>(to_copy);
}

[[nodiscard]] bool Ring::h2_try_start_upload_request(
	Conn &conn,
	H2Stream &stream,
	std::int32_t stream_id,
	nghttp2_session *session) {
	if (stream.upload_dispatched || stream.upload_body || stream.rejected) {
		return stream.upload_body != nullptr;
	}
	if (!h2_request_pseudo_headers_complete(stream)) {
		h2_reject_stream(*conn.h2_ctx, session, stream, stream_id, NGHTTP2_PROTOCOL_ERROR);
		return false;
	}

	if (!has_context_routes()) {
		return false;
	}
	auto request_lease = std::make_shared<H2RequestLease>();
	request_lease->method = stream.method;
	request_lease->path = stream.path;
	request_lease->headers = stream.headers;

	std::string_view const method = request_lease->method;
	auto const target = conflux::http::split_path_query(request_lease->path);
	std::string_view const path = target.path;
	std::string_view const version = "HTTP/2";
	conflux::http::HttpFieldsView const params;
	std::string_view const body;
	if (!conflux::http::populate_request_parts(
			target,
			request_lease->headers,
			body,
			request_lease->query,
			request_lease->form,
			request_lease->cookies,
			request_lease->files,
			parser_limits.max_parameter_fields,
			false)) {
		h2_reject_stream(*conn.h2_ctx, session, stream, stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
		return false;
	}
	conflux::http::HttpFieldsView upload_form;
	std::span<conflux::http::UploadedFile const> upload_files;
	conflux::http::RequestView const upload_req{
		method,
		path,
		target.query,
		version,
		conn.remote_addr,
		true,
		params,
		request_lease->headers,
		request_lease->query,
		upload_form,
		request_lease->cookies,
		upload_files,
		{},
		target.has_query()};

	auto upload_body = std::make_shared<conflux::http::detail::UploadBodyState>(
		stream.seen_content_length ? std::optional<std::uint64_t>{stream.expected_body_size} : std::nullopt,
		upload_stream_queue_capacity);
	if (stream.end_stream_seen) {
		upload_body->finish();
	}
	conflux::http::Response resp;
	try {
		auto dispatched = try_dispatch_context(upload_req, upload_body);
		if (!dispatched) {
			return false;
		}
		{
			std::scoped_lock lk{metrics_mu_};
			++upload_counters_.streams_started;
		}
		resp = std::move(*dispatched);
	} catch (...) { resp = conflux::http::Response::internal_error(); }

	stream.upload_body = std::move(upload_body);
	stream.upload_dispatched = true;

	if (resp.is_deferred()) {
		auto deferred_response = resp.take_deferred_response();
		deferred_response->keep_alive(request_lease);
		stream.deferred_request_storage = request_lease;
		if (auto ready = deferred_response->take_ready()) {
			h2_submit_response(conn, stream_id, std::move(*ready));
			return true;
		}
		stream.deferred_efd = deferred_response->eventfd_fd();
		queue_deferred_wait(conn.fd, stream.deferred_efd, std::move(deferred_response), stream_id);
		return true;
	}
	h2_submit_response(conn, stream_id, std::move(resp));
	return true;
}

void Ring::h2_submit_response(
	Conn &conn,
	std::int32_t stream_id,
	conflux::http::Response resp) {
	auto it = conn.h2_streams.find(stream_id);
	if (it == conn.h2_streams.end()) {
		return;
	}
	auto &stream = it->second;
	if (resp.is_deferred()) {
		auto deferred = resp.take_deferred_response();
		deferred->keep_alive(stream.deferred_request_storage);
		if (auto ready = deferred->take_ready()) {
			h2_submit_response(conn, stream_id, std::move(*ready));
			return;
		}
		stream.deferred_efd = deferred->eventfd_fd();
		conn.h2_ctx->ring->queue_deferred_wait(conn.fd, stream.deferred_efd, std::move(deferred), stream_id);
		return;
	}

	if (stream.upload_body != nullptr && stream.upload_body->take_multipart_parse_error()) {
		std::scoped_lock lk{conn.h2_ctx->ring->metrics_mu_};
		++conn.h2_ctx->ring->upload_counters_.multipart_parse_errors;
	}
	bool const prelude_rejected_upload = stream.upload_body != nullptr && stream.upload_body->prelude_rejected();
	bool const cancel_upload = stream.upload_body != nullptr && !stream.end_stream_seen;
	if (cancel_upload) {
		if (!prelude_rejected_upload) {
			stream.upload_body->abandon_consumer();
		}
		stream.upload_body.reset();
		if (!prelude_rejected_upload) {
			std::scoped_lock lk{conn.h2_ctx->ring->metrics_mu_};
			++conn.h2_ctx->ring->upload_counters_.canceled_by_handler;
		}
	} else if (prelude_rejected_upload) {
		stream.upload_body.reset();
		stream.rejected = true;
	}

	if (resp.is_ws_upgrade()) {
		resp = conflux::http::Response::internal_error("websocket upgrades unsupported over HTTP/2");
	}
	if ((resp.is_mapped_file() || resp.is_streamed_file())
		&& !resp.head_only
		&& !stream.head_only
		&& resp.status != 205
		&& !conflux::http::must_not_have_body(resp.status)) {
		resp = conflux::http::Response::internal_error("file response payloads unsupported over HTTP/2");
	}

	bool const suppress_body =
		resp.head_only || stream.head_only || resp.status == 205 || conflux::http::must_not_have_body(resp.status);
	bool const is_sse_resp = resp.is_sse() && !suppress_body;
	bool const include_length =
		!is_sse_resp
		&& (resp.status == 304 ? resp.content_length_hint != 0 : !conflux::http::must_not_have_body(resp.status));
	std::string const status_str = std::to_string(resp.status);
	std::string const clen_str = std::to_string(
		resp.status == 205 ? 0 : (resp.status == 304 ? resp.content_length_hint : resp.content_length()));
	auto const has_alt_svc =
		conn.h2_ctx != nullptr && conn.h2_ctx->ring != nullptr && !conn.h2_ctx->ring->alt_svc_header.empty();
	std::vector<nghttp2_nv> nva;
	nva.reserve(
		3 + (include_length ? 1U : 0U) + resp.headers.size() + resp.set_cookies.size() + (has_alt_svc ? 1U : 0U));
	auto push_nv = [&nva](std::string_view name, std::string_view value, std::uint8_t flags = NGHTTP2_NV_FLAG_NONE) {
		nva.push_back(
			{reinterpret_cast<std::uint8_t *>(const_cast<char *>(name.data())),
			 reinterpret_cast<std::uint8_t *>(const_cast<char *>(value.data())),
			 name.size(),
			 value.size(),
			 flags});
	};
	push_nv(":status", status_str, NGHTTP2_NV_FLAG_NO_COPY_NAME);
	auto const supplied_date = resp.headers.header_value("Date");
	push_nv(
		"date",
		supplied_date.empty() || !conflux::http::is_valid_header_value(supplied_date) ? conflux::http::http_date_now() :
																						supplied_date,
		NGHTTP2_NV_FLAG_NO_COPY_NAME);
	auto const supplied_type = resp.headers.header_value("Content-Type");
	auto const content_type = supplied_type.empty() ? std::string_view{resp.content_type} : supplied_type;
	if (!content_type.empty() && conflux::http::is_valid_header_value(content_type)) {
		push_nv("content-type", content_type, NGHTTP2_NV_FLAG_NO_COPY_NAME);
	}
	if (include_length) {
		push_nv("content-length", clen_str, NGHTTP2_NV_FLAG_NO_COPY_NAME);
	}
	auto const connection = resp.headers.header_value("connection");
	bool const multiple_connection_fields = resp.headers.header_count("connection") > 1;
	for (auto const &[k, v]: resp.headers) {
		if (conflux::http::is_valid_header_name(k)
			&& conflux::http::is_valid_header_value(v)
			&& !conflux::http::is_response_framing_header(k)
			&& !(suppress_body && conflux::http::ascii_iequals(k, "Content-Digest"))
			&& !conflux::http::ascii_iequals(k, "date")
			&& !conflux::http::ascii_iequals(k, "content-type")
			&& !conflux::http::is_connection_nominated_header(
				resp.headers,
				k,
				connection,
				multiple_connection_fields)) {
			push_nv(k, v);
		}
	}
	for (auto const &sc: resp.set_cookies) {
		if (!conflux::http::is_valid_header_value(sc)) {
			continue;
		}
		push_nv("set-cookie", sc, NGHTTP2_NV_FLAG_NO_COPY_NAME);
	}
	if (has_alt_svc) {
		push_nv("alt-svc", conn.h2_ctx->ring->alt_svc_header, NGHTTP2_NV_FLAG_NO_COPY_NAME);
	}

	stream.response_body = suppress_body ? std::string{} : resp.take_text_body();
	stream.response_off = 0;
	stream.response_progress = std::chrono::steady_clock::now();
	stream.response_trailers = suppress_body ? conflux::http::HttpFields{} : std::move(resp.trailers);

	nghttp2_data_provider prd{};
	prd.read_callback = h2_read_cb;
	prd.source.ptr = &stream;

	if (is_sse_resp) {
		stream.sse_channel = resp.take_sse_channel();
		stream.h2_sse_buf.clear();
		stream.h2_sse_off = 0;
	}

	auto const submitted = nghttp2_submit_response(
		conn.h2_session.get(),
		stream_id,
		nva.data(),
		nva.size(),
		(stream.response_body.empty() && stream.response_trailers.empty() && !is_sse_resp) ? nullptr : &prd);
	if (submitted != 0) {
		conflux::utils::eprintln(
			std::format("HTTP/2 response submission failed for stream {}: {}", stream_id, nghttp2_strerror(submitted)));
		conn.h2_ctx->ring->cancel_sse_wait(std::exchange(stream.sse_poll_slot, -1));
		if (stream.sse_channel) {
			stream.sse_channel->close();
		}
		h2_reject_stream(*conn.h2_ctx, conn.h2_session.get(), stream, stream_id, NGHTTP2_INTERNAL_ERROR);
		return;
	}
	stream.cancel_upload_after_response = cancel_upload;
	if (is_sse_resp) {
		conn.h2_ctx->ring->queue_sse_wait(conn.h2_ctx->fd, stream_id);
	}
}

int Ring::h2_on_frame_send_cb(
	nghttp2_session *session,
	nghttp2_frame const *frame,
	void *user_data) {
	if ((frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA)
		|| (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) == 0) {
		return 0;
	}
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	auto const it = conn.h2_streams.find(frame->hd.stream_id);
	if (it != conn.h2_streams.end() && it->second.cancel_upload_after_response && !it->second.end_stream_seen) {
		auto const submitted =
			nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_NO_ERROR);
		if (submitted != 0) {
			return NGHTTP2_ERR_CALLBACK_FAILURE;
		}
	}
	return 0;
}

int Ring::h2_on_frame_recv_cb(
	nghttp2_session *session,
	nghttp2_frame const *frame,
	void *user_data) {
	if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA) {
		return 0;
	}

	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	auto it = conn.h2_streams.find(frame->hd.stream_id);
	if (it == conn.h2_streams.end()) {
		return 0;
	}
	auto &stream = it->second;
	if (stream.cancel_upload_after_response) {
		stream.end_stream_seen = stream.end_stream_seen || (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
		return 0;
	}
	if (stream.rejected) {
		return 0;
	}
	if (frame->hd.type == NGHTTP2_HEADERS && !stream.upload_dispatched) {
		constexpr std::size_t kRequestLineOverhead = 10;
		bool const complete = (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
		bool const initial = frame->headers.cat == NGHTTP2_HCAT_REQUEST;
		if (initial
			&& (ctx->ring->parser_limits.max_request_line_size < kRequestLineOverhead
				|| stream.method.size() > ctx->ring->parser_limits.max_request_line_size - kRequestLineOverhead
				|| stream.path.size() > ctx->ring->parser_limits.max_request_line_size
											- kRequestLineOverhead
											- stream.method.size())) {
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
			return 0;
		}
		auto expectation = conflux::http::ExpectState::none;
		if (initial) {
			for (auto const &[name, value]: stream.headers) {
				if (name != "expect") {
					continue;
				}
				auto const parsed = conflux::http::parse_expect_value(value);
				if (parsed == conflux::http::ExpectState::unsupported) {
					h2_submit_response(
						conn,
						frame->hd.stream_id,
						conflux::http::Response::text("Expectation Failed", 417));
					stream.rejected = true;
					return 0;
				}
				if (parsed == conflux::http::ExpectState::continue_100) {
					expectation = parsed;
				}
			}
		}
		if (complete) {
			if (!h2_request_pseudo_headers_complete(stream)
				|| (stream.seen_content_length && stream.body_received != stream.expected_body_size)) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
				return 0;
			}
			stream.end_stream_seen = true;
		}
		auto const started = ctx->ring->h2_try_start_upload_request(conn, stream, frame->hd.stream_id, session);
		if (!complete
			&& expectation == conflux::http::ExpectState::continue_100
			&& (!started || stream.deferred_efd >= 0)
			&& !stream.rejected) {
			nghttp2_nv const info{
				reinterpret_cast<std::uint8_t *>(const_cast<char *>(":status")),
				reinterpret_cast<std::uint8_t *>(const_cast<char *>("100")),
				7,
				3,
				NGHTTP2_NV_FLAG_NONE};
			if (nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE, frame->hd.stream_id, nullptr, &info, 1, nullptr)
				< 0) {
				h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_INTERNAL_ERROR);
				return 0;
			}
		}
		if (started) {
			return 0;
		}
		if (complete) {
			stream.end_stream_seen = false;
		}
	}
	if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) == 0) {
		return 0;
	}
	if (stream.end_stream_seen) {
		return 0;
	}
	stream.end_stream_seen = true;
	if (!h2_request_pseudo_headers_complete(stream)) {
		h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
		return 0;
	}
	if (stream.upload_body) {
		if (stream.seen_content_length && stream.body_received != stream.expected_body_size) {
			stream.upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::content_length_mismatch,
					.detail = "HTTP/2 upload content-length mismatch"});
			{
				std::scoped_lock lk{ctx->ring->metrics_mu_};
				++ctx->ring->upload_counters_.content_length_mismatch;
			}
			h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
			return 0;
		}
		{
			std::scoped_lock lk{ctx->ring->metrics_mu_};
			ctx->ring->upload_counters_.bytes_consumed += stream.upload_body->bytes_read();
		}
		stream.upload_body->finish();
		return 0;
	}
	if (stream.seen_content_length && stream.body_received != stream.expected_body_size) {
		h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
		return 0;
	}

	auto request_lease = std::make_shared<H2RequestLease>();
	request_lease->method = std::move(stream.method);
	request_lease->path = std::move(stream.path);
	request_lease->headers = std::move(stream.headers);
	request_lease->body = std::move(stream.body);

	std::string_view const method = request_lease->method;
	auto const target = conflux::http::split_path_query(request_lease->path);
	std::string_view const path = target.path;
	std::string_view const version = "HTTP/2";
	std::string_view const body = request_lease->body;
	conflux::http::HttpFieldsView const params;
	if (!conflux::http::populate_request_parts(
			target,
			request_lease->headers,
			body,
			request_lease->query,
			request_lease->form,
			request_lease->cookies,
			request_lease->files,
			ctx->ring->parser_limits.max_parameter_fields)) {
		h2_reject_stream(*ctx, session, stream, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
		return 0;
	}

	conflux::http::RequestView const req{
		method,
		path,
		target.query,
		version,
		conn.remote_addr,
		true,
		params,
		request_lease->headers,
		request_lease->query,
		request_lease->form,
		request_lease->cookies,
		request_lease->files,
		body,
		target.has_query()};
	conflux::http::Response resp;
	try {
		if (auto async = ctx->ring->try_dispatch_context(req)) {
			resp = std::move(*async);
		} else {
			resp = ctx->ring->dispatch(req);
		}
	} catch (...) { resp = conflux::http::Response::internal_error(); }

	if (resp.is_deferred()) {
		auto deferred_response = resp.take_deferred_response();
		deferred_response->keep_alive(request_lease);
		stream.deferred_request_storage = request_lease;
		if (auto ready = deferred_response->take_ready()) {
			h2_submit_response(conn, frame->hd.stream_id, std::move(*ready));
			return 0;
		}
		stream.deferred_efd = deferred_response->eventfd_fd();
		ctx->ring->queue_deferred_wait(ctx->fd, stream.deferred_efd, std::move(deferred_response), frame->hd.stream_id);
		return 0;
	}
	conn.h2_buffered_body_bytes -= stream.buffered_body_bytes;
	stream.buffered_body_bytes = 0;
	h2_submit_response(conn, frame->hd.stream_id, std::move(resp));
	return 0;
}

int Ring::h2_on_invalid_frame_recv_cb(
	nghttp2_session *session,
	nghttp2_frame const *frame,
	int lib_error_code,
	void * /*user_data*/) {
	auto error_code = NGHTTP2_PROTOCOL_ERROR;
	if (lib_error_code == NGHTTP2_ERR_FRAME_SIZE_ERROR) {
		error_code = NGHTTP2_FRAME_SIZE_ERROR;
	} else if (lib_error_code == NGHTTP2_ERR_FLOW_CONTROL) {
		error_code = NGHTTP2_FLOW_CONTROL_ERROR;
	} else if (lib_error_code == NGHTTP2_ERR_STREAM_CLOSED) {
		error_code = NGHTTP2_STREAM_CLOSED;
	}
	auto const submitted = frame->hd.stream_id == 0 ?
							   nghttp2_session_terminate_session(session, static_cast<std::uint32_t>(error_code)) :
							   nghttp2_submit_rst_stream(
								   session,
								   NGHTTP2_FLAG_NONE,
								   frame->hd.stream_id,
								   static_cast<std::uint32_t>(error_code));
	if (submitted != 0) {
		conflux::utils::eprintln(std::format("HTTP/2 invalid-frame rejection failed: {}", nghttp2_strerror(submitted)));
		return NGHTTP2_ERR_CALLBACK_FAILURE;
	}
	return 0;
}

// Stream fully closed — release its state.
int Ring::h2_on_stream_close_cb(
	nghttp2_session * /*unused*/,
	std::int32_t stream_id,
	std::uint32_t /*EC*/,
	void *user_data) {
	auto *ctx = static_cast<H2ConnCtx *>(user_data);
	auto &conn = ctx->ring->conn_for(ctx->fd);
	if (auto it = conn.h2_streams.find(stream_id); it != conn.h2_streams.end()) {
		if (it->second.upload_body && !it->second.end_stream_seen) {
			it->second.upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::disconnected,
					.detail = "HTTP/2 upload stream closed before END_STREAM"});
			std::scoped_lock lk{ctx->ring->metrics_mu_};
			++ctx->ring->upload_counters_.disconnected;
		}
		conn.h2_buffered_body_bytes -= it->second.buffered_body_bytes;
		ctx->ring->clear_deferred_wait(it->second.deferred_efd);
		ctx->ring->cancel_sse_wait(it->second.sse_poll_slot);
		if (it->second.sse_channel) {
			it->second.sse_channel->close();
		}
	}
	conn.h2_closed_streams.insert(stream_id);
	if (conn.h2_closed_streams.size() > 256) {
		conn.h2_closed_streams.erase(conn.h2_closed_streams.begin());
	}
	conn.h2_streams.erase(stream_id);
	return 0;
}

// ---------------------------------------------------------------------------
// H2 Ring methods
// ---------------------------------------------------------------------------

// SSL_write h2_pending_send into tls_send_buf, then queue a TLS send.
// No-op if nothing pending or a send is already in flight (data accumulates
// and will be flushed when handle_send_tls_complete's H2 branch runs next).
void Ring::h2_flush_pending(
	Conn &conn) {
	if (conn.h2_pending_send.empty() || conn.send_queued) {
		return;
	}
	char const *h2_data = conn.h2_pending_send.data();
	int h2_remaining = static_cast<int>(conn.h2_pending_send.size());
	while (h2_remaining > 0) {
		auto const w = SSL_write(conn.ssl.get(), h2_data, h2_remaining);
		if (w <= 0) {
			queue_close(conn.fd);
			return;
		}
		h2_data += w;
		h2_remaining -= w;
	}
	conn.h2_pending_send.clear();
	tls_flush_wbio(conn);
	tls_queue_send(conn);
}

// Drive nghttp2 output (all queued frames) and flush to io_uring.
void Ring::h2_do_send(
	Conn &conn) {
	if (conn.h2_session == nullptr || conn.closing) {
		return;
	}
	if (!conn.h2_pending_send.empty()) {
		h2_flush_pending(conn);
		if (conn.send_queued || conn.closing || !conn.h2_pending_send.empty()) {
			return;
		}
	}
	if (nghttp2_session_want_write(conn.h2_session.get()) == 0) {
		h2_flush_pending(conn);
		if (!conn.send_queued
			&& conn.h2_pending_send.empty()
			&& nghttp2_session_want_read(conn.h2_session.get()) == 0) {
			queue_close(conn.fd);
		}
		return;
	}
	if (nghttp2_session_send(conn.h2_session.get()) != 0) {
		queue_close(conn.fd);
		return;
	}
	h2_flush_pending(conn);
}

// Create nghttp2 server session and submit the server connection preface
// (SETTINGS frame).  Does NOT flush — caller must call h2_do_send() after
// running nghttp2_session_mem_recv() so that the SETTINGS and SETTINGS_ACK
// are coalesced into a single TLS record.
void Ring::h2_setup_conn(
	Conn &conn) {
	nghttp2_session_callbacks *callbacks_raw{};
	int const callbacks_result = nghttp2_session_callbacks_new(&callbacks_raw);
	UniqueNghttp2Callbacks callbacks{callbacks_raw};
	if (callbacks_result != 0 || callbacks == nullptr) {
		queue_close(conn.fd);
		return;
	}
	nghttp2_session_callbacks_set_send_callback(callbacks.get(), h2_send_cb);
	nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks.get(), h2_on_begin_headers_cb);
	nghttp2_session_callbacks_set_on_header_callback(callbacks.get(), h2_on_header_cb);
	nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks.get(), h2_on_data_chunk_cb);
	nghttp2_session_callbacks_set_on_frame_send_callback(callbacks.get(), h2_on_frame_send_cb);
	nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks.get(), h2_on_frame_recv_cb);
	nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(callbacks.get(), h2_on_invalid_frame_recv_cb);
	nghttp2_session_callbacks_set_on_stream_close_callback(callbacks.get(), h2_on_stream_close_cb);

	conn.h2_ctx = std::make_unique<H2ConnCtx>(H2ConnCtx{.ring = this, .fd = conn.fd});
	nghttp2_session *session_raw{};
	int const session_result = nghttp2_session_server_new(&session_raw, callbacks.get(), conn.h2_ctx.get());
	UniqueNghttp2Session session{session_raw};
	if (session_result != 0 || session == nullptr) {
		queue_close(conn.fd);
		return;
	}
	conn.h2_session = std::move(session);

	constexpr std::uint32_t kH2MaxConcurrentStreams = 100;
	constexpr std::uint32_t kH2InitialWindowSize = 1U << 24;
	std::uint32_t const h2_max_header_list_size = static_cast<std::uint32_t>(std::min<std::size_t>(
		parser_limits.max_header_block_size,
		static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())));
	std::array<nghttp2_settings_entry, 3> const iv{
		{
         {.settings_id = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, .value = kH2MaxConcurrentStreams},
         {.settings_id = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, .value = kH2InitialWindowSize},
         {.settings_id = NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, .value = h2_max_header_list_size},
		 }
    };
	auto const submitted = nghttp2_submit_settings(conn.h2_session.get(), NGHTTP2_FLAG_NONE, iv.data(), iv.size());
	if (submitted != 0) {
		conflux::utils::eprintln(std::format("HTTP/2 SETTINGS submission failed: {}", nghttp2_strerror(submitted)));
		queue_close(conn.fd);
	}
	// Flush deferred to caller's h2_do_send().
}

#endif // CONFLUX_HAS_HTTP2
