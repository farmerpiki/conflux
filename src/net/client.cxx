module;
#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
	#include <openssl/x509.h>
#endif

export module conflux.net.client;
import std;
import conflux.types;
import conflux.net.http.parse_helpers;
import conflux.net.http.types;
import conflux.net.http.request;
import conflux.net.client_wire;
import conflux.utils;
import conflux.work;
import conflux.dns_bridge;
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
// ─── exported response types ─────────────────────────────────────────────────

export namespace conflux::http {

using conflux::utils::wait_fd;

struct ClientResponseHead {
	int status{502};
	std::string status_text{"Bad Gateway"};
	conflux::http::HttpFields headers = conflux::http::HttpFields(true);
	std::vector<std::string> set_cookies{};
	std::string_view version{"HTTP/1.1"};
};
struct ClientResponse {
	ClientResponseHead head{};
	std::string body{};
	HttpTelemetry telemetry{};

	// Phase 2: json() / json_borrowed() accessors.
};
using ClientResult = std::expected<ClientResponse, HttpError>;
using ClientBodyChunkSink = std::function<bool(std::string_view)>;
struct ClientStreamResponse {
	ClientResponseHead head{};
	HttpTelemetry telemetry{};
};
using ClientStreamResult = std::expected<ClientStreamResponse, HttpError>;
struct HttpClientOptions {
	HttpTimeouts default_timeouts{};
	bool verify_peer{true};
	std::string ca_bundle_path{}; // empty = system default
	std::size_t max_header_bytes{64 * 1024};
	std::size_t max_body_bytes{16 * 1024 * 1024};
	std::size_t max_buffered_bytes{4 * 1024 * 1024};
	bool reuse_connections{true};
	std::size_t max_idle_connections{8};
	std::chrono::milliseconds idle_connection_timeout{30000};
	conflux::http::HttpFields default_headers = conflux::http::HttpFields(true);
	std::vector<std::string> extra_redirect_sensitive_headers{};
	void *resolver{nullptr}; // conflux::net::dns::Resolver*; void* avoids exporting dns types
};

} // namespace conflux::http
// ─── internal transport ───────────────────────────────────────────────────────

namespace client_detail {

using namespace conflux::http;

constexpr std::size_t kClientMaxChunkCount = 100000;
class UniqueSocket {
	int fd_{-1};

public:
	UniqueSocket() noexcept = default;
	explicit UniqueSocket(
		int fd) noexcept
		: fd_{fd} {}
	UniqueSocket(UniqueSocket const &) = delete;
	UniqueSocket &operator =(UniqueSocket const &) = delete;
	UniqueSocket(
		UniqueSocket &&other) noexcept
		: fd_{std::exchange(other.fd_, -1)} {}
	UniqueSocket &operator =(
		UniqueSocket &&other) noexcept {
		if (this != &other) {
			reset(std::exchange(other.fd_, -1));
		}
		return *this;
	}
	~UniqueSocket() noexcept { reset(); }
	void reset(
		int fd = -1) noexcept {
		if (fd_ >= 0) {
			auto const _ = ::close(fd_);
		}
		fd_ = fd;
	}
	[[nodiscard]] int get() const noexcept { return fd_; }
	[[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }
};
struct Connection {
	UniqueSocket fd{};
	bool use_tls{false};
	std::string negotiated_protocol{};
	std::string tls_cipher{};
	std::string tls_version{};
	bool tls_verified{false};
	std::string peer_addr{};
#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TlsContext> tls_ctx;
	std::optional<conflux::net_tls::TlsStream> tls_stream;
#endif
};
// Convert std::chrono::milliseconds to seconds for wait_fd (ceiling, ≥1 if ms>0).
[[nodiscard]] int to_sec(
	std::chrono::milliseconds ms) noexcept {
	if (ms.count() <= 0) {
		return -1; // indefinite
	}
	auto const s = std::chrono::ceil<std::chrono::seconds>(ms).count();
	return static_cast<int>(std::min<long long>(s, INT_MAX));
}
void discard_conn(
	Connection &conn) noexcept {
#if CONFLUX_HAS_TLS
	conn.tls_stream.reset();
	conn.tls_ctx.reset();
#endif
	conn.fd.reset();
}
void close_conn(
	Connection &conn) noexcept {
#if CONFLUX_HAS_TLS
	if (conn.tls_stream) {
		conn.tls_stream->shutdown_safe();
	}
#endif
	discard_conn(conn);
}
struct ConnectionKey {
	std::string scheme;
	std::string host;
	std::string server_name;
	std::uint16_t port{};
	bool verify_peer{};
	[[nodiscard]] bool operator ==(ConnectionKey const &) const noexcept = default;
};
struct IdleConnection {
	ConnectionKey key;
	Connection connection;
	std::chrono::steady_clock::time_point idle_since;
};
[[nodiscard]] bool connection_is_idle(
	Connection const &connection) noexcept {
#if CONFLUX_HAS_TLS
	if (connection.use_tls && SSL_pending(connection.tls_stream->native_handle()) > 0) {
		return false;
	}
#endif
	pollfd pfd{
		.fd = connection.fd.get(),
		.events = static_cast<short>(POLLIN | POLLERR | POLLHUP),
		.revents = 0,
	};
	int const rc = ::poll(&pfd, 1, 0);
	return rc == 0;
}
class BlockingConnectionPool {
	std::mutex mutex_;
	std::vector<IdleConnection> idle_;
	std::size_t max_idle_;
	std::chrono::milliseconds idle_timeout_;

