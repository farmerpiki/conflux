module;
#include <arpa/inet.h>
#include <cerrno>
#include <conflux/detail/discard.hxx>
#include <cstddef> // before openssl: establishes C++ linkage for __is_constant_evaluated
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

export module conflux.net.http3;
import std;
import conflux.openssl_raii;
import conflux.types;
import std.compat;
import conflux.net.config;
import conflux.net.http.parse_helpers;
import conflux.net.http.types;
import conflux.net.http_server_helpers;
import conflux.utils;
import conflux.net.router;

export namespace conflux::http::detail {

inline std::string_view const kH3Alpn = "h3";
std::string http3_alt_svc_value(
	std::uint16_t port,
	std::uint32_t max_age_sec) {
	return std::format(R"(h3=":{}"; ma={})", port, max_age_sec);
}
bool http3_negotiated(
	SSL const *ssl) {
	unsigned char const *proto{};
	unsigned int proto_len{};
	SSL_get0_alpn_selected(ssl, &proto, &proto_len);
	return proto != nullptr && proto_len == kH3Alpn.size() && memcmp(proto, kH3Alpn.data(), proto_len) == 0;
}
void http3_configure_alpn(
	SSL_CTX *ctx) {
	SSL_CTX_set_alpn_select_cb(
		ctx,
		[](SSL * /*ssl*/,
		   unsigned char const **out,
		   unsigned char *outlen,
		   unsigned char const *in,
		   unsigned int inlen,
		   void * /*arg*/) -> int {
			static constexpr unsigned char kServerProtos[] = "\x02h3";
			if (SSL_select_next_proto(
					const_cast<unsigned char **>(out),
					outlen,
					kServerProtos,
					sizeof(kServerProtos) - 1,
					in,
					inlen)
				== OPENSSL_NPN_NEGOTIATED) {
				return SSL_TLSEXT_ERR_OK;
			}
			return SSL_TLSEXT_ERR_ALERT_FATAL;
		},
		nullptr);
}

} // namespace conflux::http::detail
namespace http3_detail {

constexpr std::size_t kMaxUdpPayload = 1500;
constexpr std::size_t kCidLen = 16;
constexpr ngtcp2_duration kRetryTokenTimeout = 10 * NGTCP2_SECONDS;
struct Http3LocalEndpoint {
	sockaddr_in6 address{};
	unsigned int interface_index{};
};
struct ConnectionIdKey {
	std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> bytes{};
	std::uint8_t length{};
	[[nodiscard]] bool operator ==(ConnectionIdKey const &) const = default;
};
[[nodiscard]] ConnectionIdKey cid_to_key(
	std::span<std::uint8_t const> data) {
	ConnectionIdKey key;
	key.length = static_cast<std::uint8_t>(data.size());
	std::ranges::copy(data, key.bytes.begin());
	return key;
}

std::uint64_t now_ns() {
	auto const t = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t).count());
}
struct Http3Stream {
	std::int64_t stream_id{};
	std::string method;
	std::string path;
	std::string authority;
	std::string scheme;
	std::vector<std::pair<std::string, std::string>> headers;
	std::string body;
	std::shared_ptr<conflux::http::detail::UploadBodyState> upload_body{};
	std::shared_ptr<conflux::http::DeferredResponse> deferred_response{};
	std::size_t expected_body_size{};
	std::size_t body_received{};
	std::size_t buffered_body_bytes{};
	std::size_t header_count{};
	std::size_t header_bytes{};
	std::uint64_t request_started{now_ns()};
	bool request_complete{false};
	bool request_body_cancelled{false};
	bool response_submitted{false};
	std::uint64_t response_progress{};
	bool seen_content_length{false};
	bool seen_content_type{false};
	bool rejected{false};
	conflux::http::Response response{};
	std::string response_body_buf;
	std::string_view response_body;
	std::string status_str;
	std::string content_length_str;
	std::size_t response_body_offset{};
	bool response_eof{false};
};
struct Ngtcp2ConnDeleter {
	void operator ()(
		ngtcp2_conn *p) const noexcept {
		ngtcp2_conn_del(p);
	}
};
struct Nghttp3ConnDeleter {
	void operator ()(
		nghttp3_conn *p) const noexcept {
		nghttp3_conn_del(p);
	}
};
struct Ngtcp2OsslCtxDeleter {
	void operator ()(
		ngtcp2_crypto_ossl_ctx *p) const noexcept {
		ngtcp2_crypto_ossl_ctx_del(p);
	}
};
struct Http3SslDeleter {
	void operator ()(
		SSL *p) const noexcept {
		// HACK: app_data points back into Http3Conn — clear before free so any
		// SSL teardown callback can't follow a dangling pointer.
		SSL_set_app_data(p, nullptr);
		conflux::openssl_raii::SslDeleter{}(p);
	}
};
using UniqueNgtcp2Conn = std::unique_ptr<ngtcp2_conn, Ngtcp2ConnDeleter>;
using UniqueNghttp3Conn = std::unique_ptr<nghttp3_conn, Nghttp3ConnDeleter>;
using UniqueOsslCtx = std::unique_ptr<ngtcp2_crypto_ossl_ctx, Ngtcp2OsslCtxDeleter>;
using UniqueHttp3Ssl = std::unique_ptr<SSL, Http3SslDeleter>;
// Field declaration order is destruction-order-significant (reverse): h3conn
// first, then ossl_ctx, ssl, conn — mirrors free_quic_state ordering.
struct Http3Conn {
	UniqueNgtcp2Conn conn{};
	UniqueHttp3Ssl ssl{};
	UniqueOsslCtx ossl_ctx{};
	UniqueNghttp3Conn h3conn{};
	ngtcp2_crypto_conn_ref conn_ref{};
	sockaddr_storage remote_addr{};
	socklen_t remote_addrlen{};
	sockaddr_storage local_addr{};
	socklen_t local_addrlen{};
	std::array<std::uint8_t, kCidLen> scid_key{};
	std::vector<ConnectionIdKey> cid_keys{};
	std::unordered_map<std::int64_t, std::unique_ptr<Http3Stream>> streams{};
	conflux::http::Router const *router{nullptr};
	void *listener{nullptr};
	bool closing{false};
	bool closed{false};
	bool handshake_done{false};
	std::array<std::uint8_t, 16> ip_key{};
	std::size_t max_body_size{0};
	std::size_t max_buffered_body_bytes{};
	std::size_t buffered_body_bytes{};
	conflux::http::ParserLimits parser_limits{};
	std::uint32_t request_timeout_ms{30000};
	std::size_t upload_stream_queue_capacity{16};
};
void h3_release_buffered_body(
	Http3Conn *c,
	Http3Stream &s) noexcept {
	c->buffered_body_bytes -= s.buffered_body_bytes;
	s.buffered_body_bytes = 0;
}

