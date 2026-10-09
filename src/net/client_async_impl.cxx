module;
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <liburing.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
	#include <openssl/x509.h>
#endif

module conflux.net.async_client;
import std;
import conflux.types;
import conflux.net.http.parse_helpers;
import conflux.net.http.types;
import conflux.net.http.request;
import conflux.net.client_wire;
import conflux.utils;
import conflux.work;
import conflux.work.race;
import conflux.work.uring_executor;
import conflux.uring.completion;
import conflux.socket_io;
import conflux.socket_io.coro;
import conflux.socket_io.blocking;
import conflux.net.client;
import conflux.net.cancel;
import conflux.dns_bridge;
import conflux.net.dns;
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
namespace async_detail {

using namespace conflux::http;
using namespace conflux::socket_io;
using conflux::IoError;
namespace wroot = conflux::work::root;
using TP = std::chrono::steady_clock::time_point;

constexpr std::size_t kClientMaxChunkCount = 100000;

constexpr std::uint64_t pack_socket_ud(
	std::uint32_t slot,
	std::uint32_t gen) noexcept {
	return (static_cast<std::uint64_t>(gen) << 32U) | slot;
}

struct OneShotSocketRing {
	::io_uring ring{};
	conflux::uring::CompletionTable completions{};
	SocketTaskRing task_ring;
	bool ring_ok{false};