	void remove_expired_locked(
		std::chrono::steady_clock::time_point now) noexcept {
		std::erase_if(idle_, [&](IdleConnection &entry) {
			bool const expired = now - entry.idle_since >= idle_timeout_;
			if (expired) {
				discard_conn(entry.connection);
			}
			return expired;
		});
	}

public:
	BlockingConnectionPool(
		std::size_t max_idle,
		std::chrono::milliseconds idle_timeout)
		: max_idle_{max_idle}
		, idle_timeout_{idle_timeout} {
		idle_.reserve(max_idle_);
	}
	~BlockingConnectionPool() noexcept {
		for (auto &entry: idle_) {
			discard_conn(entry.connection);
		}
	}
	[[nodiscard]] bool enabled() const noexcept { return max_idle_ != 0 && idle_timeout_.count() > 0; }
	[[nodiscard]] std::optional<Connection> take(
		ConnectionKey const &key) noexcept {
		std::scoped_lock lock{mutex_};
		remove_expired_locked(std::chrono::steady_clock::now());
		for (;;) {
			auto found = std::ranges::find(idle_, key, &IdleConnection::key);
			if (found == idle_.end()) {
				return std::nullopt;
			}
			if (!connection_is_idle(found->connection)) {
				discard_conn(found->connection);
				idle_.erase(found);
				continue;
			}
			auto connection = std::move(found->connection);
			idle_.erase(found);
			return connection;
		}
	}
	void put(
		ConnectionKey key,
		Connection connection) noexcept {
		if (!enabled()) {
			close_conn(connection);
			return;
		}
		std::scoped_lock lock{mutex_};
		remove_expired_locked(std::chrono::steady_clock::now());
		if (idle_.size() == max_idle_) {
			auto oldest = std::ranges::min_element(idle_, {}, &IdleConnection::idle_since);
			discard_conn(oldest->connection);
			idle_.erase(oldest);
		}
		idle_.push_back(
			IdleConnection{
				.key = std::move(key),
				.connection = std::move(connection),
				.idle_since = std::chrono::steady_clock::now(),
			});
	}
};
[[nodiscard]] ConnectionKey connection_key(
	ClientRequest const &request,
	HttpClientOptions const &options) {
	auto const &url = request.url();
	return ConnectionKey{
		.scheme = url.scheme,
		.host = url.host,
		.server_name = request.server_name().empty() ? url.host : std::string{request.server_name()},
		.port = url.port,
		.verify_peer = request.verify_peer() && options.verify_peer,
	};
}
[[nodiscard]] bool wait_client_socket_until(
	int fd,
	short events,
	std::chrono::steady_clock::time_point deadline) {
	for (;;) {
		int timeout_ms = -1;
		if (deadline != std::chrono::steady_clock::time_point::max()) {
			auto const remaining = deadline - std::chrono::steady_clock::now();
			if (remaining <= decltype(remaining)::zero()) {
				errno = ETIMEDOUT;
				return false;
			}
			timeout_ms = static_cast<int>(
				std::min<long long>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count(), INT_MAX));
		}
		pollfd descriptor{.fd = fd, .events = events, .revents = 0};
		auto const result = ::poll(&descriptor, 1, timeout_ms);
		if (result < 0 && errno == EINTR) {
			continue;
		}
		if (result == 0) {
			errno = ETIMEDOUT;
			return false;
		}
		if (result < 0 || (descriptor.revents & POLLNVAL) != 0) {
			if (result >= 0) {
				errno = EBADF;
			}
			conflux::utils::eprintln(std::format("HTTP client socket poll failed: fd={}, errno={}", fd, errno));
			return false;
		}
		if ((descriptor.revents & (events | POLLERR | POLLHUP)) != 0) {
			return true;
		}
	}
}
bool connect_with_timeout(
	int fd,
	sockaddr const *addr,
	socklen_t addrlen,
	std::chrono::steady_clock::time_point deadline) {
	if (deadline == std::chrono::steady_clock::time_point::max()) {
		return ::connect(fd, addr, addrlen) == 0;
	}
	int const flags = ::fcntl(fd, F_GETFL, 0);
	if (flags < 0) {
		return false;
	}
	if (::fcntl(fd, F_SETFL, static_cast<int>(static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK))) < 0) {
		return false;
	}
	int const rc = ::connect(fd, addr, addrlen);
	if (rc == 0) {
		return ::fcntl(fd, F_SETFL, flags) == 0;
	}
	if (errno != EINPROGRESS) {
		auto const restore_rc = ::fcntl(fd, F_SETFL, flags);
		if (restore_rc < 0) {
			return false;
		}
		return false;
	}
	bool const ready = wait_client_socket_until(fd, POLLOUT, deadline);
	if (::fcntl(fd, F_SETFL, flags) < 0) {
		return false;
	}
	if (!ready) {
		return false;
	}
	int so_error = 0;
	socklen_t len = sizeof(so_error);
	if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0) {
		return false;
	}
	if (so_error != 0) {
		errno = so_error;
		return false;
	}
	return true;
}

enum class ConnectFailure {
	dns,
	connect,
};
[[nodiscard]] UniqueSocket try_connect_endpoints(
	std::span<client_dns_bridge::Endpoint const> endpoints,
	std::uint16_t port,
	int timeout_sec,
	HttpTelemetry &tel) {
	auto const started = std::chrono::steady_clock::now();
	auto const deadline =
		timeout_sec > 0 ? started + std::chrono::seconds{timeout_sec} : std::chrono::steady_clock::time_point::max();
	auto record_peer = [&](client_dns_bridge::Endpoint const &endpoint) {
		auto const family = endpoint.family == 4 ? AF_INET : AF_INET6;
		char address[INET6_ADDRSTRLEN]{};
		auto const *raw =
			family == AF_INET ?
				static_cast<void const *>(&reinterpret_cast<sockaddr_in const *>(endpoint.addr)->sin_addr) :
				static_cast<void const *>(&reinterpret_cast<sockaddr_in6 const *>(endpoint.addr)->sin6_addr);
		if (::inet_ntop(family, raw, address, sizeof(address)) == nullptr) {
			conflux::utils::eprintln(std::format("HTTP client peer address failed: errno={}", errno));
		} else {
			tel.peer_addr =
				family == AF_INET ? std::format("{}:{}", address, port) : std::format("[{}]:{}", address, port);
		}
		tel.connect = std::chrono::steady_clock::now() - started;
	};
	if (endpoints.size() == 1) {
		auto const &ep = endpoints.front();
		UniqueSocket fd{::socket(ep.family == 4 ? AF_INET : AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP)};
		if (fd
			&& connect_with_timeout(
				fd.get(),
				reinterpret_cast<sockaddr const *>(ep.addr),
				static_cast<socklen_t>(ep.addr_len),
				deadline)) {
			record_peer(ep);
			return fd;
		}
		tel.connect = std::chrono::steady_clock::now() - started;
		return {};
	}
	struct Attempt {
		UniqueSocket fd{};
		std::size_t index{};
	};
	std::vector<std::size_t> order(endpoints.size());
	std::iota(order.begin(), order.end(), std::size_t{0});
	if (order.size() > 2) {
		auto alternate = std::ranges::find_if(order, [&](auto index) {
			return endpoints[index].family != endpoints.front().family;
		});
		if (alternate != order.end()) {
			std::iter_swap(order.begin() + 1, alternate);
		}
	}
	std::vector<Attempt> pending;
	std::vector<pollfd> descriptors;
	pending.reserve(endpoints.size());
	descriptors.reserve(endpoints.size());
	std::size_t next{};
	int last_error = ECONNREFUSED;
	auto next_start = started;
	constexpr auto delay = std::chrono::milliseconds{250};
	auto connected = [&](Attempt &attempt) -> UniqueSocket {
		int const flags = ::fcntl(attempt.fd.get(), F_GETFL, 0);
		if (flags < 0 || ::fcntl(attempt.fd.get(), F_SETFL, flags & ~O_NONBLOCK) < 0) {
			last_error = errno;
			return {};
		}
		record_peer(endpoints[attempt.index]);
		return std::move(attempt.fd);
	};
	for (;;) {
		auto const now = std::chrono::steady_clock::now();
		if (now >= deadline) {
			last_error = ETIMEDOUT;
			break;
		}
		if (next < order.size() && (pending.empty() || now >= next_start)) {
			auto const index = order[next++];
			auto const &ep = endpoints[index];
			Attempt attempt{
				.fd = UniqueSocket{::socket(
					ep.family == 4 ? AF_INET : AF_INET6,
					SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
					IPPROTO_TCP)},
				.index = index};
			if (!attempt.fd) {
				last_error = errno;
				continue;
			}
			int const result = ::connect(
				attempt.fd.get(),
				reinterpret_cast<sockaddr const *>(ep.addr),
				static_cast<socklen_t>(ep.addr_len));
			if (result == 0) {
				if (auto fd = connected(attempt)) {
					return fd;
				}
				continue;
			}
			if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
				last_error = errno;
				continue;
			}
			pending.push_back(std::move(attempt));
			next_start = std::chrono::steady_clock::now() + delay;
		}
		if (pending.empty()) {
			if (next == order.size()) {
				break;
			}
			continue;
		}
		descriptors.clear();
		for (auto const &attempt: pending) {
			descriptors.push_back(pollfd{.fd = attempt.fd.get(), .events = POLLOUT, .revents = 0});
		}
		auto const wake = next < order.size() ? std::min(deadline, next_start) : deadline;
		int const wait_ms =
			wake == std::chrono::steady_clock::time_point::max() ?
				-1 :
				static_cast<int>(std::clamp<long long>(
					std::chrono::ceil<std::chrono::milliseconds>(wake - std::chrono::steady_clock::now()).count(),
					0,
					INT_MAX));
		int const result = ::poll(descriptors.data(), descriptors.size(), wait_ms);
		if (result < 0) {
			if (errno == EINTR) {
				continue;
			}
			last_error = errno;
			conflux::utils::eprintln(std::format("HTTP client connect poll failed: errno={}", errno));
			break;
		}
		for (auto index = pending.size(); index > 0; --index) {
			auto const i = index - 1;
			if (descriptors[i].revents == 0) {
				continue;
			}
			int error{};
			socklen_t length = sizeof(error);
			if ((descriptors[i].revents & POLLNVAL) != 0) {
				error = EBADF;
			} else if (::getsockopt(pending[i].fd.get(), SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
				error = errno;
			}
			if (error == 0) {
				if (auto fd = connected(pending[i])) {
					return fd;
				}
			} else {
				last_error = error;
			}
			pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
		}
	}
	tel.connect = std::chrono::steady_clock::now() - started;
	errno = last_error;
	return {};
}