void register_cid_on_listener(Http3Conn *c, ConnectionIdKey const &key);
void unregister_cid_on_listener(Http3Conn *c, ConnectionIdKey const &key);
ngtcp2_conn *crypto_conn_ref_get_conn(
	ngtcp2_crypto_conn_ref *ref) {
	return static_cast<Http3Conn *>(ref->user_data)->conn.get();
}
void rand_cb(
	std::uint8_t *dest,
	std::size_t destlen,
	ngtcp2_rand_ctx const * /*rand_ctx*/) {
	if (destlen > static_cast<std::size_t>(std::numeric_limits<int>::max())
		|| RAND_bytes(dest, static_cast<int>(destlen)) != 1) {
		std::terminate();
	}
}
int get_new_connection_id_cb(
	ngtcp2_conn * /*conn*/,
	ngtcp2_cid *cid,
	std::uint8_t *token,
	std::size_t cidlen,
	void *user_data) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	cid->datalen = cidlen;
	if (RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN) != 1) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	auto const k = cid_to_key(std::span{cid->data, cidlen});
	c->cid_keys.push_back(k);
	register_cid_on_listener(c, k);
	return 0;
}
int remove_connection_id_cb(
	ngtcp2_conn * /*conn*/,
	ngtcp2_cid const *cid,
	void *user_data) {
	auto *c = static_cast<Http3Conn *>(user_data);
	auto const k = cid_to_key(std::span{cid->data, cid->datalen});
	unregister_cid_on_listener(c, k);
	std::erase(c->cid_keys, k);
	return 0;
}
int stream_open_cb(
	ngtcp2_conn * /*conn*/,
	std::int64_t stream_id,
	void *user_data) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if ((stream_id & 3) == 0 && !c->streams.contains(stream_id)) {
		auto stream = std::make_unique<Http3Stream>();
		stream->stream_id = stream_id;
		c->streams.emplace(stream_id, std::move(stream));
	}
	return 0;
}
int acked_stream_data_offset_cb(
	ngtcp2_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t /*offset*/,
	std::uint64_t datalen,
	void *user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (datalen != 0) {
		if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
			it->second->response_progress = now_ns();
		}
	}
	if (c->h3conn.get() != nullptr) {
		auto _ = nghttp3_conn_add_ack_offset(c->h3conn.get(), stream_id, datalen);
	}
	return 0;
}
int extend_max_local_streams_bidi_cb(
	ngtcp2_conn * /*conn*/,
	std::uint64_t /*max_streams*/,
	void * /*user_data*/) {
	return 0;
}
void h3_process_deferred_response(Http3Conn *c, Http3Stream &s);
void h3_cancel_request_read(Http3Conn *c, Http3Stream &s, std::uint64_t error_code);
int stream_reset_cb(
	ngtcp2_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t /*final_size*/,
	std::uint64_t /*app_error_code*/,
	void *user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (c->h3conn.get() != nullptr) {
		auto _ = nghttp3_conn_shutdown_stream_read(c->h3conn.get(), stream_id);
	}
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		auto &stream = *it->second;
		stream.request_body_cancelled = true;
		if (!stream.request_complete) {
			std::string{}.swap(stream.body);
			h3_release_buffered_body(c, stream);
		}
		if (stream.upload_body && !stream.request_complete) {
			stream.upload_body->fail(
				{.kind = conflux::http::UploadErrorKind::cancelled, .detail = "HTTP/3 peer reset upload"});
			h3_process_deferred_response(c, stream);
		}
	}
	return 0;
}
int stream_stop_sending_cb(
	ngtcp2_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t /*app_error_code*/,
	void *user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (c->h3conn.get() != nullptr) {
		int const rc = nghttp3_conn_shutdown_stream_read(c->h3conn.get(), stream_id);
		if (rc != 0) {
			conflux::utils::eprintln(
				std::format("HTTP/3 local receive shutdown failed: stream={}, error={}", stream_id, rc));
			return NGTCP2_ERR_CALLBACK_FAILURE;
		}
	}
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		auto &stream = *it->second;
		stream.request_body_cancelled = true;
		if (!stream.request_complete) {
			std::string{}.swap(stream.body);
			h3_release_buffered_body(c, stream);
		}
	}
	return 0;
}
void dispatch_stream(Http3Conn *c, Http3Stream &s);
void h3_submit_response(Http3Conn *c, Http3Stream &s, conflux::http::Response response);
bool h3_try_start_upload_request(Http3Conn *c, Http3Stream &s);
void h3_cancel_request_read(
	Http3Conn *c,
	Http3Stream &s,
	std::uint64_t error_code) {
	if (s.request_body_cancelled) {
		return;
	}
	s.request_body_cancelled = true;
	auto _ = ngtcp2_conn_shutdown_stream_read(c->conn.get(), 0, s.stream_id, error_code);
	if (c->h3conn.get() != nullptr) {
		_ = nghttp3_conn_shutdown_stream_read(c->h3conn.get(), s.stream_id);
	}
}
void h3_reject_stream(
	Http3Conn *c,
	Http3Stream &s,
	std::int64_t stream_id,
	std::uint64_t error_code) {
	s.rejected = true;
	auto _ = ngtcp2_conn_shutdown_stream(c->conn.get(), 0, stream_id, error_code);
}
int h3_deferred_consume_cb(
	nghttp3_conn *,
	std::int64_t stream_id,
	std::size_t consumed,
	void *conn_user_data,
	void *) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	int const rc = ngtcp2_conn_extend_max_stream_offset(c->conn.get(), stream_id, consumed);
	if (rc != 0) {
		conflux::utils::eprintln(std::format("HTTP/3 receive credit failed: stream={}, error={}", stream_id, rc));
		return NGHTTP3_ERR_CALLBACK_FAILURE;
	}
	ngtcp2_conn_extend_max_offset(c->conn.get(), consumed);
	return 0;
}
int extend_max_stream_data_cb(
	ngtcp2_conn *,
	std::int64_t stream_id,
	std::uint64_t,
	void *user_data,
	void *) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (c->h3conn) {
		int const rc = nghttp3_conn_unblock_stream(c->h3conn.get(), stream_id);
		if (rc != 0) {
			conflux::utils::eprintln(std::format("HTTP/3 send credit failed: stream={}, error={}", stream_id, rc));
			return NGTCP2_ERR_CALLBACK_FAILURE;
		}
	}
	return 0;
}
int h3_recv_data_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint8_t const *data,
	std::size_t datalen,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	if (h3_deferred_consume_cb(nullptr, stream_id, datalen, conn_user_data, nullptr) != 0) {
		return NGHTTP3_ERR_CALLBACK_FAILURE;
	}
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto it = c->streams.find(stream_id);
	if (it == c->streams.end()) {
		return 0;
	}
	auto &s = *it->second;
	if (s.rejected || s.request_body_cancelled) {
		return 0;
	}
	if (datalen > c->max_body_size || s.body_received > c->max_body_size - datalen) {
		if (s.upload_body) {
			s.upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::body_too_large,
					.detail = "HTTP/3 upload exceeds body limit"});
			h3_cancel_request_read(c, s, NGHTTP3_H3_REQUEST_CANCELLED);
			h3_process_deferred_response(c, s);
		} else {
			h3_reject_stream(c, s, stream_id, NGHTTP3_H3_REQUEST_REJECTED);
		}
		return 0;
	}
	if (s.seen_content_length
		&& (s.body_received > s.expected_body_size || datalen > s.expected_body_size - s.body_received)) {
		if (s.upload_body) {
			s.upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::io_error,
					.detail = "HTTP/3 upload exceeds Content-Length"});
		}
		h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
		return 0;
	}
	s.body_received += datalen;
	if (s.upload_body) {
		auto pushed = s.upload_body->push(std::string{reinterpret_cast<char const *>(data), datalen});
		if (!pushed) {
			auto error = std::move(pushed).error();
			s.upload_body->fail(error);
			h3_cancel_request_read(c, s, NGHTTP3_H3_REQUEST_CANCELLED);
		}
		h3_process_deferred_response(c, s);
	} else {
		if (datalen > c->max_buffered_body_bytes || c->buffered_body_bytes > c->max_buffered_body_bytes - datalen) {
			h3_reject_stream(c, s, stream_id, NGHTTP3_H3_EXCESSIVE_LOAD);
			return 0;
		}
		s.body.append(reinterpret_cast<char const *>(data), datalen);
		s.buffered_body_bytes += datalen;
		c->buffered_body_bytes += datalen;
	}
	return 0;
}
[[nodiscard]] bool h3_admit_field(
	Http3Conn *c,
	Http3Stream &s,
	std::int64_t stream_id,
	nghttp3_vec const &name,
	nghttp3_vec const &value) {
	constexpr std::size_t kHeaderLineSeparatorSize = 2;
	std::string_view const n{reinterpret_cast<char const *>(name.base), name.len};
	if (s.rejected) {
		return false;
	}
	if (s.header_count >= c->parser_limits.max_headers
		|| c->parser_limits.max_header_line_size < kHeaderLineSeparatorSize
		|| name.len > c->parser_limits.max_header_line_size - kHeaderLineSeparatorSize
		|| value.len > c->parser_limits.max_header_line_size - kHeaderLineSeparatorSize - name.len
		|| (n == ":path" && value.len > c->parser_limits.max_request_line_size)
		|| name.len > c->parser_limits.max_header_block_size
		|| value.len > c->parser_limits.max_header_block_size - name.len
		|| s.header_bytes > c->parser_limits.max_header_block_size - name.len - value.len) {
		h3_reject_stream(c, s, stream_id, NGHTTP3_H3_EXCESSIVE_LOAD);
		return false;
	}
	++s.header_count;
	s.header_bytes += name.len + value.len;
	return true;
}
int h3_recv_trailer_cb(
	nghttp3_conn *,
	std::int64_t stream_id,
	std::int32_t,
	nghttp3_rcbuf *name,
	nghttp3_rcbuf *value,
	std::uint8_t,
	void *conn_user_data,
	void *) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		auto _ = h3_admit_field(c, *it->second, stream_id, nghttp3_rcbuf_get_buf(name), nghttp3_rcbuf_get_buf(value));
	}
	return 0;
}
int h3_recv_header_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	std::int32_t /*token*/,
	nghttp3_rcbuf *name,
	nghttp3_rcbuf *value,
	std::uint8_t /*flags*/,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto it = c->streams.find(stream_id);
	if (it == c->streams.end()) {
		return 0;
	}
	nghttp3_vec const nv = nghttp3_rcbuf_get_buf(name);
	nghttp3_vec const vv = nghttp3_rcbuf_get_buf(value);
	std::string_view const n{reinterpret_cast<char const *>(nv.base), nv.len};
	std::string_view const v{reinterpret_cast<char const *>(vv.base), vv.len};
	auto &s = *it->second;
	if (!h3_admit_field(c, s, stream_id, nv, vv)) {
		return 0;
	}
	if (n == ":method") {
		s.method = std::string{v};
	} else if (n == ":path") {
		s.path = std::string{v};
	} else if (n == ":authority") {
		s.authority = std::string{v};
	} else if (n == ":scheme") {
		s.scheme = std::string{v};
	} else {
		if (n == "content-type" && std::exchange(s.seen_content_type, true)) {
			h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
			return 0;
		}
		if (n == "content-length") {
			if (s.seen_content_length) {
				h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
				return 0;
			}
			auto parsed_content_length = conflux::http::parse_content_length_limited(v, c->max_body_size);
			if (!parsed_content_length) {
				h3_reject_stream(c, s, stream_id, NGHTTP3_H3_REQUEST_REJECTED);
				return 0;
			}
			s.expected_body_size = *parsed_content_length;
			s.seen_content_length = true;
		}
		if (n == "cookie") {
			auto const cookie =
				std::ranges::find_if(s.headers, [](auto const &field) { return field.first == "cookie"; });
			if (cookie != s.headers.end()) {
				cookie->second.append("; ").append(v);
			} else {
				s.headers.emplace_back(std::string{n}, std::string{v});
			}
		} else {
			s.headers.emplace_back(std::string{n}, std::string{v});
		}
	}
	return 0;
}
int h3_begin_headers_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	if (c->streams.count(stream_id) == 0) {
		auto s = std::make_unique<Http3Stream>();
		s->stream_id = stream_id;
		c->streams.emplace(stream_id, std::move(s));
	}
	return 0;
}
int h3_end_headers_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	int fin,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	if (auto it = c->streams.find(stream_id); it != c->streams.end() && !it->second->rejected) {
		auto &s = *it->second;
		constexpr std::size_t kRequestLineOverhead = 10;
		if (c->parser_limits.max_request_line_size < kRequestLineOverhead
			|| s.method.size() > c->parser_limits.max_request_line_size - kRequestLineOverhead
			|| s.path.size() > c->parser_limits.max_request_line_size - kRequestLineOverhead - s.method.size()) {
			h3_reject_stream(c, s, stream_id, NGHTTP3_H3_EXCESSIVE_LOAD);
			return 0;
		}
		std::size_t host_count{};
		for (auto const &[name, value]: s.headers) {
			if (name == "host") {
				++host_count;
				if (!conflux::http::is_valid_authority(value)
					|| (!s.authority.empty() && !conflux::http::ascii_iequals(value, s.authority))) {
					h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
					return 0;
				}
			}
		}
		if (host_count > 1 || (!s.authority.empty() && !conflux::http::is_valid_authority(s.authority))) {
			h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
			return 0;
		}
		if (fin != 0) {
			if (s.seen_content_length && s.expected_body_size != s.body_received) {
				h3_reject_stream(c, s, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
				return 0;
			}
			s.request_complete = true;
		}
		auto expectation = conflux::http::ExpectState::none;
		for (auto const &[name, value]: s.headers) {
			if (name != "expect") {
				continue;
			}
			auto const parsed = conflux::http::parse_expect_value(value);
			if (parsed == conflux::http::ExpectState::unsupported) {
				h3_submit_response(c, s, conflux::http::Response::text("Expectation Failed", 417));
				h3_cancel_request_read(c, s, NGHTTP3_H3_NO_ERROR);
				return 0;
			}
			if (parsed == conflux::http::ExpectState::continue_100) {
				expectation = parsed;
			}
		}
		auto _ = h3_try_start_upload_request(c, s);
		if (fin == 0
			&& expectation == conflux::http::ExpectState::continue_100
			&& !s.response_submitted
			&& !s.rejected) {
			nghttp3_nv const info{
				reinterpret_cast<std::uint8_t *>(const_cast<char *>(":status")),
				reinterpret_cast<std::uint8_t *>(const_cast<char *>("100")),
				7,
				3,
				NGHTTP3_NV_FLAG_NONE};
			if (nghttp3_conn_submit_info(c->h3conn.get(), stream_id, &info, 1) != 0) {
				h3_reject_stream(c, s, stream_id, NGHTTP3_H3_INTERNAL_ERROR);
			}
		}
	}
	return 0;
}
int h3_end_stream_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto it = c->streams.find(stream_id);
	if (it == c->streams.end()) {
		return 0;
	}
	if (it->second->rejected) {
		return 0;
	}
	if (it->second->request_body_cancelled) {
		it->second->request_complete = true;
		return 0;
	}
	if (it->second->seen_content_length && it->second->body_received != it->second->expected_body_size) {
		if (it->second->upload_body) {
			it->second->upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::io_error,
					.detail = "HTTP/3 upload ended before Content-Length"});
		}
		h3_reject_stream(c, *it->second, stream_id, NGHTTP3_H3_MESSAGE_ERROR);
		return 0;
	}
	it->second->request_complete = true;
	if (it->second->upload_body) {
		it->second->upload_body->finish();
		h3_process_deferred_response(c, *it->second);
	} else if (!it->second->response_submitted) {
		dispatch_stream(c, *it->second);
	}
	return 0;
}
int h3_stream_close_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t /*app_error_code*/,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		if (it->second->upload_body && !it->second->request_complete) {
			it->second->upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::cancelled,
					.detail = "HTTP/3 upload stream closed"});
		}
		if (it->second->deferred_response) {
			it->second->deferred_response->cancel_disconnect();
		}
	}
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		h3_release_buffered_body(c, *it->second);
	}
	c->streams.erase(stream_id);
	return 0;
}
int h3_acked_stream_data_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t /*stream_id*/,
	std::uint64_t /*datalen*/,
	void * /*conn_user_data*/,
	void * /*stream_user_data*/) {
	return 0;
}
int h3_stop_sending_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t app_error_code,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto _ = ngtcp2_conn_shutdown_stream_read(c->conn.get(), 0, stream_id, app_error_code);
	return 0;
}
int h3_reset_stream_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	std::uint64_t app_error_code,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto _ = ngtcp2_conn_shutdown_stream_write(c->conn.get(), 0, stream_id, app_error_code);
	return 0;
}
nghttp3_ssize h3_read_response_body_cb(
	nghttp3_conn * /*conn*/,
	std::int64_t stream_id,
	nghttp3_vec *vec,
	std::size_t veccnt,
	std::uint32_t *pflags,
	void *conn_user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(conn_user_data);
	auto it = c->streams.find(stream_id);
	if (it == c->streams.end()) {
		*pflags |= NGHTTP3_DATA_FLAG_EOF;
		return 0;
	}
	auto &s = *it->second;
	if (veccnt == 0) {
		return 0;
	}
	std::size_t const remaining = s.response_body.size() - s.response_body_offset;
	if (remaining == 0) {
		*pflags |= NGHTTP3_DATA_FLAG_EOF;
		s.response_eof = true;
		return 0;
	}
	vec[0].base = reinterpret_cast<std::uint8_t *>(const_cast<char *>(s.response_body.data() + s.response_body_offset));
	vec[0].len = remaining;
	s.response_body_offset += remaining;
	*pflags |= NGHTTP3_DATA_FLAG_EOF;
	s.response_eof = true;
	return 1;
}
int recv_stream_data_cb(
	ngtcp2_conn * /*conn*/,
	std::uint32_t flags,
	std::int64_t stream_id,
	std::uint64_t /*offset*/,
	std::uint8_t const *data,
	std::size_t datalen,
	void *user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (c->h3conn.get() == nullptr) {
		return 0;
	}
	int const fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? 1 : 0;
	nghttp3_ssize const n = nghttp3_conn_read_stream(c->h3conn.get(), stream_id, data, datalen, fin);
	if (n < 0) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	if (ngtcp2_conn_extend_max_stream_offset(c->conn.get(), stream_id, static_cast<std::uint64_t>(n)) != 0) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	ngtcp2_conn_extend_max_offset(c->conn.get(), static_cast<std::uint64_t>(n));
	return 0;
}
int stream_close_cb(
	ngtcp2_conn * /*conn*/,
	std::uint32_t flags,
	std::int64_t stream_id,
	std::uint64_t app_error_code,
	void *user_data,
	void * /*stream_user_data*/) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (c->h3conn.get() != nullptr) {
		std::uint64_t code = app_error_code;
		if ((flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) == 0) {
			code = NGHTTP3_H3_NO_ERROR;
		}
		auto _ = nghttp3_conn_close_stream(c->h3conn.get(), stream_id, code);
	}
	if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
		h3_release_buffered_body(c, *it->second);
	}
	c->streams.erase(stream_id);
	if ((stream_id & 3) == 0) {
		ngtcp2_conn_extend_max_streams_bidi(c->conn.get(), 1);
	}
	return 0;
}
int handshake_completed_cb(
	ngtcp2_conn * /*conn*/,
	void *user_data) {
	auto *c = static_cast<Http3Conn *>(user_data);
	if (!conflux::http::detail::http3_negotiated(c->ssl.get())) {
		ngtcp2_conn_set_tls_alert(c->conn.get(), SSL_AD_NO_APPLICATION_PROTOCOL);
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	c->handshake_done = true;
	nghttp3_settings settings;
	nghttp3_settings_default(&settings);
	settings.max_field_section_size = c->parser_limits.max_header_block_size;
	nghttp3_callbacks cbs{};
	cbs.stream_close = h3_stream_close_cb;
	cbs.recv_data = h3_recv_data_cb;
	cbs.deferred_consume = h3_deferred_consume_cb;
	cbs.recv_header = h3_recv_header_cb;
	cbs.recv_trailer = h3_recv_trailer_cb;
	cbs.begin_headers = h3_begin_headers_cb;
	cbs.end_headers = h3_end_headers_cb;
	cbs.end_stream = h3_end_stream_cb;
	cbs.acked_stream_data = h3_acked_stream_data_cb;
	cbs.stop_sending = h3_stop_sending_cb;
	cbs.reset_stream = h3_reset_stream_cb;
	{
		nghttp3_conn *raw{nullptr};
		if (nghttp3_conn_server_new(&raw, &cbs, &settings, nullptr, c) != 0) {
			return NGTCP2_ERR_CALLBACK_FAILURE;
		}
		c->h3conn.reset(raw);
	}
	std::int64_t ctrl_id{};
	std::int64_t qenc_id{};
	std::int64_t qdec_id{};
	if (ngtcp2_conn_open_uni_stream(c->conn.get(), &ctrl_id, nullptr) != 0
		|| ngtcp2_conn_open_uni_stream(c->conn.get(), &qenc_id, nullptr) != 0
		|| ngtcp2_conn_open_uni_stream(c->conn.get(), &qdec_id, nullptr) != 0) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	if (nghttp3_conn_bind_control_stream(c->h3conn.get(), ctrl_id) != 0
		|| nghttp3_conn_bind_qpack_streams(c->h3conn.get(), qenc_id, qdec_id) != 0) {
		return NGTCP2_ERR_CALLBACK_FAILURE;
	}
	return 0;
}
void fill_callbacks(
	ngtcp2_callbacks &cb) {
	cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
	cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
	cb.encrypt = ngtcp2_crypto_encrypt_cb;
	cb.decrypt = ngtcp2_crypto_decrypt_cb;
	cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
	cb.recv_stream_data = recv_stream_data_cb;
	cb.acked_stream_data_offset = acked_stream_data_offset_cb;
	cb.stream_open = stream_open_cb;
	cb.stream_close = stream_close_cb;
	cb.rand = rand_cb;
	cb.get_new_connection_id = get_new_connection_id_cb;
	cb.remove_connection_id = remove_connection_id_cb;
	cb.update_key = ngtcp2_crypto_update_key_cb;
	cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
	cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
	cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
	cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
	cb.handshake_completed = handshake_completed_cb;
	cb.extend_max_local_streams_bidi = extend_max_local_streams_bidi_cb;
	cb.extend_max_stream_data = extend_max_stream_data_cb;
	cb.stream_reset = stream_reset_cb;
	cb.stream_stop_sending = stream_stop_sending_cb;
}
std::string addr_to_string(
	sockaddr const *sa) {
	if (sa->sa_family == AF_INET) {
		auto const *in = reinterpret_cast<sockaddr_in const *>(sa);
		char ip[INET_ADDRSTRLEN]{};
		if (::inet_ntop(AF_INET, &in->sin_addr, ip, sizeof(ip)) == nullptr) {
			conflux::utils::eprintln(std::format("HTTP/3 remote IPv4 formatting failed: {}", strerror(errno)));
			return {};
		}
		return ip;
	}
	if (sa->sa_family == AF_INET6) {
		auto const *in6 = reinterpret_cast<sockaddr_in6 const *>(sa);
		char ip[INET6_ADDRSTRLEN]{};
		auto const mapped = IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr);
		auto const *address = mapped ? static_cast<void const *>(&in6->sin6_addr.s6_addr[12]) :
									   static_cast<void const *>(&in6->sin6_addr);
		if (::inet_ntop(mapped ? AF_INET : AF_INET6, address, ip, sizeof(ip)) == nullptr) {
			conflux::utils::eprintln(std::format("HTTP/3 remote IP formatting failed: {}", strerror(errno)));
			return {};
		}
		return ip;
	}
	return {};
}
struct Http3RequestLease {
	std::string method;
	std::string path;
	std::string remote;
	std::string body;
	conflux::http::HttpFields headers{true};
	conflux::http::HttpFieldsView query;
	conflux::http::HttpFieldsView form;
	conflux::http::HttpFieldsView cookies;
	std::vector<conflux::http::UploadedFile> files;
};
[[nodiscard]] std::shared_ptr<Http3RequestLease> h3_make_request_lease(
	Http3Conn *c,
	Http3Stream &s,
	bool include_body) {
	auto lease = std::make_shared<Http3RequestLease>();
	lease->method = s.method;
	lease->path = s.path;
	lease->remote = addr_to_string(reinterpret_cast<sockaddr const *>(&c->remote_addr));
	if (include_body) {
		lease->body = std::move(s.body);
	}
	for (auto const &[name, value]: s.headers) {
		lease->headers.append(name, value);
	}
	if (!s.authority.empty()) {
		lease->headers.set("host", s.authority);
	}
	if (!conflux::http::populate_request_parts(
			conflux::http::split_path_query(lease->path),
			conflux::http::HttpFieldsView{lease->headers},
			lease->body,
			lease->query,
			lease->form,
			lease->cookies,
			lease->files,
			c->parser_limits.max_parameter_fields,
			include_body)) {
		h3_reject_stream(c, s, s.stream_id, NGHTTP3_H3_EXCESSIVE_LOAD);
		return {};
	}
	return lease;
}
void dispatch_stream(
	Http3Conn *c,
	Http3Stream &s) {
	if (s.rejected || s.response_submitted) {
		return;
	}
	auto lease = h3_make_request_lease(c, s, true);
	if (!lease) {
		return;
	}
	auto const target = conflux::http::split_path_query(lease->path);
	conflux::http::RequestView const req{
		lease->method,
		target.path,
		target.query,
		"HTTP/3",
		lease->remote,
		true,
		{},
		conflux::http::HttpFieldsView{lease->headers},
		lease->query,
		lease->form,
		lease->cookies,
		lease->files,
		lease->body,
		target.has_query()};
	conflux::http::Response response;
	if (c->router == nullptr) {
		response = conflux::http::Response::internal_error("no router");
	} else {
		try {
			auto dispatched = c->router->dispatch_context(req, conflux::http::RequestContext{});
			response = dispatched ? std::move(*dispatched) : c->router->dispatch(req);
		} catch (...) { response = conflux::http::Response::internal_error(); }
	}
	if (response.is_deferred()) {
		response.deferred_response_ptr()->keep_alive(lease);
	} else {
		h3_release_buffered_body(c, s);
	}
	h3_submit_response(c, s, std::move(response));
}
bool h3_try_start_upload_request(
	Http3Conn *c,
	Http3Stream &s) {
	if (s.rejected
		|| s.response_submitted
		|| s.upload_body
		|| c->router == nullptr
		|| !c->router->has_context_routes()) {
		return false;
	}
	auto lease = h3_make_request_lease(c, s, false);
	if (!lease) {
		return false;
	}
	auto const target = conflux::http::split_path_query(lease->path);
	conflux::http::RequestView const req{
		lease->method,
		target.path,
		target.query,
		"HTTP/3",
		lease->remote,
		true,
		{},
		conflux::http::HttpFieldsView{lease->headers},
		lease->query,
		lease->form,
		lease->cookies,
		lease->files,
		lease->body,
		target.has_query()};
	auto upload_body = std::make_shared<conflux::http::detail::UploadBodyState>(
		s.seen_content_length ? std::optional<std::uint64_t>{s.expected_body_size} : std::nullopt,
		c->upload_stream_queue_capacity);
	if (s.request_complete) {
		upload_body->finish();
	}
	std::optional<conflux::http::Response> dispatched;
	try {
		dispatched = c->router->dispatch_context(req, conflux::http::RequestContext{.upload_body = upload_body});
	} catch (...) { dispatched = conflux::http::Response::internal_error(); }
	if (!dispatched) {
		return false;
	}
	s.upload_body = std::move(upload_body);
	if (dispatched->is_deferred()) {
		dispatched->deferred_response_ptr()->keep_alive(lease);
		s.deferred_response = dispatched->take_deferred_response();
		h3_process_deferred_response(c, s);
	} else {
		h3_submit_response(c, s, std::move(*dispatched));
	}
	return true;
}
void h3_process_deferred_response(
	Http3Conn *c,
	Http3Stream &s) {
	if (!s.deferred_response || s.response_submitted) {
		return;
	}
	auto ready = s.deferred_response->take_ready();
	if (!ready) {
		return;
	}
	s.deferred_response.reset();
	h3_submit_response(c, s, std::move(*ready));
}
void h3_submit_response(
	Http3Conn *c,
	Http3Stream &s,
	conflux::http::Response response) {
	if (s.rejected || s.response_submitted) {
		return;
	}
	if (response.is_deferred()) {
		s.deferred_response = response.take_deferred_response();
		h3_process_deferred_response(c, s);
		return;
	}
	if (!s.request_complete) {
		h3_cancel_request_read(c, s, NGHTTP3_H3_REQUEST_CANCELLED);
	}
	s.upload_body.reset();
	s.response_submitted = true;
	s.response_progress = now_ns();
	s.response = std::move(response);
	bool const suppress_body = s.method == "HEAD"
							|| s.response.head_only
							|| s.response.status == 205
							|| conflux::http::must_not_have_body(s.response.status);
	auto representation_length = s.response.content_length();
	if (!suppress_body) {
		if (s.response.is_text()) {
			s.response_body_buf = s.response.take_text_body();
		} else if (s.response.is_mapped_file()) {
			auto const &mf = s.response.mapped_file_ptr();
			if (mf) {
				auto const win = mf->window();
				s.response_body = std::string_view{reinterpret_cast<char const *>(win.data()), win.size()};
			}
		} else {
			s.response = conflux::http::Response::text("HTTP/3 does not support this response kind yet\n", 501);
			s.response.status_text = "Not Implemented";
			representation_length = s.response.content_length();
			s.response_body_buf = s.response.take_text_body();
		}
	}

	if (!s.response.is_mapped_file()) {
		s.response_body = s.response_body_buf;
	}

	std::vector<nghttp3_nv> nva;
	nva.reserve(4 + s.response.headers.size() + s.response.set_cookies.size());
	auto push_nv = [&nva](std::string_view name, std::string_view value, std::uint8_t flags = 0) {
		nva.push_back(
			{reinterpret_cast<std::uint8_t const *>(name.data()),
			 reinterpret_cast<std::uint8_t const *>(value.data()),
			 name.size(),
			 value.size(),
			 flags});
	};
	s.status_str = std::to_string(s.response.status);
	push_nv(":status", s.status_str, NGHTTP3_NV_FLAG_NO_COPY_NAME);
	auto const supplied_date = s.response.headers.header_value("Date");
	push_nv(
		"date",
		supplied_date.empty() || !conflux::http::is_valid_header_value(supplied_date) ? conflux::http::http_date_now() :
																						supplied_date,
		NGHTTP3_NV_FLAG_NO_COPY_NAME);
	auto const supplied_type = s.response.headers.header_value("Content-Type");
	auto const content_type = supplied_type.empty() ? std::string_view{s.response.content_type} : supplied_type;
	if (!content_type.empty() && conflux::http::is_valid_header_value(content_type)) {
		push_nv("content-type", content_type, NGHTTP3_NV_FLAG_NO_COPY_NAME);
	}
	if (s.response.status == 304 ? s.response.content_length_hint != 0 :
								   !conflux::http::must_not_have_body(s.response.status)) {
		s.content_length_str = std::to_string(s.response.status == 205 ? 0 : representation_length);
		push_nv("content-length", s.content_length_str, NGHTTP3_NV_FLAG_NO_COPY_NAME);
	}
	auto const connection = s.response.headers.header_value("connection");
	bool const multiple_connection_fields = s.response.headers.header_count("connection") > 1;
	for (auto const &[k, v]: s.response.headers) {
		if (conflux::http::is_valid_header_name(k)
			&& conflux::http::is_valid_header_value(v)
			&& !conflux::http::is_response_framing_header(k)
			&& !(suppress_body && conflux::http::ascii_iequals(k, "Content-Digest"))
			&& !conflux::http::ascii_iequals(k, "date")
			&& !conflux::http::ascii_iequals(k, "content-type")
			&& !conflux::http::is_connection_nominated_header(
				s.response.headers,
				k,
				connection,
				multiple_connection_fields)) {
			push_nv(k, v);
		}
	}
	for (auto const &sc: s.response.set_cookies) {
		if (!conflux::http::is_valid_header_value(sc)) {
			continue;
		}
		static constexpr std::string_view kSC = "set-cookie";
		nva.push_back(
			{reinterpret_cast<std::uint8_t const *>(kSC.data()),
			 reinterpret_cast<std::uint8_t const *>(sc.c_str()),
			 kSC.size(),
			 sc.size(),
			 NGHTTP3_NV_FLAG_NO_COPY_NAME});
	}
	nghttp3_data_reader dr{};
	dr.read_data = h3_read_response_body_cb;
	auto const submitted = nghttp3_conn_submit_response(
		c->h3conn.get(),
		s.stream_id,
		nva.data(),
		nva.size(),
		suppress_body ? nullptr : &dr);
	if (submitted != 0) {
		conflux::utils::eprintln(
			std::format("h3_submit_response: failed stream={} error={}", s.stream_id, nghttp3_strerror(submitted)));
		h3_reject_stream(c, s, s.stream_id, NGHTTP3_H3_INTERNAL_ERROR);
	}
}
struct CidHash {
	std::size_t operator ()(
		ConnectionIdKey const &key) const noexcept {
		std::size_t hash = 0xcbf29ce484222325ULL;
		for (auto byte: std::span{key.bytes}.first(key.length)) {
			hash ^= byte;
			hash *= 0x100000001b3ULL;
		}
		return hash;
	}