	OneShotSocketRing()
		: task_ring{SocketRawRing{&ring}, completions, pack_socket_ud} {}
	~OneShotSocketRing() {
		if (ring_ok) {
			::io_uring_queue_exit(&ring);
		}
	}
	OneShotSocketRing(OneShotSocketRing const &) = delete;
	OneShotSocketRing &operator =(OneShotSocketRing const &) = delete;
};

[[nodiscard]] ClientResult make_async_blocking_runtime_error(
	std::string message,
	int os_errno = 0) {
	return std::unexpected(
		HttpError{
			.kind = HttpErrorKind::protocol,
			.phase = HttpPhase::connect,
			.os_errno = os_errno,
			.message = std::move(message)});
}

[[nodiscard]] ClientResult run_async_blocking_send_owned(
	HttpClient const &client,
	ClientRequest request,
	AsyncClientRunOptions opts) {
	if (opts.ring_entries == 0) {
		return make_async_blocking_runtime_error("io_uring_queue_init failed: ring_entries must be > 0", EINVAL);
	}
	OneShotSocketRing runtime{};
	int const rc = ::io_uring_queue_init(opts.ring_entries, &runtime.ring, 0);
	if (rc < 0) {
		return make_async_blocking_runtime_error("io_uring_queue_init failed", -rc);
	}
	runtime.ring_ok = true;

	try {
		return conflux::socket_io::sync_wait_socket_task(
			runtime.task_ring,
			async_send(client, runtime.task_ring, request));
	} catch (wroot::CancelledError const &) {
		return make_async_blocking_runtime_error("async HTTP client operation cancelled");
	} catch (conflux::work::Cancelled const &) {
		return make_async_blocking_runtime_error("async HTTP client operation cancelled");
	} catch (std::exception const &e) {
		return make_async_blocking_runtime_error(std::format("async HTTP client runtime failed: {}", e.what()));
	} catch (...) {
		return make_async_blocking_runtime_error("async HTTP client runtime failed with unknown exception");
	}
}

[[nodiscard]] std::span<std::uint8_t const> byte_view(
	std::string_view text) noexcept {
	return {reinterpret_cast<std::uint8_t const *>(text.data()), text.size()};
}

#if CONFLUX_HAS_TLS
[[nodiscard]] std::string tls_error_string() {
	std::string out;
	unsigned long e;
	while ((e = ERR_get_error()) != 0) {
		std::array<char, 256> buf{};
		ERR_error_string_n(e, buf.data(), buf.size());
		if (!out.empty()) {
			out += "; ";
		}
		out += buf.data();
	}
	return out.empty() ? "TLS error" : out;
}
[[nodiscard]] std::string tls_error_string(
	conflux::net_tls::TlsError const &e) {
	auto q = tls_error_string();
	return q.empty() || q == "TLS error" ? std::string{e.what()} : q;
}
#endif
[[nodiscard]] TP client_deadline_after(
	std::chrono::milliseconds timeout,
	TP started = std::chrono::steady_clock::now()) noexcept {
	auto const maximum = std::chrono::floor<std::chrono::milliseconds>(TP::max() - started);
	return timeout.count() <= 0 || timeout >= maximum ? TP::max() : started + timeout;
}
[[nodiscard]] std::chrono::milliseconds remaining_write_budget(
	std::optional<TP> &deadline,
	std::chrono::milliseconds timeout) {
	if (timeout.count() <= 0) {
		return std::chrono::milliseconds{0};
	}
	auto const now = std::chrono::steady_clock::now();
	if (!deadline) {
		deadline = client_deadline_after(timeout, now);
	}
	if (*deadline == TP::max()) {
		return std::chrono::milliseconds{0};
	}
	if (now >= *deadline) {
		throw IoError{ETIMEDOUT, "request write deadline expired"};
	}
	return std::chrono::ceil<std::chrono::milliseconds>(*deadline - now);
}
struct PlainStreamRef {
	TcpStream &s;
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel;
	std::chrono::milliseconds per_recv;
	std::chrono::milliseconds per_write;
	std::optional<TP> write_deadline{};
	[[nodiscard]] wroot::Task<std::size_t> recv(
		std::span<std::uint8_t> buf) {
		auto child = per_recv.count() <= 0 ? s.async_recv_borrowed(buf) : s.async_recv_borrowed(buf, per_recv);
		return cancel->await_child(std::move(child));
	}
	[[nodiscard]] wroot::Task<std::size_t> recv(
		std::span<std::uint8_t> buf,
		std::chrono::milliseconds t) {
		auto child = t.count() <= 0 ? s.async_recv_borrowed(buf) : s.async_recv_borrowed(buf, t);
		return cancel->await_child(std::move(child));
	}
	[[nodiscard]] wroot::Task<void> write(
		std::span<std::uint8_t const> buf) {
		std::size_t sent = 0;
		while (sent < buf.size()) {
			cancel->throw_if_cancelled();
			auto child = s.async_write_borrowed(
				std::span<std::uint8_t const>{buf.data() + sent, buf.size() - sent},
				remaining_write_budget(write_deadline, per_write));
			std::size_t const n = co_await cancel->await_child(std::move(child));
			if (n == 0) {
				throw IoError{ECONNRESET, "tcp: connection closed"};
			}
			sent += n;
		}
	}
};
#if CONFLUX_HAS_TLS
struct TlsStreamRef {
	conflux::net_tls::TcpTlsStream &s;
	std::chrono::milliseconds per_recv;
	std::chrono::milliseconds per_write;
	std::optional<TP> write_deadline{};
	[[nodiscard]] wroot::Task<std::size_t> recv(
		std::span<std::uint8_t> buf) {
		return s.read_some(buf, per_recv);
	}
	[[nodiscard]] wroot::Task<std::size_t> recv(
		std::span<std::uint8_t> buf,
		std::chrono::milliseconds t) {
		return s.read_some(buf, t);
	}
	[[nodiscard]] wroot::Task<void> write(
		std::span<std::uint8_t const> buf) {
		auto const _ = remaining_write_budget(write_deadline, per_write);
		return s.write_all(buf, write_deadline.value_or(TP::max()));
	}
};
#endif
[[nodiscard]] std::expected<std::optional<ClientRequest>, HttpError> follow_redirect(
	ClientRequest const &req,
	ClientResponse const &resp,
	std::span<std::string const> extra_sensitive_headers) {
	return client_wire::follow_redirect_request(req, resp.head.status, resp.head.headers, extra_sensitive_headers);
}

template<typename T>
wroot::Task<std::size_t> recv_before_deadline(
	T &t,
	std::span<std::uint8_t> buf,
	TP deadline) {
	if (deadline == TP::max()) {
		co_return co_await t.recv(buf, std::chrono::milliseconds{0});
	}
	auto const now = std::chrono::steady_clock::now();
	if (now >= deadline) {
		throw IoError{ETIMEDOUT, "tcp: recv timed out"};
	}
	co_return co_await t.recv(buf, std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
}

template<typename T>
wroot::Task<std::string> async_recv_until(
	T &t,
	std::string_view delim,
	std::size_t max_size,
	TP deadline,
	std::string buf = {}) {
	buf.reserve(std::max(buf.size(), std::min<std::size_t>(4096, max_size)));
	if (buf.find(delim) != std::string::npos) {
		co_return buf;
	}
	std::size_t search_from = 0;
	std::array<std::uint8_t, 4096> tmp{};
	while (buf.size() < max_size) {
		std::size_t n;
		auto const previous_size = buf.size();
		try {
			n = co_await recv_before_deadline(t, std::span<std::uint8_t>{tmp.data(), tmp.size()}, deadline);
		} catch (IoError const &) { throw; } catch (...) {
			throw;
		}
		if (n == 0) {
			break;
		}
		buf.append(reinterpret_cast<char const *>(tmp.data()), n);
		search_from = previous_size > delim.size() ? previous_size - delim.size() + 1 : 0;
		if (buf.find(delim, search_from) != std::string::npos) {
			break;
		}
	}
	co_return buf;
}
template<typename T>
wroot::Task<bool> async_recv_exact(
	T &t,
	std::string &out,
	std::size_t target,
	std::size_t cap,
	TP deadline) {
	std::array<std::uint8_t, 4096> tmp{};
	while (out.size() < target) {
		if (out.size() >= cap) {
			co_return false;
		}
		auto const want = std::min(tmp.size(), target - out.size());
		std::size_t n;
		try {
			n = co_await recv_before_deadline(t, std::span<std::uint8_t>{tmp.data(), want}, deadline);
		} catch (IoError const &) { throw; } catch (...) {
			throw;
		}
		if (n == 0) {
			co_return false;
		}
		out.append(reinterpret_cast<char const *>(tmp.data()), n);
	}
	co_return true;
}
template<typename T>
wroot::Task<void> async_recv_to_eof(
	T &t,
	std::string &out,
	std::size_t cap,
	bool &too_large,
	TP deadline) {
	too_large = out.size() > cap;
	if (too_large) {
		co_return;
	}
	std::array<std::uint8_t, 4096> tmp{};
	for (;;) {
		std::size_t n;
		try {
			n = co_await recv_before_deadline(t, std::span<std::uint8_t>{tmp.data(), tmp.size()}, deadline);
		} catch (IoError const &) { throw; } catch (...) {
			throw;
		}
		if (n == 0) {
			break;
		}
		out.append(reinterpret_cast<char const *>(tmp.data()), n);
		if (out.size() > cap) {
			too_large = true;
			co_return;
		}
	}
}
template<typename T>
wroot::Task<bool> async_recv_chunked(
	T &t,
	std::string &encoded,
	std::string &decoded,
	std::size_t cap,
	std::size_t buf_cap,
	bool &too_large,
	TP deadline,
	std::uint64_t &bytes_received) {
	too_large = false;
	decoded.clear();
	decoded.reserve(std::min(encoded.size(), cap));
	conflux::http::ChunkedDecodeState chunked;
	std::array<std::uint8_t, 4096> tmp{};
	for (;;) {
		auto const rc = conflux::http::decode_chunked_incremental(encoded, 0, cap, kClientMaxChunkCount, chunked);
		if (rc > 0) {
			decoded = std::move(chunked.body);
			co_return true;
		}
		if (rc == -1) {
			co_return false;
		}
		if (rc == -2 || chunked.body.size() > cap || encoded.size() - chunked.pos > buf_cap) {
			too_large = true;
			co_return false;
		}
		if (chunked.pos > 0) {
			encoded.erase(0, chunked.pos);
			chunked.body_start = 0;
			chunked.pos = 0;
		}
		std::size_t n;
		try {
			n = co_await recv_before_deadline(t, std::span<std::uint8_t>{tmp.data(), tmp.size()}, deadline);
		} catch (IoError const &) { throw; } catch (...) {
			throw;
		}
		if (n == 0) {
			co_return false;
		}
		bytes_received += n;
		encoded.append(reinterpret_cast<char const *>(tmp.data()), n);
	}
}
wroot::Task<bool> connect_fallback_delay(
	SocketTaskRing &ring,
	std::chrono::milliseconds delay) {
	co_await async_sleep_for(ring, delay);
	co_return true;
}

wroot::Task<TcpStream> connect_address_family(
	SocketTaskRing &ring,
	std::vector<client_dns_bridge::Endpoint> const &endpoints,
	ConnectOptions copts,
	int family,
	TP deadline,
	std::shared_ptr<wroot::TaskSource<bool>> fallback_ready = {}) {
	std::exception_ptr last_error;
	for (auto const &ep: endpoints) {
		if (ep.family != family) {
			continue;
		}
		if (deadline != TP::max()) {
			auto const remaining = deadline - std::chrono::steady_clock::now();
			if (remaining <= decltype(remaining)::zero()) {
				throw IoError{ETIMEDOUT, "connect deadline expired"};
			}
			copts.timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
		}
		sockaddr_storage ss{};
		memcpy(&ss, ep.addr, ep.addr_len);
		int const fam = (ep.family == 6) ? AF_INET6 : AF_INET;
		try {
			co_return co_await async_tcp_connect(ring, fam, ss, static_cast<socklen_t>(ep.addr_len), copts);
		} catch (wroot::CancelledError const &) { throw; } catch (...) {
			last_error = std::current_exception();
			if (fallback_ready) {
				auto _ = fallback_ready->try_set_value(wroot::Success<bool>{true});
			}
		}
	}
	if (last_error) {
		std::rethrow_exception(last_error);
	}
	throw IoError{ECONNREFUSED, "connect: all endpoints failed"};
}

wroot::Task<TcpStream> connect_fallback_family(
	SocketTaskRing &ring,
	std::vector<client_dns_bridge::Endpoint> const &endpoints,
	ConnectOptions copts,
	int family,
	TP deadline,
	wroot::Task<bool> ready) {
	namespace race = conflux::work::race;
	auto delay = std::chrono::milliseconds{250};
	if (deadline != TP::max()) {
		delay =
			std::min(delay, std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
	}
	auto started = co_await race::race<bool>(
		race::candidate(std::move(ready)),
		race::candidate(connect_fallback_delay(ring, delay)));
	auto _ = std::move(started.outcome).value();
	co_return co_await connect_address_family(ring, endpoints, copts, family, deadline);
}

wroot::Task<TcpStream> staggered_parallel_connect(
	SocketTaskRing &ring,
	std::vector<client_dns_bridge::Endpoint> const &endpoints,
	ConnectOptions copts) {
	if (endpoints.empty()) {
		throw IoError{ECONNREFUSED, "connect: no endpoints"};
	}
	auto const deadline = client_deadline_after(copts.timeout);
	auto const first_family = endpoints.front().family;
	auto const other_family = first_family == 6 ? 4 : 6;
	if (!std::ranges::any_of(endpoints, [&](auto const &ep) { return ep.family == other_family; })) {
		co_return co_await connect_address_family(ring, endpoints, copts, first_family, deadline);
	}
	namespace race = conflux::work::race;
	auto [ready_task, ready_source] = wroot::make_task_source<bool>(wroot::SubmitOptions{.enable_cancellation = true});
	auto ready = std::make_shared<wroot::TaskSource<bool>>(std::move(ready_source));
	auto _ = ready->install_cancel_hook([weak = std::weak_ptr{ready}](wroot::CancelReason reason) noexcept {
		if (auto source = weak.lock()) {
			auto _ = source->try_set_cancelled(reason);
		}
	});
	auto result = co_await race::race<TcpStream>(
		race::race_options{.winner = race::winner_policy::first_success},
		race::candidate(connect_address_family(ring, endpoints, copts, first_family, deadline, ready)),
		race::candidate(
			connect_fallback_family(ring, endpoints, copts, other_family, deadline, std::move(ready_task))));
	co_return std::move(result.outcome).value();
}

template<typename T>
wroot::Task<void> write_http1_request(
	T &stream,
	std::string_view wire,
	std::string_view body) {
	co_await stream.write(byte_view(wire));
	if (!body.empty()) {
		co_await stream.write(byte_view(body));
	}
}

struct BodyReceiveContext {
	bool no_body{};
	bool chunked{};
	bool has_content_length{};
	std::size_t content_length{};
	std::size_t counted_initial_body_bytes{};
	std::size_t max_body_size{};
	std::size_t max_buffered_size{};
};

struct ParsedResponseStart {
	ClientResponse response;
	BodyReceiveContext body_ctx;
};

template<typename T>
wroot::Task<std::optional<HttpError>> receive_http1_body(
	T &stream,
	ClientResponse &response,
	HttpTelemetry &tel,
	BodyReceiveContext ctx,
	TP body_deadline) {
	if (ctx.no_body) {
		response.body.clear();
	} else if (ctx.chunked) {
		std::string decoded;
		bool too_large = false;
		try {
			if (!co_await async_recv_chunked(
					stream,
					response.body,
					decoded,
					ctx.max_body_size,
					ctx.max_buffered_size,
					too_large,
					body_deadline,
					tel.bytes_received)) {
				if (too_large) {
					co_return HttpError{
						.kind = HttpErrorKind::body_too_large,
						.phase = HttpPhase::between_bytes,
						.message = std::format("chunked body exceeds limit {}", ctx.max_body_size)};
				}
				co_return HttpError{
					.kind = HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.message = "failed to receive chunked body"};
			}
		} catch (IoError const &e) {
			co_return HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::between_bytes,
				.os_errno = e.code().value(),
				.message = e.code().value() == ETIMEDOUT ? "timed out receiving chunked body" :
														   std::format("failed to receive chunked body: {}", e.what())};
		}
		response.body = std::move(decoded);
	} else if (ctx.has_content_length && ctx.content_length > response.body.size()) {
		try {
			if (!co_await async_recv_exact(
					stream,
					response.body,
					ctx.content_length,
					ctx.max_body_size,
					body_deadline)) {
				if (response.body.size() >= ctx.max_body_size) {
					co_return HttpError{
						.kind = HttpErrorKind::body_too_large,
						.phase = HttpPhase::between_bytes,
						.message = std::format("body exceeds limit {}", ctx.max_body_size)};
				}
				co_return HttpError{
					.kind = HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.message = "failed to receive body"};
			}
		} catch (IoError const &e) {
			co_return HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::between_bytes,
				.os_errno = e.code().value(),
				.message = e.code().value() == ETIMEDOUT ? "timed out receiving body" :
														   std::format("failed to receive body: {}", e.what())};
		}
		tel.bytes_received += ctx.content_length - ctx.counted_initial_body_bytes;
	} else if (!ctx.has_content_length && !ctx.chunked) {
		bool too_large = false;
		try {
			co_await async_recv_to_eof(stream, response.body, ctx.max_body_size, too_large, body_deadline);
		} catch (IoError const &e) {
			co_return HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::between_bytes,
				.os_errno = e.code().value(),
				.message = e.code().value() == ETIMEDOUT ? "timed out receiving body" :
														   std::format("failed to receive body: {}", e.what())};
		}
		if (too_large) {
			co_return HttpError{
				.kind = HttpErrorKind::body_too_large,
				.phase = HttpPhase::between_bytes,
				.message = std::format("EOF-delimited body exceeds limit {}", ctx.max_body_size)};
		}
		tel.bytes_received += response.body.size() - ctx.counted_initial_body_bytes;
	}
	co_return std::nullopt;
}