struct EndpointCollector {
	std::vector<client_dns_bridge::Endpoint> endpoints;
};
bool collect_endpoint(
	void *ctx,
	client_dns_bridge::Endpoint const &endpoint) noexcept {
	try {
		static_cast<EndpointCollector *>(ctx)->endpoints.push_back(endpoint);
		return true;
	} catch (...) { return false; }
}
[[nodiscard]] UniqueSocket resolve_and_connect(
	std::string_view host,
	std::uint16_t port,
	int timeout_sec,
	std::chrono::milliseconds resolve_timeout,
	HttpTelemetry &tel,
	ConnectFailure &failure,
	std::string &failure_message,
	int &failure_errno,
	void *resolver_ptr = nullptr) {
	if (resolver_ptr) {
		EndpointCollector collector;
		std::array<char, 256> error_buf{};
		auto const t0 = std::chrono::steady_clock::now();
		bool const resolved = client_dns_bridge::resolve(
			resolver_ptr,
			host.data(),
			host.size(),
			port,
			resolve_timeout.count(),
			&collector,
			collect_endpoint,
			error_buf.data(),
			error_buf.size());
		tel.dns = std::chrono::steady_clock::now() - t0;
		if (!resolved) {
			failure = ConnectFailure::dns;
			failure_errno = 0;
			failure_message = std::format("DNS resolution failed for '{}': {}", host, error_buf.data());
			return {};
		}
		auto fd = try_connect_endpoints(collector.endpoints, port, timeout_sec, tel);
		if (!fd) {
			failure = ConnectFailure::connect;
			failure_errno = errno;
			failure_message = std::format("failed to connect to '{}:{}'", host, port);
		}
		return fd;
	}
	std::string const host_str{host};
	std::string const port_str = std::to_string(port);
	addrinfo hints{};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	hints.ai_flags = host.find(':') != std::string_view::npos ? AI_NUMERICHOST : AI_ADDRCONFIG;
	auto const t0 = std::chrono::steady_clock::now();
	addrinfo *res_raw = nullptr;
	int const gai_err = ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &res_raw);
	tel.dns = std::chrono::steady_clock::now() - t0;
	if (gai_err != 0) {
		failure = ConnectFailure::dns;
		failure_errno = 0;
		failure_message = std::format("DNS resolution failed for '{}': {}", host, ::gai_strerror(gai_err));
		return {};
	}
	struct AddrInfoDeleter {
		void operator ()(
			addrinfo *p) const noexcept {
			::freeaddrinfo(p);
		}
	};
	std::unique_ptr<addrinfo, AddrInfoDeleter> const res{res_raw};

	std::array<client_dns_bridge::Endpoint, 1> first{};
	std::vector<client_dns_bridge::Endpoint> multiple;
	bool have_first{};
	for (auto const *ai = res.get(); ai != nullptr; ai = ai->ai_next) {
		if ((ai->ai_family != AF_INET && ai->ai_family != AF_INET6)
			|| ai->ai_addrlen > sizeof(client_dns_bridge::Endpoint{}.addr)) {
			continue;
		}
		client_dns_bridge::Endpoint endpoint{};
		std::memcpy(endpoint.addr, ai->ai_addr, ai->ai_addrlen);
		endpoint.addr_len = ai->ai_addrlen;
		endpoint.family = ai->ai_family == AF_INET ? 4 : 6;
		if (!have_first) {
			first[0] = endpoint;
			have_first = true;
		} else {
			if (multiple.empty()) {
				multiple.push_back(first[0]);
			}
			multiple.push_back(endpoint);
		}
	}
	auto const endpoints = multiple.empty() ?
							   std::span<client_dns_bridge::Endpoint const>{first}.first(have_first ? 1U : 0U) :
							   std::span<client_dns_bridge::Endpoint const>{multiple};
	auto fd = try_connect_endpoints(endpoints, port, timeout_sec, tel);
	if (!fd) {
		failure = ConnectFailure::connect;
		failure_errno = errno;
		failure_message = std::format("failed to connect to '{}:{}'", host, port);
	}
	return fd;
}
bool send_all_plain_iov(
	int fd,
	std::string_view first,
	std::string_view second,
	int timeout_sec) {
	std::array<iovec, 2> iov{
		iovec{ .iov_base = const_cast<char *>(first.data()),  .iov_len = first.size()},
		iovec{.iov_base = const_cast<char *>(second.data()), .iov_len = second.size()}
    };
	if (first.empty() && second.empty()) {
		return true;
	}
	int iovcnt = second.empty() ? 1 : 2;
	auto const deadline = timeout_sec > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec} :
											std::chrono::steady_clock::time_point::max();
	while (iovcnt > 0) {
		if (!wait_client_socket_until(fd, POLLOUT, deadline)) {
			return false;
		}
		msghdr msg{};
		msg.msg_iov = iov.data();
		msg.msg_iovlen = static_cast<std::size_t>(iovcnt);
		auto n = ::sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
			continue;
		}
		if (n <= 0) {
			return false;
		}
		while (n > 0 && iovcnt > 0) {
			if (static_cast<std::size_t>(n) >= iov[0].iov_len) {
				n -= static_cast<ssize_t>(iov[0].iov_len);
				iov[0] = iov[1];
				--iovcnt;
				continue;
			}
			iov[0].iov_base = static_cast<char *>(iov[0].iov_base) + n;
			iov[0].iov_len -= static_cast<std::size_t>(n);
			n = 0;
		}
	}
	return true;
}