	std::size_t operator ()(
		std::array<std::uint8_t, kCidLen> const &k) const noexcept {
		std::size_t h = 0xcbf29ce484222325ULL;
		for (auto b: k) {
			h ^= b;
			h *= 0x100000001b3ULL;
		}
		return h;
	}
};

} // namespace http3_detail
export namespace conflux::http::detail {

using namespace http3_detail;

class Http3Listener {
public:
	Http3Listener(
		conflux::http::Router const *router,
		conflux::http::Http3Config const &cfg,
		std::size_t upload_stream_queue_capacity,
		std::uint16_t port,
		SSL_CTX *ssl_ctx,
		conflux::http::ParserLimits parser_limits = {},
		std::uint32_t request_timeout_ms = 30000)
		: router_(router)
		, cfg_(cfg)
		, upload_stream_queue_capacity_{upload_stream_queue_capacity == 0 ? 1 : upload_stream_queue_capacity}
		, port_(port)
		, ssl_ctx_(ssl_ctx)
		, parser_limits_(parser_limits)
		, request_timeout_ms_(request_timeout_ms) {}
	~Http3Listener() { stop(); }
	Http3Listener(Http3Listener const &) = delete;
	Http3Listener &operator =(Http3Listener const &) = delete;
	Http3Listener(Http3Listener &&) = delete;
	Http3Listener &operator =(Http3Listener &&) = delete;
	void start() {
		std::scoped_lock const lk{stop_mu_};
		if (ngtcp2_crypto_ossl_init() != 0) {
			throw std::runtime_error{"ngtcp2_crypto_ossl_init failed"};
		}
		if (RAND_bytes(retry_secret_.data(), static_cast<int>(retry_secret_.size())) != 1) {
			throw std::runtime_error{"RAND_bytes(retry_secret) failed"};
		}
		shutdown_efd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (shutdown_efd_ < 0) {
			throw std::runtime_error{"eventfd(h3 shutdown) failed"};
		}
		timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
		if (timer_fd_ < 0) {
			::close(shutdown_efd_);
			shutdown_efd_ = -1;
			throw std::runtime_error{"timerfd_create(h3) failed"};
		}
		udp_fd_ = ::socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
		if (udp_fd_ < 0) {
			::close(timer_fd_);
			::close(shutdown_efd_);
			timer_fd_ = -1;
			shutdown_efd_ = -1;
			throw std::runtime_error{"socket(AF_INET6 UDP) failed"};
		}
		int on = 1;
		auto _ = setsockopt(udp_fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
		CONFLUX_DISCARD(setsockopt(udp_fd_, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)));
		int off = 0;
		CONFLUX_DISCARD(setsockopt(udp_fd_, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)));
		for (auto const &[level, option]: std::array{
				 std::pair<int, int>{  IPPROTO_IP,       IP_PKTINFO},
				 std::pair<int, int>{IPPROTO_IPV6, IPV6_RECVPKTINFO}
        }) {
			if (::setsockopt(udp_fd_, level, option, &on, sizeof(on)) < 0) {
				int const e = errno;
				::close(udp_fd_);
				::close(timer_fd_);
				::close(shutdown_efd_);
				udp_fd_ = timer_fd_ = shutdown_efd_ = -1;
				throw std::runtime_error{std::format(
					"setsockopt(h3 packet info, level={}, option={}) failed: {}",
					level,
					option,
					strerror(e))};
			}
		}
		sockaddr_in6 bind_addr{};
		bind_addr.sin6_family = AF_INET6;
		bind_addr.sin6_port = htons(port_);
		bind_addr.sin6_addr = in6addr_any;
		if (::bind(udp_fd_, reinterpret_cast<sockaddr *>(&bind_addr), sizeof(bind_addr)) < 0) {
			int const e = errno;
			::close(udp_fd_);
			::close(timer_fd_);
			::close(shutdown_efd_);
			udp_fd_ = timer_fd_ = shutdown_efd_ = -1;
			throw std::runtime_error{std::format("bind(h3 UDP :{}) failed: {}", port_, strerror(e))};
		}
		stopping_.clear(std::memory_order_release);
		thread_ = std::thread{[this] {
			conflux::openssl_raii::OpenSslThreadCleanup const openssl_thread_cleanup;
			run_loop();
		}};
	}
	void stop() {
		std::scoped_lock const lk{stop_mu_};
		if (shutdown_efd_ >= 0 && !stopping_.test_and_set()) {
			std::uint64_t v = 1;
			auto _ = ::write(shutdown_efd_, &v, sizeof(v));
		}
		if (thread_.joinable()) {
			thread_.join();
		}
		if (udp_fd_ >= 0) {
			::close(udp_fd_);
			udp_fd_ = -1;
		}
		if (timer_fd_ >= 0) {
			::close(timer_fd_);
			timer_fd_ = -1;
		}
		if (shutdown_efd_ >= 0) {
			::close(shutdown_efd_);
			shutdown_efd_ = -1;
		}
	}

private:
	void run_loop() {
		std::vector<pollfd> pfds;
		while (!stopping_.test(std::memory_order_acquire)) {
			pfds.clear();
			pfds.push_back({udp_fd_, POLLIN, 0});
			pfds.push_back({shutdown_efd_, POLLIN, 0});
			pfds.push_back({timer_fd_, POLLIN, 0});
			for (auto const &conn: conns_ | std::views::values) {
				for (auto const &stream: conn->streams | std::views::values) {
					if (stream->deferred_response && !stream->response_submitted) {
						pfds.push_back({stream->deferred_response->eventfd_fd(), POLLIN, 0});
					}
				}
			}
			auto deferred_pfds = std::span{pfds}.subspan(3);
			std::ranges::sort(deferred_pfds, {}, &pollfd::fd);
			auto const duplicate_fds = std::ranges::unique(deferred_pfds, {}, &pollfd::fd);
			pfds.erase(
				pfds.begin() + 3 + std::ranges::distance(deferred_pfds.begin(), duplicate_fds.begin()),
				pfds.end());
			int const timeout_ms = compute_poll_timeout_ms();
			int const rv = ::poll(pfds.data(), pfds.size(), timeout_ms);
			if (rv < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;
			}
			if ((pfds[1].revents & POLLIN) != 0) {
				break;
			}
			for (auto const &pfd: std::span{pfds}.subspan(3)) {
				if ((pfd.revents & POLLIN) == 0) {
					continue;
				}
				std::uint64_t notification{};
				ssize_t consumed{};
				do {
					consumed = ::read(pfd.fd, &notification, sizeof(notification));
				} while (consumed < 0 && errno == EINTR);
				if (consumed < 0 && errno != EAGAIN) {
					conflux::utils::eprintln(
						std::format("HTTP/3 deferred notification read failed: fd={}, errno={}", pfd.fd, errno));
				}
			}
			if ((pfds[2].revents & POLLIN) != 0) {
				std::uint64_t expirations{};
				auto _ = ::read(timer_fd_, &expirations, sizeof(expirations));
			}
			if ((pfds[0].revents & POLLIN) != 0) {
				drain_udp();
			}
			process_expirations();
			process_deferred_responses();
			flush_all();
			arm_earliest_timer();
			gc_closed_conns();
		}
		drain_close_all();
	}
	static std::array<std::uint8_t, 16> remote_ip_key(
		sockaddr_storage const &ss) {
		std::array<std::uint8_t, 16> key{};
		if (ss.ss_family == AF_INET6) {
			memcpy(key.data(), &reinterpret_cast<sockaddr_in6 const &>(ss).sin6_addr, 16);
		} else if (ss.ss_family == AF_INET) {
			key[10] = 0xff;
			key[11] = 0xff;
			memcpy(key.data() + 12, &reinterpret_cast<sockaddr_in const &>(ss).sin_addr, 4);
		}
		return key;
	}
	[[nodiscard]] int compute_poll_timeout_ms() const {
		std::uint64_t const now = now_ns();
		std::uint64_t earliest = UINT64_MAX;
		for (auto const &[k, c]: conns_) {
			if (c->closed || c->closing) {
				continue;
			}
			std::uint64_t const exp = ngtcp2_conn_get_expiry(c->conn.get());
			if (exp < earliest) {
				earliest = exp;
			}
			for (auto const &stream: c->streams | std::views::values) {
				if (!stream->request_complete
					&& !stream->rejected
					&& !stream->request_body_cancelled
					&& c->request_timeout_ms != 0) {
					earliest = std::min<std::uint64_t>(
						earliest,
						stream->request_started + static_cast<std::uint64_t>(c->request_timeout_ms) * 1000000ULL);
				}
				if (stream->response_submitted && !stream->rejected && c->request_timeout_ms != 0) {
					earliest = std::min<std::uint64_t>(
						earliest,
						stream->response_progress + static_cast<std::uint64_t>(c->request_timeout_ms) * 1000000ULL);
				}
				if (!stream->deferred_response || stream->response_submitted) {
					continue;
				}
				auto const deadline = stream->deferred_response->deadline().time_since_epoch();
				auto const deadline_ns =
					static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline).count());
				earliest = std::min(earliest, deadline_ns);
			}
		}
		if (earliest == UINT64_MAX) {
			return -1;
		}
		if (earliest <= now) {
			return 0;
		}
		std::uint64_t const delta = earliest - now;
		std::uint64_t const ms = delta / 1000000ULL;
		return static_cast<int>(std::min<std::uint64_t>(ms, 1000ULL));
	}
	void arm_earliest_timer() {
		std::uint64_t earliest = UINT64_MAX;
		for (auto const &[k, c]: conns_) {
			if (c->closed || c->closing) {
				continue;
			}
			std::uint64_t const exp = ngtcp2_conn_get_expiry(c->conn.get());
			if (exp < earliest) {
				earliest = exp;
			}
		}
		itimerspec ts{};
		if (earliest == UINT64_MAX) {
			auto _ = timerfd_settime(timer_fd_, 0, &ts, nullptr);
			return;
		}
		std::uint64_t const now = now_ns();
		std::uint64_t const delta = earliest > now ? earliest - now : 1;
		ts.it_value.tv_sec = static_cast<time_t>(delta / 1000000000ULL);
		ts.it_value.tv_nsec = static_cast<long>(delta % 1000000000ULL);
		auto _ = timerfd_settime(timer_fd_, 0, &ts, nullptr);
	}
	void process_expirations() {
		std::uint64_t const now = now_ns();
		for (auto &[k, c]: conns_) {
			if (c->closed || c->closing) {
				continue;
			}
			std::vector<std::int64_t> expired;
			for (auto const &stream: c->streams | std::views::values) {
				if (!stream->request_complete
					&& !stream->rejected
					&& !stream->request_body_cancelled
					&& c->request_timeout_ms != 0
					&& now - stream->request_started
						   >= static_cast<std::uint64_t>(c->request_timeout_ms) * 1000000ULL) {
					expired.push_back(stream->stream_id);
				} else if (
					stream->response_submitted
					&& !stream->rejected
					&& c->request_timeout_ms != 0
					&& now - stream->response_progress
						   >= static_cast<std::uint64_t>(c->request_timeout_ms) * 1000000ULL) {
					expired.push_back(stream->stream_id);
				}
			}
			for (auto id: expired) {
				auto it = c->streams.find(id);
				if (it == c->streams.end()) {
					continue;
				}
				auto &stream = *it->second;
				if (stream.upload_body) {
					stream.upload_body->fail(
						{.kind = conflux::http::UploadErrorKind::timeout,
						 .detail = "HTTP/3 request deadline exceeded"});
				}
				if (stream.deferred_response) {
					stream.deferred_response->cancel_deadline();
				}
				h3_reject_stream(c.get(), stream, id, NGHTTP3_H3_REQUEST_CANCELLED);
				dirty_conns_.insert(c->scid_key);
			}
			if (ngtcp2_conn_get_expiry(c->conn.get()) <= now) {
				int const rc = ngtcp2_conn_handle_expiry(c->conn.get(), now);
				if (rc != 0) {
					c->closed = rc == NGTCP2_ERR_IDLE_CLOSE;
					c->closing = true;
				} else {
					dirty_conns_.insert(c->scid_key);
				}
			}
		}
	}
	void process_deferred_responses() {
		auto const now = std::chrono::steady_clock::now();
		for (auto &conn: conns_ | std::views::values) {
			for (auto &stream: conn->streams | std::views::values) {
				if (!stream->deferred_response || stream->response_submitted) {
					continue;
				}
				auto _ = stream->deferred_response->expire_if_past_deadline(now);
				bool const was_submitted = stream->response_submitted;
				h3_process_deferred_response(conn.get(), *stream);
				if (!was_submitted && stream->response_submitted) {
					dirty_conns_.insert(conn->scid_key);
				}
			}
		}
	}
	void flush_all() {
		for (auto const &k: dirty_conns_) {
			if (auto it = conns_.find(k); it != conns_.end() && !it->second->closed) {
				send_stream_data(it->second.get());
			}
		}
		dirty_conns_.clear();
	}
	[[nodiscard]] ssize_t send_packet(
		std::span<std::uint8_t const> packet,
		ngtcp2_path const &path) const {
		auto const &local = *reinterpret_cast<sockaddr_in6 const *>(path.local.addr);
		auto const interface_index = static_cast<unsigned int>(reinterpret_cast<std::uintptr_t>(path.user_data));
		alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(in6_pktinfo))> control{};
		iovec buffer{.iov_base = const_cast<std::uint8_t *>(packet.data()), .iov_len = packet.size()};
		msghdr message{
			.msg_name = path.remote.addr,
			.msg_namelen = path.remote.addrlen,
			.msg_iov = &buffer,
			.msg_iovlen = 1,
			.msg_control = control.data(),
			.msg_controllen = control.size()};
		auto *header = CMSG_FIRSTHDR(&message);
		if (IN6_IS_ADDR_V4MAPPED(&local.sin6_addr)) {
			in_pktinfo info{.ipi_ifindex = static_cast<int>(interface_index)};
			memcpy(&info.ipi_spec_dst, local.sin6_addr.s6_addr + 12, sizeof(info.ipi_spec_dst));
			header->cmsg_level = IPPROTO_IP;
			header->cmsg_type = IP_PKTINFO;
			header->cmsg_len = CMSG_LEN(sizeof(info));
			message.msg_controllen = CMSG_SPACE(sizeof(info));
			memcpy(CMSG_DATA(header), &info, sizeof(info));
		} else {
			in6_pktinfo const info{.ipi6_addr = local.sin6_addr, .ipi6_ifindex = interface_index};
			header->cmsg_level = IPPROTO_IPV6;
			header->cmsg_type = IPV6_PKTINFO;
			header->cmsg_len = CMSG_LEN(sizeof(info));
			memcpy(CMSG_DATA(header), &info, sizeof(info));
		}
		ssize_t sent{};
		do {
			sent = ::sendmsg(udp_fd_, &message, 0);
		} while (sent < 0 && errno == EINTR);
		if (sent < 0) {
			conflux::utils::eprintln(std::format("HTTP/3 sendmsg failed: errno={}", errno));
		}
		return sent;
	}
	void drain_udp() {
		static constexpr std::size_t kBatch = 32;
		struct PacketControl {
			alignas(
				cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(in6_pktinfo)) + CMSG_SPACE(sizeof(in_pktinfo))> data{};
		};
		std::array<std::uint8_t[kMaxUdpPayload], kBatch> bufs;
		std::array<sockaddr_storage, kBatch> addrs;
		std::array<PacketControl, kBatch> controls{};
		std::array<iovec, kBatch> iovs;
		std::array<mmsghdr, kBatch> msgs;
		for (std::size_t i = 0; i < kBatch; ++i) {
			iovs[i].iov_base = bufs[i];
			iovs[i].iov_len = kMaxUdpPayload;
			msgs[i].msg_hdr.msg_iov = &iovs[i];
			msgs[i].msg_hdr.msg_iovlen = 1;
			msgs[i].msg_hdr.msg_control = nullptr;
			msgs[i].msg_hdr.msg_controllen = 0;
		}
		static constexpr std::size_t kMaxBatches = 8;
		for (std::size_t batch = 0; batch < kMaxBatches && !stopping_.test(std::memory_order_acquire); ++batch) {
			for (std::size_t i = 0; i < kBatch; ++i) {
				msgs[i].msg_hdr.msg_name = &addrs[i];
				msgs[i].msg_hdr.msg_namelen = sizeof(addrs[i]);
				msgs[i].msg_hdr.msg_flags = 0;
				msgs[i].msg_hdr.msg_control = controls[i].data.data();
				msgs[i].msg_hdr.msg_controllen = controls[i].data.size();
			}
			int const n = ::recvmmsg(udp_fd_, msgs.data(), static_cast<unsigned int>(kBatch), MSG_DONTWAIT, nullptr);
			if (n < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
					conflux::utils::eprintln(std::format("HTTP/3 recvmmsg failed: errno={}", errno));
				}
				return;
			}
			if (n == 0) {
				return;
			}
			for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) {
				if (msgs[i].msg_len == 0 || (msgs[i].msg_hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
					continue;
				}
				Http3LocalEndpoint local{};
				local.address.sin6_family = AF_INET6;
				local.address.sin6_port = htons(port_);
				bool found_local = false;
				for (auto *control = CMSG_FIRSTHDR(&msgs[i].msg_hdr); control != nullptr;
					 control = CMSG_NXTHDR(&msgs[i].msg_hdr, control)) {
					if (control->cmsg_level == IPPROTO_IPV6
						&& control->cmsg_type == IPV6_PKTINFO
						&& control->cmsg_len >= CMSG_LEN(sizeof(in6_pktinfo))) {
						in6_pktinfo info{};
						memcpy(&info, CMSG_DATA(control), sizeof(info));
						local.address.sin6_addr = info.ipi6_addr;
						local.interface_index = info.ipi6_ifindex;
						found_local = true;
						break;
					}
					if (control->cmsg_level == IPPROTO_IP
						&& control->cmsg_type == IP_PKTINFO
						&& control->cmsg_len >= CMSG_LEN(sizeof(in_pktinfo))) {
						in_pktinfo info{};
						memcpy(&info, CMSG_DATA(control), sizeof(info));
						local.address.sin6_addr = {};
						local.address.sin6_addr.s6_addr[10] = 0xff;
						local.address.sin6_addr.s6_addr[11] = 0xff;
						memcpy(local.address.sin6_addr.s6_addr + 12, &info.ipi_addr, sizeof(info.ipi_addr));
						local.interface_index = static_cast<unsigned int>(info.ipi_ifindex);
						found_local = true;
					}
				}
				if (!found_local) {
					conflux::utils::eprintln("HTTP/3 packet has no destination address");
					continue;
				}
				if (IN6_IS_ADDR_LINKLOCAL(&local.address.sin6_addr)) {
					local.address.sin6_scope_id = local.interface_index;
				}
				handle_packet(
					static_cast<std::uint8_t const *>(iovs[i].iov_base),
					msgs[i].msg_len,
					addrs[i],
					msgs[i].msg_hdr.msg_namelen,
					local);
			}
		}
	}
	void handle_packet(
		std::uint8_t const *pkt,
		std::size_t pktlen,
		sockaddr_storage const &remote,
		socklen_t remote_len,
		Http3LocalEndpoint &local) {
		ngtcp2_version_cid vcid{};
		int const rv = ngtcp2_pkt_decode_version_cid(&vcid, pkt, pktlen, kCidLen);
		if (rv != 0 || vcid.dcidlen > NGTCP2_MAX_CIDLEN || vcid.scidlen > NGTCP2_MAX_CIDLEN) {
			return;
		}
		auto const key = cid_to_key(std::span{vcid.dcid, vcid.dcidlen});
		Http3Conn *c = nullptr;
		if (auto it = cid_index_.find(key); it != cid_index_.end()) {
			c = it->second;
		} else {
			c = accept_new_conn(pkt, pktlen, remote, remote_len, local);
			if (c == nullptr) {
				return;
			}
		}
		ngtcp2_path path{};
		path.local.addr = reinterpret_cast<ngtcp2_sockaddr *>(&local.address);
		path.local.addrlen = sizeof(local.address);
		path.user_data = reinterpret_cast<void *>(static_cast<std::uintptr_t>(local.interface_index));
		sockaddr_storage remote_copy = remote;
		path.remote.addr = reinterpret_cast<ngtcp2_sockaddr *>(&remote_copy);
		path.remote.addrlen = remote_len;
		ngtcp2_pkt_info pi{};
		int const prv = ngtcp2_conn_read_pkt(c->conn.get(), &path, &pi, pkt, pktlen, now_ns());
		if (prv != 0) {
			if (prv == NGTCP2_ERR_DRAINING || prv == NGTCP2_ERR_CLOSING || prv == NGTCP2_ERR_DROP_CONN) {
				c->closing = true;
				c->closed = true;
				for (auto const &k: c->cid_keys) {
					cid_index_.erase(k);
				}
				return;
			}
			if (prv == NGTCP2_ERR_RETRY) {
				// Remove newly-created connection before sending Retry.
				for (auto const &k: c->cid_keys) {
					cid_index_.erase(k);
				}
				auto const ipkey = c->ip_key;
				auto const scid_key = c->scid_key;
				if (auto cnt = ip_conn_count_.find(ipkey); cnt != ip_conn_count_.end()) {
					if (--(cnt->second) <= 0) {
						ip_conn_count_.erase(cnt);
					}
				}
				free_quic_state(c);
				conns_.erase(scid_key);
				// Generate Retry token.
				std::uint8_t token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN];
				ngtcp2_cid odcid{};
				odcid.datalen = vcid.dcidlen;
				memcpy(odcid.data, vcid.dcid, vcid.dcidlen);
				ngtcp2_cid retry_scid{};
				retry_scid.datalen = kCidLen;
				if (RAND_bytes(retry_scid.data, static_cast<int>(retry_scid.datalen)) != 1) {
					return;
				}
				ngtcp2_cid client_scid{};
				client_scid.datalen = vcid.scidlen;
				memcpy(client_scid.data, vcid.scid, vcid.scidlen);
				ngtcp2_ssize const tokenlen = ngtcp2_crypto_generate_retry_token(
					token,
					retry_secret_.data(),
					retry_secret_.size(),
					vcid.version,
					reinterpret_cast<ngtcp2_sockaddr const *>(&remote),
					remote_len,
					&retry_scid,
					&odcid,
					now_ns());
				if (tokenlen < 0) {
					return;
				}
				std::uint8_t retry_buf[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
				ngtcp2_ssize const wlen = ngtcp2_crypto_write_retry(
					retry_buf,
					sizeof(retry_buf),
					vcid.version,
					&client_scid,
					&retry_scid,
					&odcid,
					token,
					static_cast<std::size_t>(tokenlen));
				if (wlen > 0) {
					auto _ = send_packet(std::span{retry_buf}.first(static_cast<std::size_t>(wlen)), path);
				}
				return;
			}
			c->closing = true;
		}
		send_stream_data(c);
	}
	Http3Conn *accept_new_conn(
		std::uint8_t const *pkt,
		std::size_t pktlen,
		sockaddr_storage const &remote,
		socklen_t remote_len,
		Http3LocalEndpoint &local) {
		if (conns_.size() >= 65536U) {
			return nullptr;
		}
		auto const ipkey = remote_ip_key(remote);
		{
			auto it = ip_conn_count_.find(ipkey);
			if (it != ip_conn_count_.end() && it->second >= 100) {
				return nullptr;
			}
		}
		ngtcp2_pkt_hd hd{};
		if (ngtcp2_accept(&hd, pkt, pktlen) != 0) {
			return nullptr;
		}
		auto const timestamp = now_ns();
		ngtcp2_cid original_dcid = hd.dcid;
		if (hd.tokenlen != 0
			&& ngtcp2_crypto_verify_retry_token(
				   &original_dcid,
				   hd.token,
				   hd.tokenlen,
				   retry_secret_.data(),
				   retry_secret_.size(),
				   hd.version,
				   reinterpret_cast<ngtcp2_sockaddr const *>(&remote),
				   remote_len,
				   &hd.dcid,
				   kRetryTokenTimeout,
				   timestamp)
				   != 0) {
			std::array<std::uint8_t, kMaxUdpPayload> packet{};
			auto const written = ngtcp2_crypto_write_connection_close(
				packet.data(),
				packet.size(),
				hd.version,
				&hd.scid,
				&hd.dcid,
				NGTCP2_INVALID_TOKEN,
				nullptr,
				0);
			if (written > 0) {
				sockaddr_storage remote_copy = remote;
				ngtcp2_path const path{
					.local =
						{.addr = reinterpret_cast<ngtcp2_sockaddr *>(&local.address), .addrlen = sizeof(local.address)},
					.remote = {  .addr = reinterpret_cast<ngtcp2_sockaddr *>(&remote_copy),            .addrlen = remote_len},
					.user_data = reinterpret_cast<void *>(static_cast<std::uintptr_t>(local.interface_index))
                };
				auto _ = send_packet(std::span{packet}.first(static_cast<std::size_t>(written)), path);
			} else {
				conflux::utils::eprintln("HTTP/3 could not encode INVALID_TOKEN connection close");
			}
			return nullptr;
		}
		auto c = std::make_unique<Http3Conn>();
		c->router = router_;
		c->listener = this;
		c->ip_key = ipkey;
		c->max_body_size = cfg_.max_body_size;
		c->max_buffered_body_bytes = cfg_.max_buffered_body_bytes;
		c->parser_limits = parser_limits_;
		c->request_timeout_ms = request_timeout_ms_;
		c->upload_stream_queue_capacity = upload_stream_queue_capacity_;
		memcpy(&c->remote_addr, &remote, remote_len);
		c->remote_addrlen = remote_len;
		c->local_addrlen = sizeof(local.address);
		memcpy(&c->local_addr, &local.address, c->local_addrlen);
		ngtcp2_cid scid{};
		scid.datalen = kCidLen;
		if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
			return nullptr;
		}
		std::copy_n(scid.data, kCidLen, c->scid_key.begin());
		c->cid_keys.push_back(cid_to_key(std::span{scid.data, scid.datalen}));
		ngtcp2_path path{};
		path.local.addr = reinterpret_cast<ngtcp2_sockaddr *>(&c->local_addr);
		path.local.addrlen = c->local_addrlen;
		path.user_data = reinterpret_cast<void *>(static_cast<std::uintptr_t>(local.interface_index));
		path.remote.addr = reinterpret_cast<ngtcp2_sockaddr *>(&c->remote_addr);
		path.remote.addrlen = c->remote_addrlen;
		ngtcp2_settings settings;
		ngtcp2_settings_default(&settings);
		settings.initial_ts = timestamp;
		settings.max_tx_udp_payload_size = kMaxUdpPayload;
		if (hd.tokenlen != 0) {
			settings.token = hd.token;
			settings.tokenlen = hd.tokenlen;
			settings.token_type = NGTCP2_TOKEN_TYPE_RETRY;
		}
		ngtcp2_transport_params params;
		ngtcp2_transport_params_default(&params);
		params.max_udp_payload_size = kMaxUdpPayload;
		params.initial_max_stream_data_bidi_local = cfg_.max_stream_data;
		params.initial_max_stream_data_bidi_remote = cfg_.max_stream_data;
		params.initial_max_stream_data_uni = cfg_.max_stream_data;
		params.initial_max_data = cfg_.max_conn_data;
		params.initial_max_streams_bidi = cfg_.max_streams_bidi;
		params.initial_max_streams_uni = 3;
		params.max_idle_timeout = static_cast<ngtcp2_duration>(cfg_.idle_timeout_ms) * NGTCP2_MILLISECONDS;
		params.original_dcid_present = 1;
		params.original_dcid = original_dcid;
		if (hd.tokenlen != 0) {
			params.retry_scid_present = 1;
			params.retry_scid = hd.dcid;
		}
		ngtcp2_callbacks cbs{};
		fill_callbacks(cbs);
		{
			ngtcp2_conn *raw{nullptr};
			if (ngtcp2_conn_server_new(
					&raw,
					&hd.scid,
					&scid,
					&path,
					hd.version,
					&cbs,
					&settings,
					&params,
					nullptr,
					c.get())
				!= 0) {
				return nullptr;
			}
			c->conn.reset(raw);
		}
		c->ssl.reset(SSL_new(ssl_ctx_));
		if (!c->ssl.get()) {
			return nullptr;
		}
		c->conn_ref.get_conn = crypto_conn_ref_get_conn;
		c->conn_ref.user_data = c.get();
		SSL_set_accept_state(c->ssl.get());
		{
			ngtcp2_crypto_ossl_ctx *raw{nullptr};
			if (ngtcp2_crypto_ossl_ctx_new(&raw, c->ssl.get()) != 0) {
				return nullptr;
			}
			c->ossl_ctx.reset(raw);
		}
		if (ngtcp2_crypto_ossl_configure_server_session(c->ssl.get()) != 0) {
			return nullptr;
		}
		SSL_set_app_data(c->ssl.get(), &c->conn_ref);
		ngtcp2_conn_set_tls_native_handle(c->conn.get(), c->ossl_ctx.get());
		auto const key = c->scid_key;
		auto const client_dcid_key = cid_to_key(std::span{hd.dcid.data, hd.dcid.datalen});
		c->cid_keys.push_back(client_dcid_key);
		++ip_conn_count_[ipkey];
		auto [it, inserted] = conns_.emplace(key, std::move(c));
		auto *raw = it->second.get();
		cid_index_.emplace(raw->cid_keys.front(), raw);
		cid_index_.emplace(client_dcid_key, raw);
		return raw;
	}
	void send_stream_data(
		Http3Conn *c) {
		if (c->closed || c->closing) {
			return;
		}
		struct PacketPacingUpdate {
			ngtcp2_conn *connection;
			bool transmitted{};
			~PacketPacingUpdate() {
				if (transmitted) {
					ngtcp2_conn_update_pkt_tx_time(connection, now_ns());
				}
			}
		} pacing{c->conn.get()};
		std::uint8_t buf[kMaxUdpPayload];
		ngtcp2_path_storage ps;
		ngtcp2_path_storage_zero(&ps);
		ngtcp2_pkt_info pi{};
		auto packet_time = now_ns();
		for (;;) {
			std::int64_t stream_id = -1;
			int fin = 0;
			nghttp3_vec vec[16];
			nghttp3_ssize sveccnt = 0;
			if (c->h3conn.get() != nullptr) {
				sveccnt = nghttp3_conn_writev_stream(c->h3conn.get(), &stream_id, &fin, vec, 16);
				if (sveccnt < 0) {
					c->closing = true;
					return;
				}
			}
			ngtcp2_ssize ndatalen{};
			std::uint32_t const flags = (sveccnt > 0 ? NGTCP2_WRITE_STREAM_FLAG_MORE : NGTCP2_WRITE_STREAM_FLAG_NONE)
									  | (fin != 0 ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0u);
			ngtcp2_ssize const nwrite = ngtcp2_conn_writev_stream(
				c->conn.get(),
				&ps.path,
				&pi,
				buf,
				sizeof(buf),
				&ndatalen,
				flags,
				stream_id,
				reinterpret_cast<ngtcp2_vec *>(vec),
				static_cast<std::size_t>(sveccnt),
				packet_time);
			if (ndatalen > 0) {
				if (auto it = c->streams.find(stream_id); it != c->streams.end()) {
					it->second->response_progress = packet_time;
				}
			}
			if (nwrite < 0) {
				if (nwrite == NGTCP2_ERR_WRITE_MORE) {
					if (c->h3conn.get() != nullptr && ndatalen >= 0) {
						auto _ = nghttp3_conn_add_write_offset(
							c->h3conn.get(),
							stream_id,
							static_cast<std::size_t>(ndatalen));
					}
					continue;
				}
				if (nwrite == NGTCP2_ERR_STREAM_DATA_BLOCKED && c->h3conn.get() != nullptr) {
					nghttp3_conn_block_stream(c->h3conn.get(), stream_id);
					continue;
				}
				if ((nwrite == NGTCP2_ERR_STREAM_SHUT_WR || nwrite == NGTCP2_ERR_STREAM_NOT_FOUND)
					&& c->h3conn.get() != nullptr) {
					nghttp3_conn_shutdown_stream_write(c->h3conn.get(), stream_id);
					continue;
				}
				c->closing = true;
				return;
			}
			if (nwrite == 0) {
				if (ndatalen >= 0 && c->h3conn.get() != nullptr) {
					auto _ =
						nghttp3_conn_add_write_offset(c->h3conn.get(), stream_id, static_cast<std::size_t>(ndatalen));
				}
				return;
			}
			if (ndatalen >= 0 && c->h3conn.get() != nullptr) {
				auto _ = nghttp3_conn_add_write_offset(c->h3conn.get(), stream_id, static_cast<std::size_t>(ndatalen));
			}
			auto const sent = send_packet(std::span{buf}.first(static_cast<std::size_t>(nwrite)), ps.path);
			pacing.transmitted = pacing.transmitted || sent >= 0;
			packet_time = now_ns();
		}
	}
	void write_immediate_close(
		Http3Conn *c) {
		if (c->conn.get() == nullptr || c->closed) {
			return;
		}
		std::uint8_t buf[kMaxUdpPayload];
		ngtcp2_path_storage ps;
		ngtcp2_path_storage_zero(&ps);
		ngtcp2_ccerr ccerr;
		ngtcp2_ccerr_default(&ccerr);
		if (auto const alert = ngtcp2_conn_get_tls_alert(c->conn.get()); alert != 0) {
			ngtcp2_ccerr_set_tls_alert(&ccerr, alert, nullptr, 0);
		}
		ngtcp2_pkt_info pi{};
		ngtcp2_ssize const n =
			ngtcp2_conn_write_connection_close(c->conn.get(), &ps.path, &pi, buf, sizeof(buf), &ccerr, now_ns());
		if (n > 0) {
			auto _ = send_packet(std::span{buf}.first(static_cast<std::size_t>(n)), ps.path);
		}
		c->closed = true;
	}
	static void free_quic_state(
		Http3Conn *c) noexcept {
		for (auto &stream: c->streams | std::views::values) {
			if (stream->upload_body && !stream->request_complete) {
				stream->upload_body->fail(
					conflux::http::UploadError{
						.kind = conflux::http::UploadErrorKind::cancelled,
						.detail = "HTTP/3 connection closed"});
			}
			if (stream->deferred_response) {
				stream->deferred_response->cancel_shutdown();
			}
		}
		c->streams.clear();
		c->h3conn.reset();
		c->ossl_ctx.reset();
		c->ssl.reset();
		c->conn.reset();
	}
	void drain_close_all() {
		for (auto &[k, c]: conns_) {
			write_immediate_close(c.get());
			free_quic_state(c.get());
		}
		conns_.clear();
		cid_index_.clear();
		ip_conn_count_.clear();
	}
	void gc_closed_conns() {
		for (auto it = conns_.begin(); it != conns_.end();) {
			if (it->second->closing && !it->second->closed) {
				if (ngtcp2_conn_in_draining_period(it->second->conn.get()) != 0
					|| ngtcp2_conn_in_closing_period(it->second->conn.get()) != 0) {
					it->second->closed = true;
				} else {
					write_immediate_close(it->second.get());
				}
			}
			if (it->second->closed) {
				for (auto const &k: it->second->cid_keys) {
					cid_index_.erase(k);
				}
				auto const &ipkey = it->second->ip_key;
				if (auto cnt = ip_conn_count_.find(ipkey); cnt != ip_conn_count_.end()) {
					if (--(cnt->second) <= 0) {
						ip_conn_count_.erase(cnt);
					}
				}
				free_quic_state(it->second.get());
				it = conns_.erase(it);
			} else {
				++it;
			}
		}
	}