[[nodiscard]] std::expected<ParsedResponseStart, HttpError> parse_http1_response_start(
	std::string raw,
	std::string_view method,
	std::size_t max_hdr,
	std::size_t max_body_sz,
	std::size_t max_buf) {
	auto const header_end = raw.find("\r\n\r\n");
	if (header_end == std::string::npos) {
		if (raw.size() >= max_hdr) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::header_too_large,
					.phase = HttpPhase::first_byte,
					.message = std::format("response headers exceed {} bytes", max_hdr)});
		}
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::protocol,
				.phase = HttpPhase::first_byte,
				.message = "response headers missing CRLFCRLF"});
	}
	if (header_end > max_hdr) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::header_too_large,
				.phase = HttpPhase::first_byte,
				.message = std::format("response headers exceed {} bytes", max_hdr)});
	}
	auto const headers_str = std::string_view{raw}.substr(0, header_end);
	auto parsed_head = client_wire::parse_http1_response_head(headers_str, max_body_sz, method);
	if (!parsed_head) {
		return std::unexpected(std::move(parsed_head).error());
	}
	auto const content_length = parsed_head->content_length;
	auto const has_content_length = parsed_head->has_content_length;
	auto const chunked = parsed_head->chunked;
	auto const no_body = method == "HEAD"
					  || (parsed_head->status >= 100 && parsed_head->status < 200)
					  || parsed_head->status == 204
					  || parsed_head->status == 304;
	ClientResponse response;
	response.head.status = parsed_head->status;
	response.head.status_text = std::move(parsed_head->status_text);
	response.head.headers = std::move(parsed_head->headers);
	response.head.set_cookies = std::move(parsed_head->set_cookies);
	response.head.version = parsed_head->http_1_1 ? "HTTP/1.1" : "HTTP/1.0";
	std::size_t const body_offset = header_end + 4;
	std::size_t const initial_body_bytes = raw.size() - body_offset;
	raw.erase(0, body_offset);
	response.body = std::move(raw);
	if (has_content_length && response.body.size() > content_length) {
		response.body.resize(content_length);
	}
	std::size_t const counted_initial_body_bytes =
		has_content_length ? std::min(initial_body_bytes, content_length) : initial_body_bytes;
	return ParsedResponseStart{
		.response = std::move(response),
		.body_ctx =
			BodyReceiveContext{
							   .no_body = no_body,
							   .chunked = chunked,
							   .has_content_length = has_content_length,
							   .content_length = content_length,
							   .counted_initial_body_bytes = counted_initial_body_bytes,
							   .max_body_size = max_body_sz,
							   .max_buffered_size = max_buf,
							   },
	};
}