bool send_blocking_http1_request_bytes(
	Connection &conn,
	std::string_view wire,
	std::string_view body,
	int write_timeout_sec) {
#if CONFLUX_HAS_TLS
	if (conn.use_tls) {
		auto const deadline = write_timeout_sec > 0 ?
								  std::chrono::steady_clock::now() + std::chrono::seconds{write_timeout_sec} :
								  std::chrono::steady_clock::time_point::max();
		if (!conn.tls_stream->write_all(wire, deadline)) {
			return false;
		}
		return body.empty() || conn.tls_stream->write_all(body, deadline);
	}
#endif
	return send_all_plain_iov(conn.fd.get(), wire, body, write_timeout_sec);
}
enum class RecvSomeStatus : std::uint8_t {
	data,
	timeout,
	eof,
	error,
};
RecvSomeStatus recv_some_status(
	Connection &conn,
	std::string &out,
	std::chrono::steady_clock::time_point deadline,
	std::size_t max_bytes = 4096) {
#if CONFLUX_HAS_TLS
	if (conn.use_tls) {
		switch (conn.tls_stream->read_some_status(out, deadline, max_bytes)) {
		case conflux::net_tls::TlsReadStatus::data   : return RecvSomeStatus::data;
		case conflux::net_tls::TlsReadStatus::eof    : return RecvSomeStatus::eof;
		case conflux::net_tls::TlsReadStatus::timeout: return RecvSomeStatus::timeout;
		case conflux::net_tls::TlsReadStatus::error  : return RecvSomeStatus::error;
		}
	}
#endif
	std::array<char, 4096> tmp{};
	errno = 0;
	if (!wait_client_socket_until(conn.fd.get(), POLLIN, deadline)) {
		return errno == ETIMEDOUT ? RecvSomeStatus::timeout : RecvSomeStatus::error;
	}
	auto const n = ::recv(conn.fd.get(), tmp.data(), std::min(tmp.size(), max_bytes), 0);
	if (n == 0) {
		return RecvSomeStatus::eof;
	}
	if (n < 0) {
		return RecvSomeStatus::error;
	}
	out.append(tmp.data(), static_cast<std::size_t>(n));
	return RecvSomeStatus::data;
}
RecvSomeStatus recv_some_status(
	Connection &conn,
	std::string &out,
	int timeout_sec,
	std::size_t max_bytes = 4096) {
	auto const deadline = timeout_sec > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec} :
											std::chrono::steady_clock::time_point::max();
	return recv_some_status(conn, out, deadline, max_bytes);
}

struct RecvUntilResult {
	std::string bytes{};
	bool timed_out{false};
};
// Receive until delimiter or std::max bytes. Returns accumulated bytes (may contain
// data past the delimiter if overread from the socket).
RecvUntilResult recv_until(
	Connection &conn,
	std::string_view delim,
	std::chrono::steady_clock::time_point deadline,
	std::size_t max_size,
	std::string initial = {}) {
	RecvUntilResult result;
	result.bytes = std::move(initial);
	result.bytes.reserve(std::max(result.bytes.size(), std::min<std::size_t>(4096, max_size)));
	if (result.bytes.find(delim) != std::string::npos) {
		return result;
	}
	std::size_t search_from = 0;
	while (result.bytes.size() < max_size) {
		bool closed = false;
		auto const previous_size = result.bytes.size();
		switch (recv_some_status(conn, result.bytes, deadline)) {
		case RecvSomeStatus::data   : break;
		case RecvSomeStatus::timeout: result.timed_out = true; return result;
		case RecvSomeStatus::eof    :
		case RecvSomeStatus::error  : closed = true; break;
		}
		search_from = previous_size > delim.size() ? previous_size - delim.size() + 1 : 0;
		if (result.bytes.find(delim, search_from) != std::string::npos) {
			break;
		}
		if (closed) {
			break;
		}
	}
	return result;
}
RecvSomeStatus recv_exact(
	Connection &conn,
	std::string &out,
	int timeout_sec,
	std::size_t target,
	std::size_t cap) {
	while (out.size() < target) {
		if (out.size() >= cap) {
			return RecvSomeStatus::error;
		}
		auto const status = recv_some_status(conn, out, timeout_sec, std::min(target - out.size(), cap - out.size()));
		if (status != RecvSomeStatus::data) {
			return status;
		}
	}
	return RecvSomeStatus::data;
}
[[nodiscard]] std::expected<void, HttpError> recv_to_eof(
	Connection &conn,
	std::string &out,
	int timeout_sec,
	std::size_t cap) {
	for (;;) {
		if (out.size() > cap) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::body_too_large,
					.phase = HttpPhase::between_bytes,
					.message = std::format("EOF-delimited body exceeds limit {}", cap)});
		}
		auto const status = recv_some_status(conn, out, timeout_sec);
		if (status == RecvSomeStatus::eof) {
			return {};
		}
		if (status != RecvSomeStatus::data) {
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = errno,
					.message = "failed to receive EOF-delimited body"});
		}
	}
}