public:
	void register_cid(
		Http3Conn *c,
		ConnectionIdKey const &key) {
		cid_index_.insert_or_assign(key, c);
	}
	void unregister_cid(
		ConnectionIdKey const &key) {
		cid_index_.erase(key);
	}

private:
	conflux::http::Router const *router_;
	conflux::http::Http3Config cfg_;
	std::size_t upload_stream_queue_capacity_;
	std::uint16_t port_;
	SSL_CTX *ssl_ctx_;
	conflux::http::ParserLimits parser_limits_;
	std::uint32_t request_timeout_ms_;
	int udp_fd_{-1};
	int shutdown_efd_{-1};
	int timer_fd_{-1};
	std::atomic_flag stopping_{};
	std::thread thread_;
	std::mutex stop_mu_;
	std::array<std::uint8_t, 32> retry_secret_{};
	std::unordered_map<std::array<std::uint8_t, 16>, int, CidHash> ip_conn_count_;
	std::unordered_map<std::array<std::uint8_t, kCidLen>, std::unique_ptr<Http3Conn>, CidHash> conns_;
	std::unordered_set<std::array<std::uint8_t, kCidLen>, CidHash> dirty_conns_;
	std::unordered_map<ConnectionIdKey, Http3Conn *, CidHash> cid_index_;
};

} // namespace conflux::http::detail
namespace http3_detail {

inline void register_cid_on_listener(
	Http3Conn *c,
	ConnectionIdKey const &key) {
	if (c->listener != nullptr) {
		static_cast<conflux::http::detail::Http3Listener *>(c->listener)->register_cid(c, key);
	}
}
inline void unregister_cid_on_listener(
	Http3Conn *c,
	ConnectionIdKey const &key) {
	if (c->listener != nullptr) {
		static_cast<conflux::http::detail::Http3Listener *>(c->listener)->unregister_cid(key);
	}
}

} // namespace http3_detail