template<typename T>
wroot::Task<std::expected<std::string, HttpError>> receive_http1_response_head(
	T &stream,
	std::size_t max_header_bytes,
	TP first_byte_deadline,
	std::string initial = {}) {
	constexpr std::size_t overread_allowance = 4096;
	auto const receive_cap =
		max_header_bytes + std::min(overread_allowance, std::numeric_limits<std::size_t>::max() - max_header_bytes);
	try {
		co_return co_await async_recv_until(stream, "\r\n\r\n", receive_cap, first_byte_deadline, std::move(initial));
	} catch (wroot::CancelledError const &) { throw; } catch (IoError const &e) {
		co_return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::first_byte,
				.os_errno = e.code().value(),
				.message = e.code().value() == ETIMEDOUT ?
							   "timed out waiting for response headers" :
							   std::format("failed to receive response headers: {}", e.what())});
	}
}

wroot::Task<std::vector<client_dns_bridge::Endpoint>> resolve_client_endpoints(
	SocketTaskRing &ring,
	Url const &url,
	HttpClientOptions const &opts,
	std::chrono::milliseconds resolve_timeout,
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel) {
	namespace dns = conflux::net::dns;
	std::vector<client_dns_bridge::Endpoint> endpoints;
	std::string const host{host_without_port_or_ipv6_brackets(url.host)};
	if (!opts.resolver) {
		sockaddr_storage addr{};
		auto &v4 = reinterpret_cast<sockaddr_in &>(addr);
		auto &v6 = reinterpret_cast<sockaddr_in6 &>(addr);
		client_dns_bridge::Endpoint ep{};
		if (::inet_pton(AF_INET, host.c_str(), &v4.sin_addr) == 1) {
			v4.sin_family = AF_INET;
			v4.sin_port = htons(static_cast<std::uint16_t>(url.port));
			ep.family = 4;
			ep.addr_len = sizeof(v4);
		} else if (::inet_pton(AF_INET6, host.c_str(), &v6.sin6_addr) == 1) {
			v6.sin6_family = AF_INET6;
			v6.sin6_port = htons(static_cast<std::uint16_t>(url.port));
			ep.family = 6;
			ep.addr_len = sizeof(v6);
		}
		if (ep.family != 0) {
			memcpy(ep.addr, &addr, ep.addr_len);
			endpoints.push_back(ep);
			co_return endpoints;
		}
	}
	auto default_resolver = []() -> dns::Resolver & {
		static conflux::work::WorkPool pool{
			{.threads = 2, .worker_name_prefix = "http-dns"}
        };
		static dns::Resolver resolver{pool};
		return resolver;
	};
	auto &resolver = opts.resolver ? *static_cast<dns::Resolver *>(opts.resolver) : default_resolver();
	auto const deadline = client_deadline_after(resolve_timeout);
	auto const timeout = deadline == TP::max() ? std::chrono::milliseconds{0} : resolve_timeout;
	bool const native = resolver.backend() == dns::ResolverBackend::native_udp;
	auto task = native ?
					resolver.resolve(ring, host, static_cast<std::uint16_t>(url.port), {.total_timeout = timeout}) :
					resolver.resolve(host, static_cast<std::uint16_t>(url.port), {.total_timeout = timeout});
	try {
		if (native) {
			cancel->set_active(task.control());
		} else {
			while (!task.control().ready()) {
				cancel->throw_if_cancelled();
				if (deadline != TP::max() && std::chrono::steady_clock::now() >= deadline) {
					co_return endpoints;
				}
				co_await cancel->await_child(async_sleep_for(ring, std::chrono::milliseconds{1}));
			}
		}
		auto result = co_await std::move(task);
		cancel->clear_active();
		cancel->throw_if_cancelled();
		endpoints.reserve(result.endpoints.size());
		for (auto const &address: result.endpoints) {
			client_dns_bridge::Endpoint ep{};
			memcpy(ep.addr, &address.addr, std::min(sizeof(ep.addr), sizeof(address.addr)));
			ep.addr_len = static_cast<unsigned>(address.addr_len);
			ep.family = address.family == dns::AddressFamily::v4 ? 4 : 6;
			endpoints.push_back(ep);
		}
	} catch (dns::DnsError const &) {
		cancel->clear_active();
		cancel->throw_if_cancelled();
	} catch (...) {
		cancel->clear_active();
		throw;
	}
	co_return endpoints;
}