RecvSomeStatus recv_chunked(
	Connection &conn,
	std::string &encoded,
	std::string &decoded,
	int timeout_sec,
	std::size_t cap,
	std::size_t buf_cap,
	bool &too_large,
	std::uint64_t &bytes_received,
	bool &reusable) {
	too_large = false;
	decoded.clear();
	decoded.reserve(std::min(encoded.size(), cap));
	conflux::http::ChunkedDecodeState chunked;
	for (;;) {
		auto const rc = conflux::http::decode_chunked_incremental(encoded, 0, cap, kClientMaxChunkCount, chunked);
		if (rc > 0) {
			reusable = reusable && encoded.size() == chunked.pos;
			decoded = std::move(chunked.body);
			return RecvSomeStatus::data;
		}
		if (rc == -1) {
			return RecvSomeStatus::error;
		}
		if (rc == -2 || chunked.body.size() > cap || encoded.size() - chunked.pos > buf_cap) {
			too_large = true;
			return RecvSomeStatus::error;
		}
		if (chunked.pos > 0) {
			encoded.erase(0, chunked.pos);
			chunked.body_start = 0;
			chunked.pos = 0;
		}
		auto const before = encoded.size();
		auto const status = recv_some_status(conn, encoded, timeout_sec);
		if (status != RecvSomeStatus::data) {
			return status;
		}
		bytes_received += encoded.size() - before;
	}
}
[[nodiscard]] std::expected<void, HttpError> emit_body_chunk(
	ClientBodyChunkSink const &sink,
	std::string_view chunk) {
	if (chunk.empty()) {
		return {};
	}
	if (!sink) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::between_bytes,
				.message = "response body sink is empty"});
	}
	if (!sink(chunk)) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::read,
				.phase = HttpPhase::between_bytes,
				.message = "response body sink rejected chunk"});
	}
	return {};
}
[[nodiscard]] std::expected<void, HttpError> stream_chunked_body(
	Connection &conn,
	std::string &encoded,
	ClientBodyChunkSink const &sink,
	int timeout_sec,
	std::size_t cap,
	std::size_t buf_cap,
	std::uint64_t &bytes_received,
	bool &reusable) {
	conflux::http::ChunkedDecodeState chunked;
	for (;;) {
		auto const rc = conflux::http::decode_chunked_incremental(encoded, 0, cap, kClientMaxChunkCount, chunked);
		if (!chunked.body.empty()) {
			if (auto emitted = emit_body_chunk(sink, chunked.body); !emitted) {
				return emitted;
			}
			chunked.body.clear();
		}
		if (rc > 0) {
			reusable = reusable && encoded.size() == chunked.pos;
			return {};
		}
		if (rc == -1) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.message = "failed to receive chunked body"});
		}
		if (rc == -2 || chunked.body.size() > cap || encoded.size() - chunked.pos > buf_cap) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::body_too_large,
					.phase = HttpPhase::between_bytes,
					.message = std::format("chunked body exceeds limit {}", cap)});
		}
		if (chunked.pos > 0) {
			encoded.erase(0, chunked.pos);
			chunked.body_start = 0;
			chunked.pos = 0;
		}
		auto const before = encoded.size();
		if (auto const status = recv_some_status(conn, encoded, timeout_sec); status != RecvSomeStatus::data) {
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = errno,
					.message = "failed to receive chunked body"});
		}
		bytes_received += encoded.size() - before;
	}
}
[[nodiscard]] std::expected<void, HttpError> stream_content_length_body(
	Connection &conn,
	std::string_view initial_body,
	ClientBodyChunkSink const &sink,
	int timeout_sec,
	std::size_t content_length,
	std::size_t max_body,
	std::uint64_t &bytes_received) {
	std::size_t delivered = 0;
	if (content_length > max_body) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::body_too_large,
				.phase = HttpPhase::between_bytes,
				.message = std::format("body exceeds limit {}", max_body)});
	}
	if (!initial_body.empty()) {
		if (auto emitted = emit_body_chunk(sink, initial_body); !emitted) {
			return emitted;
		}
		delivered = initial_body.size();
	}
	std::string buffer;
	while (delivered < content_length) {
		buffer.clear();
		if (auto const status = recv_some_status(conn, buffer, timeout_sec, content_length - delivered);
			status != RecvSomeStatus::data) {
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = errno,
					.message = "failed to receive body"});
		}
		auto const need = content_length - delivered;
		auto const take = std::min(buffer.size(), need);
		if (delivered + take > max_body) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::body_too_large,
					.phase = HttpPhase::between_bytes,
					.message = std::format("body exceeds limit {}", max_body)});
		}
		if (auto emitted = emit_body_chunk(sink, std::string_view{buffer}.substr(0, take)); !emitted) {
			return emitted;
		}
		delivered += take;
		bytes_received += take;
	}
	return {};
}
[[nodiscard]] std::expected<void, HttpError> stream_eof_body(
	Connection &conn,
	std::string_view initial_body,
	ClientBodyChunkSink const &sink,
	int timeout_sec,
	std::size_t max_body,
	std::uint64_t &bytes_received) {
	if (!initial_body.empty()) {
		if (initial_body.size() > max_body) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::body_too_large,
					.phase = HttpPhase::between_bytes,
					.message = std::format("EOF-delimited body exceeds limit {}", max_body)});
		}
		if (auto emitted = emit_body_chunk(sink, initial_body); !emitted) {
			return emitted;
		}
	}
	std::string buffer;
	std::size_t delivered = initial_body.size();
	for (;;) {
		auto const status = recv_some_status(conn, buffer, timeout_sec);
		if (status == RecvSomeStatus::eof) {
			return {};
		}
		if (status != RecvSomeStatus::data) {
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = errno,
					.message = "failed to receive EOF-delimited body"});
		}
		auto const chunk = std::string_view{buffer};
		delivered += chunk.size();
		if (delivered > max_body) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::body_too_large,
					.phase = HttpPhase::between_bytes,
					.message = std::format("EOF-delimited body exceeds limit {}", max_body)});
		}
		if (auto emitted = emit_body_chunk(sink, chunk); !emitted) {
			return emitted;
		}
		bytes_received += chunk.size();
		buffer.clear();
	}
}
[[nodiscard]] std::expected<std::optional<ClientRequest>, HttpError> follow_redirect(
	ClientRequest const &req,
	ClientResponse const &resp,
	std::span<std::string const> extra_sensitive_headers) {
	return client_wire::follow_redirect_request(req, resp.head.status, resp.head.headers, extra_sensitive_headers);
}

[[nodiscard]] std::optional<HttpError> send_blocking_http1_request(
	Connection &conn,
	ClientRequest const &req,
	std::string_view wire,
	int write_timeout_sec,
	HttpTelemetry &tel) {
	auto const body = std::string_view{req.body()};
	if (!send_blocking_http1_request_bytes(conn, wire, body, write_timeout_sec)) {
		return HttpError{
			.kind = HttpErrorKind::write,
			.phase = HttpPhase::write,
			.os_errno = errno,
			.message = body.empty() ? "failed to send request headers" : "failed to send request"};
	}
	tel.bytes_sent += wire.size() + body.size();
	return std::nullopt;
}

[[nodiscard]] HttpError make_blocking_connect_error(
	std::string_view host,
	std::uint16_t port,
	ConnectFailure failure,
	std::string const &failure_message,
	int failure_errno) {
	bool const is_dns = failure == ConnectFailure::dns;
	return HttpError{
		.kind = is_dns ? HttpErrorKind::dns : HttpErrorKind::connect,
		.phase = is_dns ? HttpPhase::resolve : HttpPhase::connect,
		.os_errno = failure_errno,
		.message = failure_message.empty() ?
					   std::format("failed to {} '{}:{}'", is_dns ? "resolve" : "connect", host, port) :
					   failure_message,
	};
}

#if CONFLUX_HAS_TLS
struct BlockingTlsSetup {
	std::optional<conflux::net_tls::TlsContext> ctx;
	std::optional<conflux::net_tls::TlsStream> stream;
};

[[nodiscard]] std::expected<void, HttpError> configure_blocking_tls_verification(
	conflux::net_tls::TlsContext &tls_ctx,
	bool verify,
	HttpClientOptions const &opts) {
	tls_ctx.set_verify_peer(verify);
	if (!verify) {
		return {};
	}
	if (!opts.ca_bundle_path.empty()) {
		if (SSL_CTX_load_verify_locations(tls_ctx.native_handle(), opts.ca_bundle_path.c_str(), nullptr) != 1) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::tls,
					.phase = HttpPhase::tls,
					.message = "TLS CA bundle load failed",
				});
		}
		return {};
	}
	if (!tls_ctx.set_default_verify_paths()) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = "TLS default verify paths load failed",
			});
	}
	return {};
}