wroot::Task<std::expected<TcpStream, HttpError>> connect_client_stream(
	SocketTaskRing &ring,
	std::vector<client_dns_bridge::Endpoint> const &endpoints,
	ConnectOptions copts,
	Url const &url,
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel) {
	TcpStream stream;
	try {
		auto connect_task = staggered_parallel_connect(ring, endpoints, copts);
		cancel->set_active(connect_task.control());
		stream = co_await std::move(connect_task);
		cancel->clear_active();
		cancel->throw_if_cancelled();
	} catch (wroot::CancelledError const &) {
		cancel->clear_active();
		throw;
	} catch (IoError const &e) {
		cancel->clear_active();
		cancel->throw_if_cancelled();
		co_return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::connect,
				.phase = HttpPhase::connect,
				.os_errno = e.code().value(),
				.message = std::format("connect to '{}:{}' failed: {}", url.host, url.port, e.what())});
	} catch (...) {
		cancel->clear_active();
		co_return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::connect,
				.phase = HttpPhase::connect,
				.message = std::format("connect to '{}:{}' failed", url.host, url.port)});
	}
	co_return stream;
}

#if CONFLUX_HAS_TLS
wroot::Task<std::optional<HttpError>> setup_async_client_tls(
	TcpStream &stream,
	std::optional<conflux::net_tls::TcpTlsStream> &tls_stream,
	Url const &url,
	ClientRequest const &req,
	HttpClientOptions const &opts,
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel,
	std::chrono::milliseconds tls_timeout,
	HttpTelemetry &tel) {
	bool const verify = req.verify_peer() && opts.verify_peer;
	auto const sni_sv = req.server_name().empty() ? host_without_port_or_ipv6_brackets(url.host) : req.server_name();
	conflux::net_tls::TlsContext tls_ctx;
	tls_ctx.set_verify_peer(verify);
	if (verify) {
		if (!opts.ca_bundle_path.empty()) {
			if (!SSL_CTX_load_verify_locations(tls_ctx.native_handle(), opts.ca_bundle_path.c_str(), nullptr)) {
				co_return HttpError{.kind = HttpErrorKind::tls, .phase = HttpPhase::tls, .message = tls_error_string()};
			}
		} else {
			tls_ctx.set_default_verify_paths();
		}
	}
	cancel->throw_if_cancelled();
	tls_stream.emplace(tls_ctx, std::move(stream), cancel);
	if (!tls_stream->set_server_name(sni_sv) || (verify && !tls_stream->set_verify_hostname(sni_sv))) {
		co_return HttpError{
			.kind = HttpErrorKind::tls,
			.phase = HttpPhase::tls,
			.message = "TLS SNI/hostname setup failed"};
	}
	auto const t_tls = std::chrono::steady_clock::now();
	TP const tls_dl = client_deadline_after(tls_timeout, t_tls);
	try {
		co_await tls_stream->handshake_connect(tls_dl);
	} catch (wroot::CancelledError const &) { throw; } catch (conflux::net_tls::TlsError const &e) {
		co_return HttpError{.kind = HttpErrorKind::tls, .phase = HttpPhase::tls, .message = tls_error_string(e)};
	} catch (IoError const &e) {
		co_return HttpError{
			.kind = HttpErrorKind::tls,
			.phase = HttpPhase::tls,
			.os_errno = e.code().value(),
			.message = std::format("TLS handshake failed: {}", e.what())};
	}
	if (verify) {
		long const vr = SSL_get_verify_result(tls_stream->native_handle());
		if (vr != X509_V_OK) {
			co_return HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = X509_verify_cert_error_string(vr)};
		}
	}
	tel.tls = std::chrono::steady_clock::now() - t_tls;
	tel.tls_verified = verify;
	tel.negotiated_protocol = "https/1.1";
	if (auto const *cipher = SSL_get_current_cipher(tls_stream->native_handle())) {
		tel.tls_cipher = SSL_CIPHER_get_name(cipher);
		tel.tls_version = SSL_get_version(tls_stream->native_handle());
	}
	co_return std::nullopt;
}
#endif

wroot::Task<std::optional<HttpError>> write_async_client_request(
	TcpStream &stream,
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TcpTlsStream> &tls_stream,
#endif
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel,
	std::chrono::milliseconds between_bytes,
	std::chrono::milliseconds write_timeout,
	std::string_view wire,
	std::string_view body) {
	try {
#if CONFLUX_HAS_TLS
		if (tls_stream) {
			TlsStreamRef tr{*tls_stream, between_bytes, write_timeout};
			co_await write_http1_request(tr, wire, body);
		} else
#endif
		{
			PlainStreamRef pr{stream, cancel, between_bytes, write_timeout};
			co_await write_http1_request(pr, wire, body);
		}
	} catch (wroot::CancelledError const &) { throw; } catch (IoError const &e) {
		co_return HttpError{
			.kind = HttpErrorKind::write,
			.phase = HttpPhase::write,
			.os_errno = e.code().value(),
			.message = "failed to send request"};
	}
	co_return std::nullopt;
}

wroot::Task<std::expected<std::string, HttpError>> receive_async_client_head(
	TcpStream &stream,
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TcpTlsStream> &tls_stream,
#endif
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel,
	std::chrono::milliseconds between_bytes,
	std::chrono::milliseconds write_timeout,
	std::size_t max_hdr,
	TP first_byte_deadline,
	std::string initial = {}) {
#if CONFLUX_HAS_TLS
	if (tls_stream) {
		TlsStreamRef tr{*tls_stream, between_bytes, write_timeout};
		co_return co_await receive_http1_response_head(tr, max_hdr, first_byte_deadline, std::move(initial));
	}
#endif
	PlainStreamRef pr{stream, cancel, between_bytes, write_timeout};
	co_return co_await receive_http1_response_head(pr, max_hdr, first_byte_deadline, std::move(initial));
}

wroot::Task<std::optional<HttpError>> receive_async_client_body(
	TcpStream &stream,
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TcpTlsStream> &tls_stream,
#endif
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel,
	std::chrono::milliseconds between_bytes,
	std::chrono::milliseconds write_timeout,
	ClientResponse &response,
	HttpTelemetry &tel,
	BodyReceiveContext body_ctx,
	TP body_deadline) {
#if CONFLUX_HAS_TLS
	if (tls_stream) {
		TlsStreamRef tr{*tls_stream, between_bytes, write_timeout};
		co_return co_await receive_http1_body(tr, response, tel, body_ctx, body_deadline);
	}
#endif
	PlainStreamRef pr{stream, cancel, between_bytes, write_timeout};
	co_return co_await receive_http1_body(pr, response, tel, body_ctx, body_deadline);
}

wroot::Task<void> close_async_client_stream(
	TcpStream &stream,
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TcpTlsStream> &tls_stream,
#endif
	[[maybe_unused]] std::chrono::milliseconds write_timeout) {
#if CONFLUX_HAS_TLS
	if (tls_stream) {
		try {
			co_await tls_stream->close(write_timeout);
		} catch (...) {
			// NOLINT(bugprone-empty-catch): TLS shutdown is best-effort after the response body has been received.
		}
		co_return;
	}
#endif
	co_await stream.async_close();
}