[[nodiscard]] std::expected<void, HttpError> configure_blocking_tls_stream(
	conflux::net_tls::TlsStream &tls_stream,
	std::string_view server_name,
	bool verify) {
	if (!tls_stream.set_server_name(server_name)) {
		tls_stream.shutdown_safe();
		return std::unexpected(
			HttpError{.kind = HttpErrorKind::tls, .phase = HttpPhase::tls, .message = "SNI setup failed"});
	}
	if (verify && !tls_stream.set_verify_hostname(server_name)) {
		tls_stream.shutdown_safe();
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = "hostname verification setup failed"});
	}
	return {};
}

[[nodiscard]] std::expected<void, HttpError> perform_blocking_tls_handshake(
	conflux::net_tls::TlsStream &tls_stream,
	bool verify,
	int tls_timeout_sec,
	HttpTelemetry &tel) {
	auto t_tls = std::chrono::steady_clock::now();
	if (tls_stream.handshake_connect(tls_timeout_sec)) {
		tel.tls = std::chrono::steady_clock::now() - t_tls;
		tel.tls_verified = verify;
		tel.negotiated_protocol = "https/1.1";
		if (auto const *ssl = tls_stream.native_handle(); ssl != nullptr) {
			if (auto const *cipher = SSL_get_current_cipher(ssl)) {
				tel.tls_cipher = SSL_CIPHER_get_name(cipher);
				tel.tls_version = SSL_get_version(ssl);
			}
		}
		return {};
	}
	long const vr = SSL_get_verify_result(tls_stream.native_handle());
	int const alert = ERR_GET_REASON(ERR_get_error());
	std::string verify_reason;
	if (verify && vr != X509_V_OK) {
		if (auto const *s = X509_verify_cert_error_string(vr); s != nullptr) {
			verify_reason = s;
		}
	}
	tls_stream.shutdown_safe();
	return std::unexpected(
		HttpError{
			.kind = HttpErrorKind::tls,
			.phase = HttpPhase::tls,
			.tls_alert = alert,
			.verify_reason = std::move(verify_reason),
			.message = "TLS handshake failed",
		});
}

[[nodiscard]] std::expected<BlockingTlsSetup, HttpError> setup_blocking_tls(
	int fd,
	ClientRequest const &req,
	HttpClientOptions const &opts,
	HttpTimeouts const &timeouts,
	std::string_view url_host,
	HttpTelemetry &tel) {
	bool const verify = req.verify_peer() && opts.verify_peer;
	auto const server_name =
		req.server_name().empty() ? host_without_port_or_ipv6_brackets(url_host) : req.server_name();

	BlockingTlsSetup setup;
	try {
		setup.ctx.emplace();
	} catch (conflux::net_tls::TlsError const &e) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = e.what(),
			});
	}
	if (auto verified = configure_blocking_tls_verification(*setup.ctx, verify, opts); !verified) {
		return std::unexpected(std::move(verified).error());
	}

	try {
		setup.stream.emplace(*setup.ctx, fd);
	} catch (conflux::net_tls::TlsError const &e) {
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = e.what(),
			});
	}
	if (auto configured = configure_blocking_tls_stream(*setup.stream, server_name, verify); !configured) {
		return std::unexpected(std::move(configured).error());
	}
	if (auto handshake = perform_blocking_tls_handshake(*setup.stream, verify, to_sec(timeouts.tls), tel); !handshake) {
		return std::unexpected(std::move(handshake).error());
	}
	return setup;
}
#endif

[[nodiscard]] std::expected<Connection, HttpError> open_blocking_connection(
	ClientRequest const &req,
	HttpClientOptions const &opts,
	HttpTimeouts const &timeouts,
	HttpTelemetry &tel) {
	auto const &url = req.url();
	bool const use_tls = (url.scheme == "https");
	int const connect_sec = to_sec(timeouts.connect);
	ConnectFailure conn_fail{};
	std::string conn_fail_message{};
	int conn_fail_errno{0};
	auto fd = resolve_and_connect(
		host_without_port_or_ipv6_brackets(url.host),
		url.port,
		connect_sec,
		timeouts.resolve,
		tel,
		conn_fail,
		conn_fail_message,
		conn_fail_errno,
		opts.resolver);
	if (!fd) {
		return std::unexpected(
			make_blocking_connect_error(url.host, url.port, conn_fail, conn_fail_message, conn_fail_errno));
	}

#if CONFLUX_HAS_TLS
	std::optional<conflux::net_tls::TlsContext> tls_ctx;
	std::optional<conflux::net_tls::TlsStream> tls_stream;
#endif

	if (use_tls) {
#if CONFLUX_HAS_TLS
		auto tls_setup = setup_blocking_tls(fd.get(), req, opts, timeouts, url.host, tel);
		if (!tls_setup) {
			return std::unexpected(std::move(tls_setup).error());
		}
		tls_ctx = std::move(tls_setup->ctx);
		tls_stream = std::move(tls_setup->stream);
#else
		return std::unexpected(
			HttpError{
				.kind = HttpErrorKind::tls,
				.phase = HttpPhase::tls,
				.message = "TLS not available (built without TLS)"});
#endif
	}

	Connection conn;
	conn.fd = std::move(fd);
	conn.negotiated_protocol = tel.negotiated_protocol;
	conn.tls_cipher = tel.tls_cipher;
	conn.tls_version = tel.tls_version;
	conn.tls_verified = tel.tls_verified;
	conn.peer_addr = tel.peer_addr;
#if CONFLUX_HAS_TLS
	conn.use_tls = use_tls;
	conn.tls_ctx = std::move(tls_ctx);
	conn.tls_stream = std::move(tls_stream);
#endif
	return conn;
}

struct BlockingResponseHeadRead {
	std::string raw;
	std::size_t header_end{};
	client_wire::ParsedResponseHead parsed;
};

struct BlockingConnectionLease {
	ConnectionKey key;
	Connection connection;
};

[[nodiscard]] std::expected<BlockingConnectionLease, HttpError> acquire_blocking_connection(
	ClientRequest const &request,
	HttpClientOptions const &options,
	HttpTimeouts const &timeouts,
	HttpTelemetry &telemetry,
	BlockingConnectionPool *pool) {
	auto key = connection_key(request, options);
	if (pool != nullptr && pool->enabled()) {
		auto const started = std::chrono::steady_clock::now();
		auto reused = pool->take(key);
		telemetry.pool_wait = std::chrono::steady_clock::now() - started;
		if (reused) {
			telemetry.reused_connection = true;
			telemetry.negotiated_protocol = reused->negotiated_protocol;
			telemetry.tls_cipher = reused->tls_cipher;
			telemetry.tls_version = reused->tls_version;
			telemetry.tls_verified = reused->tls_verified;
			telemetry.peer_addr = reused->peer_addr;
			return BlockingConnectionLease{
				.key = std::move(key),
				.connection = std::move(*reused),
			};
		}
	}
	auto opened = open_blocking_connection(request, options, timeouts, telemetry);
	if (!opened) {
		return std::unexpected(std::move(opened).error());
	}
	return BlockingConnectionLease{
		.key = std::move(key),
		.connection = std::move(*opened),
	};
}