wroot::Task<ClientResult> do_async_request(
	SocketTaskRing &ring,
	ClientRequest const &req,
	HttpClientOptions const &opts,
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel) {
	auto wire_result = conflux::http::client_wire::build_http1_request_wire(req, opts.default_headers);
	if (!wire_result) {
		co_return std::unexpected(std::move(wire_result).error());
	}
	std::string const wire = std::move(*wire_result);
	auto const &url = req.url();
	auto const timeouts = req.has_timeouts() ? req.timeouts() : opts.default_timeouts;
	HttpTelemetry tel{};
	auto const t0 = std::chrono::steady_clock::now();
	cancel->throw_if_cancelled();
	auto endpoints = co_await resolve_client_endpoints(ring, url, opts, timeouts.resolve, cancel);
	tel.dns = std::chrono::steady_clock::now() - t0;
	cancel->throw_if_cancelled();
	if (endpoints.empty()) {
		co_return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::dns,
				.phase = HttpPhase::resolve,
				.message = std::format("failed to resolve '{}'", url.host)});
	}
	ConnectOptions copts{};
	copts.timeout = timeouts.connect;
	cancel->throw_if_cancelled();
	auto const t1 = std::chrono::steady_clock::now();
	auto connected = co_await connect_client_stream(ring, endpoints, copts, url, cancel);
	if (!connected) {
		co_return std::unexpected(std::move(connected).error());
	}
	auto stream = std::move(*connected);
	cancel->throw_if_cancelled();
	tel.connect = std::chrono::steady_clock::now() - t1;
	sockaddr_storage peer{};
	socklen_t peer_length = sizeof(peer);
	if (::getpeername(stream.raw_fd(), reinterpret_cast<sockaddr *>(&peer), &peer_length) != 0) {
		conflux::utils::eprintln(std::format("HTTP async client peer address failed: errno={}", errno));
	} else {
		bool const ipv4 = peer.ss_family == AF_INET;
		auto const &v4 = reinterpret_cast<sockaddr_in const &>(peer);
		auto const &v6 = reinterpret_cast<sockaddr_in6 const &>(peer);
		auto const *address = ipv4 ? static_cast<void const *>(&v4.sin_addr) : static_cast<void const *>(&v6.sin6_addr);
		auto const port = ntohs(ipv4 ? v4.sin_port : v6.sin6_port);
		std::array<char, INET6_ADDRSTRLEN> text{};
		if (::inet_ntop(peer.ss_family, address, text.data(), text.size()) == nullptr) {
			conflux::utils::eprintln(std::format("HTTP async client peer formatting failed: errno={}", errno));
		} else {
			tel.peer_addr = ipv4 ? std::format("{}:{}", text.data(), port) : std::format("[{}]:{}", text.data(), port);
		}
	}
	bool const is_tls = (url.scheme == "https");
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TcpTlsStream> tls_stream;
	if (is_tls) {
		if (auto tls_error =
				co_await setup_async_client_tls(stream, tls_stream, url, req, opts, cancel, timeouts.tls, tel);
			tls_error) {
			co_return std::unexpected(std::move(*tls_error));
		}
	}
#else
	if (is_tls) {
		co_return std::unexpected(
			HttpError{.kind = HttpErrorKind::tls, .phase = HttpPhase::tls, .message = "TLS not compiled in"});
	}
#endif
	cancel->throw_if_cancelled();
	if (auto write_error = co_await write_async_client_request(
			stream,
#if CONFLUX_HAS_TLS
			tls_stream,
#endif
			cancel,
			timeouts.between_bytes,
			timeouts.write,
			wire,
			req.body());
		write_error) {
		co_return std::unexpected(std::move(*write_error));
	}
	tel.bytes_sent += wire.size() + req.body().size();
	std::size_t const max_hdr = opts.max_header_bytes;
	std::size_t const max_body_sz = opts.max_body_bytes;
	std::size_t const max_buf = opts.max_buffered_bytes;
	auto const t2 = std::chrono::steady_clock::now();
	TP const first_byte_dl = client_deadline_after(timeouts.first_byte, t2);
	cancel->throw_if_cancelled();
	auto received_head = co_await receive_async_client_head(
		stream,
#if CONFLUX_HAS_TLS
		tls_stream,
#endif
		cancel,
		timeouts.between_bytes,
		timeouts.write,
		max_hdr,
		first_byte_dl);
	if (!received_head) {
		co_return std::unexpected(std::move(received_head).error());
	}
	std::string raw = std::move(*received_head);
	std::size_t informational_count = 0;
	for (;;) {
		auto const header_end = raw.find("\r\n\r\n");
		if (header_end == std::string::npos || header_end > max_hdr) {
			break;
		}
		auto parsed_head = client_wire::parse_http1_response_head(
			std::string_view{raw}.substr(0, header_end),
			max_body_sz,
			req.method());
		if (!parsed_head) {
			co_return std::unexpected(std::move(parsed_head).error());
		}
		if (parsed_head->status < 100 || parsed_head->status >= 200 || parsed_head->status == 101) {
			break;
		}
		if (++informational_count > 16) {
			co_return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "too many informational responses"});
		}
		tel.bytes_received += header_end + 4;
		raw.erase(0, header_end + 4);
		auto next_head = co_await receive_async_client_head(
			stream,
#if CONFLUX_HAS_TLS
			tls_stream,
#endif
			cancel,
			timeouts.between_bytes,
			timeouts.write,
			max_hdr,
			first_byte_dl,
			std::move(raw));
		if (!next_head) {
			co_return std::unexpected(std::move(next_head).error());
		}
		raw = std::move(*next_head);
	}
	tel.ttfb = std::chrono::steady_clock::now() - t2;
	tel.bytes_received += raw.size();
	auto parsed_response = parse_http1_response_start(std::move(raw), req.method(), max_hdr, max_body_sz, max_buf);
	if (!parsed_response) {
		co_return std::unexpected(std::move(parsed_response).error());
	}
	auto response = std::move(parsed_response->response);
	auto const t_body = std::chrono::steady_clock::now();
	TP const body_deadline = client_deadline_after(timeouts.between_bytes, t_body);
	if (auto berr = co_await receive_async_client_body(
			stream,
#if CONFLUX_HAS_TLS
			tls_stream,
#endif
			cancel,
			timeouts.between_bytes,
			timeouts.write,
			response,
			tel,
			parsed_response->body_ctx,
			body_deadline);
		berr) {
		co_return std::unexpected(std::move(*berr));
	}
	tel.body = std::chrono::steady_clock::now() - t_body;
	co_await close_async_client_stream(
		stream,
#if CONFLUX_HAS_TLS
		tls_stream,
#endif
		timeouts.write);
	response.telemetry = tel;
	co_return response;
}
wroot::Task<void> run_async_request_driver(
	SocketTaskRing &ring,
	ClientRequest const &req,
	HttpClientOptions const &opts,
	std::shared_ptr<wroot::TaskSource<ClientResult>> src,
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel) {
	try {
		auto effective_opts = opts;
		ClientRequest current = req;
		HttpTelemetry total_tel{};
		for (;;) {
			if (cancel->is_cancelled()) {
				auto _ = src->try_set_cancelled();
				break;
			}
			auto result = co_await do_async_request(ring, current, effective_opts, cancel);
			if (!result) {
				auto _ = src->try_set_value(wroot::Success<ClientResult>{std::move(result)});
				break;
			}
			client_wire::accumulate_telemetry(total_tel, result->telemetry);
			auto next = follow_redirect(current, *result, effective_opts.extra_redirect_sensitive_headers);
			if (!next) {
				auto _ = src->try_set_value(wroot::Success<ClientResult>{std::unexpected(next.error())});
				break;
			}
			if (!next->has_value()) {
				result->telemetry = std::move(total_tel);
				auto _ = src->try_set_value(wroot::Success<ClientResult>{std::move(result)});
				break;
			}
			auto redirected = std::move(**next);
			if (result->head.status == 303) {
				client_wire::strip_redirect_body_headers(effective_opts.default_headers);
			}
			if (!client_wire::same_origin(current.url(), redirected.url())) {
				client_wire::strip_redirect_sensitive_request_headers(
					effective_opts.default_headers,
					effective_opts.extra_redirect_sensitive_headers);
			}
			current = std::move(redirected);
		}
	} catch (wroot::CancelledError const &) { auto _ = src->try_set_cancelled(); } catch (...) {
		auto _ = src->try_set_exception(std::current_exception());
	}
}

} // namespace async_detail
namespace conflux::http {

[[nodiscard]] static conflux::work::root::Task<ClientResult> async_send_with_options(
	SocketTaskRing &ring,
	ClientRequest const &req,
	HttpClientOptions const &options) {
	namespace wroot = conflux::work::root;
	auto [out, src] = wroot::make_shared_task_source<ClientResult>(wroot::SubmitOptions{.enable_cancellation = true});
	auto cancel =
		std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay>{new conflux::net::detail::ActiveTaskCancelRelay()};
	auto _ = src->install_cancel_hook([cancel](wroot::CancelReason) noexcept { cancel->cancel(); });
	auto driver = async_detail::run_async_request_driver(ring, req, options, src, cancel);
	std::move(driver).detach();
	return std::move(out);
}

[[nodiscard]] conflux::work::root::Task<ClientResult> async_send(
	HttpClient const &client,
	SocketTaskRing &ring,
	ClientRequest const &req) {
	return async_send_with_options(ring, req, client.options());
}

[[nodiscard]] conflux::work::root::Task<ClientResult> async_send(
	HttpClient const &client,
	RequestRingRef ring,
	ClientRequest const &req) {
	if (!ring) {
		namespace wroot = conflux::work::root;
		auto [task, source] = wroot::make_task_source<ClientResult>();
		auto _ = source.try_set_value(
			wroot::Success<ClientResult>{std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::connect,
					.message = "async HTTP client request ring is unavailable"})});
		return std::move(task);
	}
	return async_send(client, ring.as<SocketTaskRing>(), req);
}

[[nodiscard]] conflux::work::root::Task<ClientResult> async_send(
	HttpClient const &client,
	conflux::work::UringExecutor &executor,
	ClientRequest const &req) {
	auto options = client.options();
	return executor.async_submit(
		[options = std::move(options), request = ClientRequest{req}](
			conflux::work::UringExecutorContext &ctx) mutable -> conflux::work::root::Task<ClientResult> {
			auto raw = ctx.ring();
			auto *completions = &ctx.completions();
			auto encode = ctx.user_data_encoder();
			auto *lane = &ctx.lane();
			SocketTaskRing *task_ring_ptr = nullptr;
			conflux::socket_io::SocketTaskRingOptions ring_opts{
				.submit_on_ring_owner = [lane, &task_ring_ptr](conflux::socket_io::RingOpFn fn) mutable {
					return lane->enqueue([fn = std::move(fn), task_ring_ptr]() mutable { fn(*task_ring_ptr); });
				}};
			SocketTaskRing task_ring{
				conflux::socket_io::SocketRawRing{raw},
				*completions,
				std::move(encode),
				std::move(ring_opts)};
			task_ring_ptr = &task_ring;
			co_return co_await async_send_with_options(task_ring, request, options);
		});
}

[[nodiscard]] ClientResult async_blocking_send(
	HttpClient const &client,
	ClientRequest const &request,
	AsyncClientRunOptions opts) {
	return async_detail::run_async_blocking_send_owned(client, ClientRequest{request}, opts);
}

[[nodiscard]] ClientResult async_blocking_send(
	HttpClient const &client,
	ClientRequest &&request,
	AsyncClientRunOptions opts) {
	return async_detail::run_async_blocking_send_owned(client, std::move(request), opts);
}

} // namespace conflux::http