[[nodiscard]] bool response_has_no_body(
	ClientRequest const &request,
	client_wire::ParsedResponseHead const &response) noexcept {
	return request.method() == "HEAD"
		|| (response.status >= 100 && response.status < 200)
		|| response.status == 204
		|| response.status == 304;
}

[[nodiscard]] bool response_allows_reuse(
	ClientRequest const &request,
	client_wire::ParsedResponseHead const &response) noexcept {
	bool const persistent = !response.connection_close && (response.http_1_1 || response.connection_keep_alive);
	bool const delimited = response_has_no_body(request, response) || response.chunked || response.has_content_length;
	bool const final_response = response.status < 100 || response.status >= 200;
	return persistent && delimited && final_response;
}

void settle_blocking_connection(
	BlockingConnectionLease &lease,
	BlockingConnectionPool *pool,
	bool reusable) noexcept {
	if (pool != nullptr && reusable) {
		pool->put(std::move(lease.key), std::move(lease.connection));
		return;
	}
	close_conn(lease.connection);
}

[[nodiscard]] std::expected<BlockingResponseHeadRead, HttpError> receive_blocking_http1_response_head(
	Connection &conn,
	std::chrono::milliseconds first_byte_timeout,
	std::size_t max_header_bytes,
	std::size_t max_body_bytes,
	HttpTelemetry &tel,
	std::string_view method) {
	auto const t_ttfb = std::chrono::steady_clock::now();
	auto const maximum =
		std::chrono::floor<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - t_ttfb);
	auto const deadline = first_byte_timeout.count() <= 0 || first_byte_timeout >= maximum ?
							  std::chrono::steady_clock::time_point::max() :
							  t_ttfb + first_byte_timeout;
	constexpr std::size_t overread_allowance = 4096;
	auto const receive_cap =
		max_header_bytes + std::min(overread_allowance, std::numeric_limits<std::size_t>::max() - max_header_bytes);
	auto received_head = recv_until(conn, "\r\n\r\n", deadline, receive_cap);
	std::size_t informational_count = 0;
	for (;;) {
		auto raw = std::move(received_head.bytes);
		auto const header_end = raw.find("\r\n\r\n");
		if (header_end == std::string::npos) {
			if (received_head.timed_out) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::timeout,
						.phase = HttpPhase::first_byte,
						.message = "timed out waiting for response headers"});
			}
			if (raw.size() >= max_header_bytes) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::header_too_large,
						.phase = HttpPhase::first_byte,
						.message = std::format("response headers exceed {} bytes", max_header_bytes)});
			}
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "response headers missing CRLFCRLF"});
		}
		if (header_end > max_header_bytes) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::header_too_large,
					.phase = HttpPhase::first_byte,
					.message = std::format("response headers exceed {} bytes", max_header_bytes)});
		}
		tel.ttfb = std::chrono::steady_clock::now() - t_ttfb;
		auto const headers_str = std::string_view{raw}.substr(0, header_end);
		auto parsed_head = client_wire::parse_http1_response_head(headers_str, max_body_bytes, method);
		if (!parsed_head) {
			return std::unexpected(std::move(parsed_head).error());
		}
		if (parsed_head->status < 100 || parsed_head->status >= 200 || parsed_head->status == 101) {
			return BlockingResponseHeadRead{
				.raw = std::move(raw),
				.header_end = header_end,
				.parsed = std::move(*parsed_head),
			};
		}
		if (++informational_count > 16) {
			return std::unexpected(
				HttpError{
					.kind = HttpErrorKind::protocol,
					.phase = HttpPhase::first_byte,
					.message = "too many informational responses"});
		}
		tel.bytes_received += header_end + 4;
		raw.erase(0, header_end + 4);
		received_head = recv_until(conn, "\r\n\r\n", deadline, receive_cap, std::move(raw));
	}
}

struct BlockingRequestStart {
	BlockingConnectionLease lease;
	BlockingResponseHeadRead response_head;
	HttpTelemetry telemetry;
	int between_bytes_timeout_sec{};
	std::size_t max_body_bytes{};
	std::size_t max_buffered_bytes{};
};

[[nodiscard]] std::expected<BlockingRequestStart, HttpError> start_blocking_http1_request(
	ClientRequest const &request,
	HttpClientOptions const &options,
	BlockingConnectionPool *pool) {
	bool const keep_alive = pool != nullptr && pool->enabled();
	auto wire_result = client_wire::build_http1_request_wire(request, options.default_headers, keep_alive);
	if (!wire_result) {
		return std::unexpected(std::move(wire_result).error());
	}
	auto const timeouts = request.has_timeouts() ? request.timeouts() : options.default_timeouts;
	HttpTelemetry telemetry{};
	auto acquired = acquire_blocking_connection(request, options, timeouts, telemetry, pool);
	if (!acquired) {
		return std::unexpected(std::move(acquired).error());
	}
	auto lease = std::move(*acquired);
	if (auto write_error =
			send_blocking_http1_request(lease.connection, request, *wire_result, to_sec(timeouts.write), telemetry)) {
		settle_blocking_connection(lease, pool, false);
		return std::unexpected(std::move(*write_error));
	}
	auto response_head = receive_blocking_http1_response_head(
		lease.connection,
		timeouts.first_byte,
		options.max_header_bytes,
		options.max_body_bytes,
		telemetry,
		request.method());
	if (!response_head) {
		settle_blocking_connection(lease, pool, false);
		return std::unexpected(std::move(response_head).error());
	}
	return BlockingRequestStart{
		.lease = std::move(lease),
		.response_head = std::move(*response_head),
		.telemetry = std::move(telemetry),
		.between_bytes_timeout_sec = to_sec(timeouts.between_bytes),
		.max_body_bytes = options.max_body_bytes,
		.max_buffered_bytes = options.max_buffered_bytes,
	};
}

[[nodiscard]] ClientResponseHead take_client_response_head(
	client_wire::ParsedResponseHead &parsed) {
	return ClientResponseHead{
		.status = parsed.status,
		.status_text = std::move(parsed.status_text),
		.headers = std::move(parsed.headers),
		.set_cookies = std::move(parsed.set_cookies),
		.version = parsed.http_1_1 ? "HTTP/1.1" : "HTTP/1.0",
	};
}

ClientResult do_blocking_request(
	conflux::http::ClientRequest const &req,
	HttpClientOptions const &opts,
	BlockingConnectionPool *pool) {
	auto started = start_blocking_http1_request(req, opts, pool);
	if (!started) {
		return std::unexpected(std::move(started).error());
	}
	auto session = std::move(*started);
	auto &lease = session.lease;
	auto &conn = lease.connection;
	auto &tel = session.telemetry;
	int const between_sec = session.between_bytes_timeout_sec;
	std::size_t const max_body = session.max_body_bytes;
	std::size_t const max_buf = session.max_buffered_bytes;
	auto raw = std::move(session.response_head.raw);
	auto const header_end = session.response_head.header_end;
	auto &parsed_head = session.response_head.parsed;
	auto const content_length = parsed_head.content_length;
	auto const has_content_length = parsed_head.has_content_length;
	auto const chunked = parsed_head.chunked;
	bool const no_body = response_has_no_body(req, parsed_head);
	bool reusable = response_allows_reuse(req, parsed_head);
	ClientResponse response;
	response.head = take_client_response_head(parsed_head);

	// Receive body.
	std::size_t const body_offset = header_end + 4;
	std::size_t const initial_body_bytes = raw.size() - body_offset;
	tel.bytes_received += raw.size();
	raw.erase(0, body_offset);
	response.body = std::move(raw);
	if ((no_body && initial_body_bytes != 0) || (has_content_length && initial_body_bytes > content_length)) {
		reusable = false;
	}
	if (has_content_length && response.body.size() > content_length) {
		response.body.resize(content_length);
	}
	std::size_t const counted_initial_body_bytes =
		has_content_length ? std::min(initial_body_bytes, content_length) : initial_body_bytes;

	auto t_body = std::chrono::steady_clock::now();
	if (no_body) {
		response.body.clear();
	} else if (chunked) {
		std::string decoded;
		bool too_large = false;
		auto const status = recv_chunked(
			conn,
			response.body,
			decoded,
			between_sec,
			max_body,
			max_buf,
			too_large,
			tel.bytes_received,
			reusable);
		if (status != RecvSomeStatus::data) {
			auto const receive_errno = errno;
			settle_blocking_connection(lease, pool, false);
			if (too_large) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::body_too_large,
						.phase = HttpPhase::between_bytes,
						.message = std::format("chunked body exceeds limit {}", max_body)});
			}
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = receive_errno,
					.message = "failed to receive chunked body"});
		}
		response.body = std::move(decoded);
	} else if (has_content_length && content_length > response.body.size()) {
		auto const status = recv_exact(conn, response.body, between_sec, content_length, max_body);
		if (status != RecvSomeStatus::data) {
			auto const receive_errno = errno;
			settle_blocking_connection(lease, pool, false);
			if (response.body.size() >= max_body) {
				return std::unexpected(
					HttpError{
						.kind = HttpErrorKind::body_too_large,
						.phase = HttpPhase::between_bytes,
						.message = std::format("body exceeds limit {}", max_body)});
			}
			return std::unexpected(
				HttpError{
					.kind = status == RecvSomeStatus::timeout ? HttpErrorKind::timeout : HttpErrorKind::read,
					.phase = HttpPhase::between_bytes,
					.os_errno = receive_errno,
					.message = "failed to receive body"});
		}
		tel.bytes_received += content_length - counted_initial_body_bytes;
	} else if (!has_content_length && !chunked) {
		if (auto received = recv_to_eof(conn, response.body, between_sec, max_body); !received) {
			settle_blocking_connection(lease, pool, false);
			return std::unexpected(std::move(received).error());
		}
		tel.bytes_received += response.body.size() - counted_initial_body_bytes;
	}
	tel.body = std::chrono::steady_clock::now() - t_body;

	settle_blocking_connection(lease, pool, reusable);
	response.telemetry = tel;
	return response;
}
ClientStreamResult do_blocking_request_streaming(
	conflux::http::ClientRequest const &req,
	HttpClientOptions const &opts,
	ClientBodyChunkSink const &sink,
	BlockingConnectionPool *pool) {
	auto started = start_blocking_http1_request(req, opts, pool);
	if (!started) {
		return std::unexpected(std::move(started).error());
	}
	auto session = std::move(*started);
	auto &lease = session.lease;
	auto &conn = lease.connection;
	auto &tel = session.telemetry;
	int const between_sec = session.between_bytes_timeout_sec;
	std::size_t const max_body = session.max_body_bytes;
	std::size_t const max_buf = session.max_buffered_bytes;
	auto raw = std::move(session.response_head.raw);
	auto const header_end = session.response_head.header_end;
	auto &parsed_head = session.response_head.parsed;
	ClientStreamResponse response;
	response.head = take_client_response_head(parsed_head);

	auto const content_length = parsed_head.content_length;
	auto const has_content_length = parsed_head.has_content_length;
	auto const chunked = parsed_head.chunked;
	bool const no_body = response_has_no_body(req, parsed_head);
	bool reusable = response_allows_reuse(req, parsed_head);
	std::size_t const body_offset = header_end + 4;
	tel.bytes_received += raw.size();
	raw.erase(0, body_offset);
	if ((no_body && !raw.empty()) || (has_content_length && raw.size() > content_length)) {
		reusable = false;
	}
	if (has_content_length && raw.size() > content_length) {
		raw.resize(content_length);
	}

	auto t_body = std::chrono::steady_clock::now();
	if (!no_body) {
		if (chunked) {
			if (auto streamed =
					stream_chunked_body(conn, raw, sink, between_sec, max_body, max_buf, tel.bytes_received, reusable);
				!streamed) {
				settle_blocking_connection(lease, pool, false);
				return std::unexpected(std::move(streamed).error());
			}
		} else if (has_content_length) {
			if (auto streamed = stream_content_length_body(
					conn,
					raw,
					sink,
					between_sec,
					content_length,
					max_body,
					tel.bytes_received);
				!streamed) {
				settle_blocking_connection(lease, pool, false);
				return std::unexpected(std::move(streamed).error());
			}
		} else {
			if (auto streamed = stream_eof_body(conn, raw, sink, between_sec, max_body, tel.bytes_received);
				!streamed) {
				settle_blocking_connection(lease, pool, false);
				return std::unexpected(std::move(streamed).error());
			}
		}
	}
	tel.body = std::chrono::steady_clock::now() - t_body;
	settle_blocking_connection(lease, pool, reusable);
	response.telemetry = tel;
	return response;
}

} // namespace client_detail
// ─── HttpClient ───────────────────────────────────────────────────────────────

export namespace conflux::http {

class HttpClient {
	HttpClientOptions opts_;
	std::shared_ptr<client_detail::BlockingConnectionPool> blocking_pool_;

public:
	explicit HttpClient(
		HttpClientOptions opts = {})
		: opts_{std::move(opts)}
		, blocking_pool_{
			  opts_.reuse_connections ? std::make_shared<client_detail::BlockingConnectionPool>(
											opts_.max_idle_connections,
											opts_.idle_connection_timeout) :
										nullptr} {}
	[[nodiscard]] HttpClientOptions const &options() const noexcept { return opts_; }
	[[nodiscard]] ClientResult blocking_send(
		ClientRequest const &req) const {
		auto effective_opts = opts_;
		ClientRequest current = req;
		HttpTelemetry total_tel{};
		for (;;) {
			auto result = client_detail::do_blocking_request(current, effective_opts, blocking_pool_.get());
			if (!result) {
				return result;
			}
			client_wire::accumulate_telemetry(total_tel, result->telemetry);
			auto next =
				client_detail::follow_redirect(current, *result, effective_opts.extra_redirect_sensitive_headers);
			if (!next) {
				return std::unexpected(next.error());
			}
			if (!next->has_value()) {
				result->telemetry = std::move(total_tel);
				return result;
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
	}
	[[nodiscard]] ClientStreamResult blocking_send_streaming(
		ClientRequest const &req,
		ClientBodyChunkSink sink) const {
		return client_detail::do_blocking_request_streaming(req, opts_, sink, blocking_pool_.get());
	}
};

} // namespace conflux::http
