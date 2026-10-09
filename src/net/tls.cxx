module;
#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <sys/socket.h>

export module conflux.net.tls;
import std;
import conflux.openssl_raii;
import conflux.types;
import conflux.utils;
import conflux.work;
import conflux.uring.handle;
import conflux.file_io;
import conflux.socket_io.coro;
import conflux.net.cancel;
namespace wroot = conflux::work::root;

namespace conflux::net_tls {

using conflux::IoError;
using conflux::socket_io::TcpStream;
using conflux::uring::FileHandle;
using conflux::utils::ascii_lower;

export struct TlsError : std::runtime_error {
	explicit TlsError(
		std::string const &msg)
		: std::runtime_error{msg} {}
};
export using SslCtxDeleter = conflux::openssl_raii::SslCtxDeleter;
export using SslDeleter = conflux::openssl_raii::SslDeleter;
export using BioDeleter = conflux::openssl_raii::BioDeleter;
export using EvpPkeyDeleter = conflux::openssl_raii::EvpPkeyDeleter;
export using EvpPkeyCtxDeleter = conflux::openssl_raii::EvpPkeyCtxDeleter;
export using EvpCipherCtxDeleter = conflux::openssl_raii::EvpCipherCtxDeleter;
export using X509Deleter = conflux::openssl_raii::X509Deleter;
export using OpenSslThreadCleanup = conflux::openssl_raii::OpenSslThreadCleanup;
export using UniqueSslCtx = conflux::openssl_raii::UniqueSslCtx;
export using UniqueSsl = conflux::openssl_raii::UniqueSsl;
export using UniqueBio = conflux::openssl_raii::UniqueBio;
export using UniqueEvpPkey = conflux::openssl_raii::UniqueEvpPkey;
export using UniqueEvpPkeyCtx = conflux::openssl_raii::UniqueEvpPkeyCtx;
export using UniqueEvpCipherCtx = conflux::openssl_raii::UniqueEvpCipherCtx;
export using UniqueX509 = conflux::openssl_raii::UniqueX509;
export void init_openssl_once() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		if (OPENSSL_init_ssl(0, nullptr) != 1) {
			throw TlsError{"OPENSSL_init_ssl failed"};
		}
		if (OPENSSL_init_crypto(0, nullptr) != 1) {
			throw TlsError{"OPENSSL_init_crypto failed"};
		}
	});
}
export struct TlsServerOptions {
	std::string_view cert_file;
	std::string_view key_file;
	std::string_view cert_pem;
	std::string_view key_pem;
	std::string_view cipher_list{}; // empty = built-in TLS 1.2 default
	std::string_view ciphersuites{}; // empty = built-in TLS 1.3 default
	bool ktls{false};
};
namespace tls_detail {

constexpr std::string_view kDefaultTls12CipherList =
	"ECDHE-ECDSA-AES128-GCM-SHA256:"
	"ECDHE-RSA-AES128-GCM-SHA256:"
	"ECDHE-ECDSA-AES256-GCM-SHA384:"
	"ECDHE-RSA-AES256-GCM-SHA384:"
	"ECDHE-ECDSA-CHACHA20-POLY1305:"
	"ECDHE-RSA-CHACHA20-POLY1305";

constexpr std::string_view kDefaultTls13Ciphersuites =
	"TLS_AES_128_GCM_SHA256:"
	"TLS_AES_256_GCM_SHA384:"
	"TLS_CHACHA20_POLY1305_SHA256";

// Session id context: 1-std::byte tag unique to this build; SSL_CTX requires a
// non-empty id to enable server-side session cache.
constexpr std::array<unsigned char, 8> kSessionIdContext{'c', 'o', 'n', 'f', 'l', 'u', 'x', '1'};

[[nodiscard]] int checked_pem_size(
	std::string_view pem,
	char const *label) {
	if (pem.empty()) {
		throw TlsError{std::format("TLS: empty {} PEM", label)};
	}
	if (pem.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
		throw TlsError{std::format("TLS: {} PEM is too large for OpenSSL memory BIO", label)};
	}
	return static_cast<int>(pem.size());
}

[[nodiscard]] UniqueBio pem_mem_bio(
	std::string_view pem,
	char const *label) {
	UniqueBio bio{BIO_new_mem_buf(pem.data(), checked_pem_size(pem, label))};
	if (!bio) {
		throw TlsError{std::format("TLS: cannot create {} memory BIO", label)};
	}
	return bio;
}

[[nodiscard]] bool pem_no_start_line() noexcept {
	unsigned long const err = ERR_peek_last_error();
	return ERR_GET_LIB(err) == ERR_LIB_PEM && ERR_GET_REASON(err) == PEM_R_NO_START_LINE;
}

void load_certificate_chain_pem(
	SSL_CTX *ctx,
	std::string_view cert_pem) {
	UniqueBio cert_bio = pem_mem_bio(cert_pem, "certificate");
	UniqueX509 cert{PEM_read_bio_X509_AUX(cert_bio.get(), nullptr, nullptr, nullptr)};
	if (!cert) {
		throw TlsError{"TLS: cannot parse certificate PEM"};
	}
	if (SSL_CTX_use_certificate(ctx, cert.get()) != 1) {
		throw TlsError{"TLS: cannot use certificate PEM"};
	}
	for (;;) {
		UniqueX509 chain_cert{PEM_read_bio_X509(cert_bio.get(), nullptr, nullptr, nullptr)};
		if (!chain_cert) {
			if (pem_no_start_line()) {
				ERR_clear_error();
				break;
			}
			throw TlsError{"TLS: cannot parse certificate chain PEM"};
		}
		if (SSL_CTX_add_extra_chain_cert(ctx, chain_cert.get()) != 1) {
			throw TlsError{"TLS: cannot use certificate chain PEM"};
		}
		chain_cert.release();
	}
}

void load_private_key_pem(
	SSL_CTX *ctx,
	std::string_view key_pem) {
	UniqueBio key_bio = pem_mem_bio(key_pem, "private key");
	UniqueEvpPkey key{PEM_read_bio_PrivateKey(key_bio.get(), nullptr, nullptr, nullptr)};
	if (!key) {
		throw TlsError{"TLS: cannot parse private key PEM"};
	}
	if (SSL_CTX_use_PrivateKey(ctx, key.get()) != 1) {
		throw TlsError{"TLS: cannot use private key PEM"};
	}
}

void load_server_credentials(
	SSL_CTX *ctx,
	TlsServerOptions const &opts) {
	bool const has_files = !opts.cert_file.empty() || !opts.key_file.empty();
	bool const has_pem = !opts.cert_pem.empty() || !opts.key_pem.empty();
	if (has_files && has_pem) {
		throw TlsError{"TLS: configure either certificate files or in-memory PEM, not both"};
	}
	if (has_pem) {
		if (opts.cert_pem.empty() || opts.key_pem.empty()) {
			throw TlsError{"TLS: in-memory cert_pem and key_pem must be set together"};
		}
		load_certificate_chain_pem(ctx, opts.cert_pem);
		load_private_key_pem(ctx, opts.key_pem);
	} else {
		if (opts.cert_file.empty() || opts.key_file.empty()) {
			throw TlsError{"TLS: cert_file and key_file must be set together"};
		}
		if (SSL_CTX_use_certificate_chain_file(ctx, std::string{opts.cert_file}.c_str()) != 1) {
			throw TlsError{std::format("TLS: cannot load cert: {}", opts.cert_file)};
		}
		if (SSL_CTX_use_PrivateKey_file(ctx, std::string{opts.key_file}.c_str(), SSL_FILETYPE_PEM) != 1) {
			throw TlsError{std::format("TLS: cannot load key: {}", opts.key_file)};
		}
	}
	if (SSL_CTX_check_private_key(ctx) != 1) {
		throw TlsError{"TLS: certificate and private key do not match"};
	}
}

inline UniqueSslCtx make_server_ctx(
	TlsServerOptions const &opts) {
	UniqueSslCtx ctx{SSL_CTX_new(TLS_server_method())};
	if (!ctx) {
		throw TlsError{"SSL_CTX_new failed"};
	}
	SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
	std::uint64_t tls_opts = SSL_OP_CIPHER_SERVER_PREFERENCE | SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION;
	if (opts.ktls) {
		tls_opts |= SSL_OP_ENABLE_KTLS | SSL_OP_ENABLE_KTLS_TX_ZEROCOPY_SENDFILE;
	}
	SSL_CTX_set_options(ctx.get(), tls_opts);
	std::string const cipher_list{opts.cipher_list.empty() ? kDefaultTls12CipherList : opts.cipher_list};
	if (SSL_CTX_set_cipher_list(ctx.get(), cipher_list.c_str()) != 1) {
		throw TlsError{"SSL_CTX_set_cipher_list failed"};
	}
	std::string const ciphersuites{opts.ciphersuites.empty() ? kDefaultTls13Ciphersuites : opts.ciphersuites};
	if (SSL_CTX_set_ciphersuites(ctx.get(), ciphersuites.c_str()) != 1) {
		throw TlsError{"SSL_CTX_set_ciphersuites failed"};
	}
	SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_SERVER);
	SSL_CTX_set_session_id_context(ctx.get(), kSessionIdContext.data(), kSessionIdContext.size());
	load_server_credentials(ctx.get(), opts);
	return ctx;
}
inline int sni_callback(
	SSL *ssl,
	int * /*alert*/,
	void *user_data) {
	auto const *name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
	if (name == nullptr) {
		return SSL_TLSEXT_ERR_OK;
	}
	auto &vhosts = *static_cast<std::unordered_map<std::string, UniqueSslCtx> *>(user_data);
	auto const it = vhosts.find(ascii_lower(name));
	if (it != vhosts.end()) {
		SSL_set_SSL_CTX(ssl, it->second.get());
	}
	return SSL_TLSEXT_ERR_OK;
}

inline void set_tls_fd_nonblocking(
	int fd) {
	int const flags = ::fcntl(fd, F_GETFL, 0);
	if (flags < 0) {
		throw TlsError{"TLS: fcntl(F_GETFL) failed"};
	}
	if ((flags & O_NONBLOCK) != 0) {
		return;
	}
	if (::fcntl(fd, F_SETFL, static_cast<int>(static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK))) < 0) {
		throw TlsError{"TLS: fcntl(F_SETFL O_NONBLOCK) failed"};
	}
}

struct ClientNameAccessors {
	template<typename Self>
	bool set_server_name(
		this Self &self,
		std::string_view sni) {
		if (sni.empty()) {
			return true;
		}
		std::string const s{sni};
		in_addr ipv4{};
		in6_addr ipv6{};
		if (::inet_pton(AF_INET, s.c_str(), &ipv4) == 1 || ::inet_pton(AF_INET6, s.c_str(), &ipv6) == 1) {
			return true;
		}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
		return SSL_set_tlsext_host_name(self.native_handle(), s.c_str()) == 1;
#pragma GCC diagnostic pop
	}
	template<typename Self>
	bool set_verify_hostname(
		this Self &self,
		std::string_view host) {
		if (host.empty()) {
			return true;
		}
		std::string const s{host};
		in_addr ipv4{};
		in6_addr ipv6{};
		if (::inet_pton(AF_INET, s.c_str(), &ipv4) == 1 || ::inet_pton(AF_INET6, s.c_str(), &ipv6) == 1) {
			return X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(self.native_handle()), s.c_str()) == 1;
		}
#if OPENSSL_VERSION_MAJOR >= 4
		return SSL_set1_dnsname(self.native_handle(), s.c_str()) == 1;
#else
		return SSL_set1_host(self.native_handle(), s.c_str()) == 1;
#endif
	}
};

[[nodiscard]] bool wait_tls_fd_until(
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
		pollfd pfd{.fd = fd, .events = events, .revents = 0};
		auto const rc = ::poll(&pfd, 1, timeout_ms);
		if (rc < 0 && errno == EINTR) {
			continue;
		}
		if (rc == 0) {
			errno = ETIMEDOUT;
			return false;
		}
		if (rc < 0 || (pfd.revents & POLLNVAL) != 0) {
			if (rc >= 0) {
				errno = EBADF;
			}
			conflux::utils::eprintln(std::format("TLS poll failed: errno={}", errno));
			return false;
		}
		if ((pfd.revents & (events | POLLERR | POLLHUP)) != 0) {
			return true;
		}
	}
}

struct SocketBioMethodDeleter {
	void operator ()(
		BIO_METHOD *method) const noexcept {
		BIO_meth_free(method);
	}
};
struct SocketBioState {
	int fd{-1};
	std::shared_ptr<BIO_METHOD> method{};
};
int socket_bio_create(
	BIO *bio) {
	BIO_set_init(bio, 0);
	BIO_set_data(bio, nullptr);
	return 1;
}
int socket_bio_destroy(
	BIO *bio) {
	if (bio != nullptr) {
		std::unique_ptr<SocketBioState> const state{static_cast<SocketBioState *>(BIO_get_data(bio))};
		BIO_set_data(bio, nullptr);
		BIO_set_init(bio, 0);
	}
	return 1;
}
int socket_bio_read(
	BIO *bio,
	char *data,
	int size) {
	BIO_clear_retry_flags(bio);
	if (size <= 0) {
		return 0;
	}
	auto const &state = *static_cast<SocketBioState *>(BIO_get_data(bio));
	int const result = static_cast<int>(::recv(state.fd, data, static_cast<std::size_t>(size), 0));
	if (result <= 0 && BIO_sock_should_retry(result)) {
		BIO_set_retry_read(bio);
	}
	return result;
}
int socket_bio_write(
	BIO *bio,
	char const *data,
	int size) {
	BIO_clear_retry_flags(bio);
	if (size <= 0) {
		return 0;
	}
	auto const &state = *static_cast<SocketBioState *>(BIO_get_data(bio));
	int const result = static_cast<int>(::send(state.fd, data, static_cast<std::size_t>(size), MSG_NOSIGNAL));
	if (result <= 0 && BIO_sock_should_retry(result)) {
		BIO_set_retry_write(bio);
	}
	return result;
}
long socket_bio_control(
	BIO *bio,
	int command,
	long argument,
	void *pointer) {
	auto const _ = argument;
	switch (command) {
	case BIO_C_GET_FD:
		{
			auto const *state = static_cast<SocketBioState *>(BIO_get_data(bio));
			int const fd = state == nullptr ? -1 : state->fd;
			if (pointer != nullptr) {
				*static_cast<int *>(pointer) = fd;
			}
			return fd;
		}
	case BIO_CTRL_FLUSH    : return 1;
	case BIO_CTRL_DUP      : return 0;
	case BIO_CTRL_GET_CLOSE: return BIO_NOCLOSE;
	case BIO_CTRL_SET_CLOSE: return 1;
	default                : return 0;
	}
}

} // namespace tls_detail
export [[nodiscard]] UniqueBio socket_bio_no_sigpipe(
	int fd) {
	static std::shared_ptr<BIO_METHOD> const method = [] {
		std::shared_ptr<BIO_METHOD> result{
			BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR, "conflux socket"),
			tls_detail::SocketBioMethodDeleter{}};
		if (!result
			|| BIO_meth_set_create(result.get(), tls_detail::socket_bio_create) != 1
			|| BIO_meth_set_destroy(result.get(), tls_detail::socket_bio_destroy) != 1
			|| BIO_meth_set_read(result.get(), tls_detail::socket_bio_read) != 1
			|| BIO_meth_set_write(result.get(), tls_detail::socket_bio_write) != 1
			|| BIO_meth_set_ctrl(result.get(), tls_detail::socket_bio_control) != 1) {
			result.reset();
		}
		return result;
	}();
	if (!method) {
		return {};
	}
	UniqueBio bio{BIO_new(method.get())};
	if (!bio) {
		return {};
	}
	auto state = std::make_unique<tls_detail::SocketBioState>();
	state->fd = fd;
	state->method = method;
	BIO_set_data(bio.get(), state.release());
	BIO_set_init(bio.get(), 1);
	return bio;
}

// Owns a primary server SSL_CTX plus optional per-SNI vhost contexts.
// init_openssl_once() must be called before constructing.
export class TlsServerContext {
	UniqueSslCtx ctx_;
	std::unordered_map<std::string, UniqueSslCtx> vhost_ctxs_;

public:
	explicit TlsServerContext(
		TlsServerOptions const &opts)
		: ctx_{tls_detail::make_server_ctx(opts)} {}
	TlsServerContext(TlsServerContext const &) = delete;
	TlsServerContext &operator =(TlsServerContext const &) = delete;
	TlsServerContext(TlsServerContext &&) = delete;
	TlsServerContext &operator =(TlsServerContext &&) = delete;
	SSL_CTX *add_vhost(
		std::string_view hostname,
		TlsServerOptions const &opts) {
		auto [it, inserted] = vhost_ctxs_.emplace(ascii_lower(hostname), tls_detail::make_server_ctx(opts));
		(void)inserted;
		return it->second.get();
	}
	// Install SNI servername callback dispatching to vhost contexts. No-op if
	// no vhosts were added. Caller must keep this TlsServerContext alive while
	// the primary SSL_CTX is in use.
	void install_sni() {
		if (vhost_ctxs_.empty()) {
			return;
		}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
		SSL_CTX_set_tlsext_servername_callback(ctx_.get(), tls_detail::sni_callback);
#pragma GCC diagnostic pop
		SSL_CTX_set_tlsext_servername_arg(ctx_.get(), &vhost_ctxs_);
	}
	[[nodiscard]] SSL_CTX *native_handle() const noexcept { return ctx_.get(); }
	[[nodiscard]] bool has_vhosts() const noexcept { return !vhost_ctxs_.empty(); }
};
export class TlsContext {
	UniqueSslCtx ctx_;

public:
	TlsContext()
		: ctx_{SSL_CTX_new(TLS_client_method())} {
		if (!ctx_) {
			throw TlsError{"TlsContext: SSL_CTX_new failed"};
		}
		SSL_CTX_set_verify(ctx_.get(), SSL_VERIFY_PEER, nullptr);
	}
	void set_verify_peer(
		bool enable) {
		SSL_CTX_set_verify(ctx_.get(), enable ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
	}
	void disable_verify() { SSL_CTX_set_verify(ctx_.get(), SSL_VERIFY_NONE, nullptr); }
	bool set_default_verify_paths() { return SSL_CTX_set_default_verify_paths(ctx_.get()) == 1; }
	bool set_min_proto_version(
		int version) {
		return SSL_CTX_set_min_proto_version(ctx_.get(), version) == 1;
	}
	[[nodiscard]] SSL_CTX *native_handle() const noexcept { return ctx_.get(); }
};
export enum class TlsReadStatus : std::uint8_t {
	data,
	eof,
	timeout,
	error,
};
export class TlsStream : public tls_detail::ClientNameAccessors {
	UniqueSsl ssl_;
	int fd_{-1};

public:
	TlsStream(
		TlsContext &ctx,
		int fd)
		: ssl_{SSL_new(ctx.native_handle())} {
		if (!ssl_) {
			throw TlsError{"TlsStream: SSL_new failed"};
		}
		tls_detail::set_tls_fd_nonblocking(fd);
		auto bio = socket_bio_no_sigpipe(fd);
		if (!bio) {
			throw TlsError{"TlsStream: socket BIO creation failed"};
		}
		SSL_set_bio(ssl_.get(), bio.get(), bio.get());
		auto const _ = bio.release();
		fd_ = fd;
	}
	TlsStream(TlsStream const &) = delete;
	TlsStream &operator =(TlsStream const &) = delete;
	TlsStream(
		TlsStream &&other) noexcept
		: ssl_{std::move(other.ssl_)}
		, fd_{std::exchange(other.fd_, -1)} {}
	TlsStream &operator =(
		TlsStream &&other) noexcept {
		if (this != &other) {
			ssl_ = std::move(other.ssl_);
			fd_ = std::exchange(other.fd_, -1);
		}
		return *this;
	}
	// Blocking client handshake. `timeout_sec <= 0` disables timeout.
	bool handshake_connect(
		int timeout_sec) {
		auto const deadline = timeout_sec > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec} :
												std::chrono::steady_clock::time_point::max();
		for (;;) {
			ERR_clear_error();
			errno = 0;
			int const rc = SSL_connect(ssl_.get());
			if (rc == 1) {
				return true;
			}
			int const err = SSL_get_error(ssl_.get(), rc);
			if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
				return false;
			}
			if (!tls_detail::wait_tls_fd_until(fd_, err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline)) {
				return false;
			}
		}
	}
	// Blocking send-all. Returns false on timeout or connection error.
	bool write_all(
		std::string_view data,
		int timeout_sec) {
		auto const deadline = timeout_sec > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec} :
												std::chrono::steady_clock::time_point::max();
		return write_all(data, deadline);
	}
	bool write_all(
		std::string_view data,
		std::chrono::steady_clock::time_point deadline) {
		std::size_t sent{};
		while (sent < data.size()) {
			if (std::chrono::steady_clock::now() >= deadline) {
				errno = ETIMEDOUT;
				return false;
			}
			ERR_clear_error();
			errno = 0;
			int const n = SSL_write(
				ssl_.get(),
				data.data() + sent,
				static_cast<int>(std::min<std::size_t>(data.size() - sent, INT_MAX)));
			if (n > 0) {
				sent += static_cast<std::size_t>(n);
				continue;
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
				return false;
			}
			if (!tls_detail::wait_tls_fd_until(fd_, err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline)) {
				return false;
			}
		}
		return true;
	}
	// Blocking read. Appends up to tmp.size() bytes into `out`, returns false on
	// error/timeout. Short reads (one SSL record) are normal.
	bool read_some(
		std::string &out,
		int timeout_sec,
		std::size_t max_bytes = 4096) {
		return read_some_status(out, timeout_sec, max_bytes) == TlsReadStatus::data;
	}
	[[nodiscard]] TlsReadStatus read_some_status(
		std::string &out,
		int timeout_sec,
		std::size_t max_bytes = 4096) {
		auto const deadline = timeout_sec > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec} :
												std::chrono::steady_clock::time_point::max();
		return read_some_status(out, deadline, max_bytes);
	}
	[[nodiscard]] TlsReadStatus read_some_status(
		std::string &out,
		std::chrono::steady_clock::time_point deadline,
		std::size_t max_bytes = 4096) {
		std::array<char, 4096> tmp{};
		for (;;) {
			ERR_clear_error();
			errno = 0;
			int const n = SSL_read(ssl_.get(), tmp.data(), static_cast<int>(std::min(tmp.size(), max_bytes)));
			if (n > 0) {
				out.append(tmp.data(), static_cast<std::size_t>(n));
				return TlsReadStatus::data;
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err == SSL_ERROR_ZERO_RETURN) {
				return TlsReadStatus::eof;
			}
			if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
				return TlsReadStatus::error;
			}
			if (!tls_detail::wait_tls_fd_until(fd_, err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline)) {
				return errno == ETIMEDOUT ? TlsReadStatus::timeout : TlsReadStatus::error;
			}
		}
	}
	void shutdown_safe() noexcept {
		if (ssl_) {
			SSL_shutdown(ssl_.get());
		}
	}
	[[nodiscard]] SSL *native_handle() const noexcept { return ssl_.get(); }
	[[nodiscard]] int fd() const noexcept { return fd_; }
};
// Async client TLS over a conflux::file_io::FileReader-driven socket. SSL is attached to memory
// BIOs; ciphertext is shuttled to/from the socket via io_uring.
export class TlsAsyncStream : public tls_detail::ClientNameAccessors {
	UniqueSsl ssl_;
	BIO *rbio_{nullptr}; // owned by ssl_ after SSL_set_bio
	BIO *wbio_{nullptr}; // owned by ssl_ after SSL_set_bio
	conflux::file_io::FileReader *files_{nullptr};
	FileHandle sock_{};
	std::array<std::byte, static_cast<std::size_t>(16U) * 1024U> scratch_{};

public:
	TlsAsyncStream(
		TlsContext &ctx,
		conflux::file_io::FileReader &files,
		FileHandle sock)
		: ssl_{SSL_new(ctx.native_handle())}
		, files_{&files}
		, sock_{std::move(sock)} {
		if (!ssl_) {
			throw TlsError{"TlsAsyncStream: SSL_new failed"};
		}
		UniqueBio rbio{BIO_new(BIO_s_mem())};
		UniqueBio wbio{BIO_new(BIO_s_mem())};
		if (!rbio || !wbio) {
			throw TlsError{"TlsAsyncStream: BIO_new failed"};
		}
		rbio_ = rbio.get();
		wbio_ = wbio.get();
		SSL_set_bio(ssl_.get(), rbio.release(), wbio.release()); // SSL owns both BIOs
	}
	TlsAsyncStream(TlsAsyncStream const &) = delete;
	TlsAsyncStream &operator =(TlsAsyncStream const &) = delete;
	TlsAsyncStream(
		TlsAsyncStream &&other) noexcept
		: ssl_{std::move(other.ssl_)}
		, rbio_{std::exchange(other.rbio_, nullptr)}
		, wbio_{std::exchange(other.wbio_, nullptr)}
		, files_{std::exchange(other.files_, nullptr)}
		, sock_{std::move(other.sock_)}
		, scratch_{other.scratch_} {}
	TlsAsyncStream &operator =(
		TlsAsyncStream &&other) noexcept {
		if (this != &other) {
			ssl_ = std::move(other.ssl_);
			rbio_ = std::exchange(other.rbio_, nullptr);
			wbio_ = std::exchange(other.wbio_, nullptr);
			files_ = std::exchange(other.files_, nullptr);
			sock_ = std::move(other.sock_);
			scratch_ = other.scratch_;
		}
		return *this;
	}
	conflux::work::root::Task<void> handshake_connect() {
		SSL_set_connect_state(ssl_.get());
		for (;;) {
			int const rc = SSL_do_handshake(ssl_.get());
			co_await drain_wbio();
			if (rc == 1) {
				co_return;
			}
			int const err = SSL_get_error(ssl_.get(), rc);
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio();
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				continue;
			}
			throw TlsError{"TlsAsyncStream: handshake failed"};
		}
	}
	conflux::work::root::Task<std::size_t> read_some(
		std::span<std::byte> dst) {
		for (;;) {
			int const n = SSL_read(ssl_.get(), dst.data(), static_cast<int>(dst.size()));
			if (n > 0) {
				co_return static_cast<std::size_t>(n);
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err == SSL_ERROR_ZERO_RETURN) {
				co_return std::size_t{0};
			}
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio();
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				co_await drain_wbio();
				continue;
			}
			throw TlsError{"TlsAsyncStream: read failed"};
		}
	}
	conflux::work::root::Task<void> write_all(
		std::span<std::byte const> src) {
		std::size_t sent = 0;
		while (sent < src.size()) {
			int const n = SSL_write(ssl_.get(), src.data() + sent, static_cast<int>(src.size() - sent));
			if (n > 0) {
				sent += static_cast<std::size_t>(n);
				co_await drain_wbio();
				continue;
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio();
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				co_await drain_wbio();
				continue;
			}
			throw TlsError{"TlsAsyncStream: write failed"};
		}
	}
	[[nodiscard]] SSL *native_handle() const noexcept { return ssl_.get(); }
	[[nodiscard]] FileHandle const &handle() const noexcept { return sock_; }

private:
	conflux::work::root::Task<void> drain_wbio() {
		for (;;) {
			int const pend = BIO_pending(wbio_);
			if (pend <= 0) {
				co_return;
			}
			int const want = static_cast<int>(std::min(scratch_.size(), static_cast<std::size_t>(pend)));
			int const got = BIO_read(wbio_, reinterpret_cast<char *>(scratch_.data()), want);
			if (got <= 0) {
				co_return;
			}
			std::size_t off = 0;
			while (off < static_cast<std::size_t>(got)) {
				auto const w = co_await files_->write_into(
					sock_,
					0,
					std::span<std::byte const>{scratch_.data() + off, static_cast<std::size_t>(got) - off});
				if (w == 0) {
					throw TlsError{"TlsAsyncStream: socket write 0"};
				}
				off += w;
			}
		}
	}
	conflux::work::root::Task<void> fill_rbio() {
		auto const got = co_await files_->read_into(sock_, 0, std::span<std::byte>{scratch_});
		if (got == 0) {
			throw TlsError{"TlsAsyncStream: socket EOF"};
		}
		BIO_write(rbio_, reinterpret_cast<char const *>(scratch_.data()), static_cast<int>(got));
	}
};
enum class CancelMode : std::uint8_t {
	throw_cancelled,
	return_early,
};
export class TcpTlsStream : public tls_detail::ClientNameAccessors {
	UniqueSsl ssl_;
	BIO *rbio_{nullptr};
	BIO *wbio_{nullptr};
	TcpStream stream_;
	std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel_;
	std::array<std::uint8_t, 16384> scratch_{};
	using TP = std::chrono::steady_clock::time_point;
	using ms = std::chrono::milliseconds;
	[[nodiscard]] static TP deadline_after(
		ms timeout) noexcept {
		if (timeout.count() <= 0) {
			return TP::max();
		}
		auto const now = std::chrono::steady_clock::now();
		auto const maximum = std::chrono::floor<ms>(TP::max() - now);
		return timeout >= maximum ? TP::max() : now + timeout;
	}
	[[nodiscard]] wroot::Task<void> drain_wbio_until(
		TP deadline,
		CancelMode cm = CancelMode::throw_cancelled) {
		for (;;) {
			int const pend = BIO_pending(wbio_);
			if (pend <= 0) {
				co_return;
			}
			int const want = static_cast<int>(std::min(scratch_.size(), static_cast<std::size_t>(pend)));
			int const got = BIO_read(wbio_, reinterpret_cast<char *>(scratch_.data()), want);
			if (got <= 0) {
				co_return;
			}
			std::size_t off = 0;
			while (off < static_cast<std::size_t>(got)) {
				if (cm == CancelMode::throw_cancelled) {
					cancel_->throw_if_cancelled();
				} else if (cancel_->is_cancelled()) {
					co_return;
				}
				auto const now = std::chrono::steady_clock::now();
				if (now >= deadline) {
					throw IoError{ETIMEDOUT, "tcp: send timed out"};
				}
				auto const remaining = deadline == TP::max() ? ms{0} : std::chrono::ceil<ms>(deadline - now);
				auto child = stream_.async_write_borrowed(
					std::span<std::uint8_t const>{scratch_.data() + off, static_cast<std::size_t>(got) - off},
					remaining);
				try {
					std::size_t const n = co_await cancel_->await_child(std::move(child));
					if (n == 0) {
						throw IoError{ECONNRESET, "tcp: connection closed"};
					}
					off += n;
				} catch (wroot::CancelledError const &) {
					if (cm == CancelMode::return_early) {
						co_return;
					}
					throw;
				}
			}
		}
	}
	[[nodiscard]] wroot::Task<void> fill_rbio(
		TP deadline) {
		cancel_->throw_if_cancelled();
		auto const now = std::chrono::steady_clock::now();
		if (now >= deadline) {
			throw IoError{ETIMEDOUT, "tcp: recv timed out"};
		}
		auto const remaining = deadline == TP::max() ? ms{0} : std::chrono::ceil<ms>(deadline - now);
		auto child = stream_.async_recv_borrowed(std::span<std::uint8_t>{scratch_}, remaining);
		auto const got = co_await cancel_->await_child(std::move(child));
		if (got == 0) {
			throw TlsError{"TcpTlsStream: socket EOF"};
		}
		BIO_write(rbio_, reinterpret_cast<char const *>(scratch_.data()), static_cast<int>(got));
	}

public:
	TcpTlsStream(
		TlsContext &ctx,
		TcpStream stream,
		std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay> cancel =
			std::shared_ptr<conflux::net::detail::ActiveTaskCancelRelay>{
				new conflux::net::detail::ActiveTaskCancelRelay()})
		: ssl_{SSL_new(ctx.native_handle())}
		, stream_{std::move(stream)}
		, cancel_{std::move(cancel)} {
		if (!ssl_) {
			throw TlsError{"TcpTlsStream: SSL_new failed"};
		}
		UniqueBio rbio{BIO_new(BIO_s_mem())};
		UniqueBio wbio{BIO_new(BIO_s_mem())};
		if (!rbio || !wbio) {
			throw TlsError{"TcpTlsStream: BIO_new failed"};
		}
		rbio_ = rbio.get();
		wbio_ = wbio.get();
		SSL_set_bio(ssl_.get(), rbio.release(), wbio.release());
	}
	TcpTlsStream(TcpTlsStream const &) = delete;
	TcpTlsStream &operator =(TcpTlsStream const &) = delete;
	TcpTlsStream(
		TcpTlsStream &&other) noexcept
		: ssl_{std::move(other.ssl_)}
		, rbio_{std::exchange(other.rbio_, nullptr)}
		, wbio_{std::exchange(other.wbio_, nullptr)}
		, stream_{std::move(other.stream_)}
		, cancel_{std::move(other.cancel_)}
		, scratch_{other.scratch_} {}
	TcpTlsStream &operator =(
		TcpTlsStream &&other) noexcept {
		if (this != &other) {
			ssl_ = std::move(other.ssl_);
			rbio_ = std::exchange(other.rbio_, nullptr);
			wbio_ = std::exchange(other.wbio_, nullptr);
			stream_ = std::move(other.stream_);
			cancel_ = std::move(other.cancel_);
			scratch_ = other.scratch_;
		}
		return *this;
	}
	[[nodiscard]] wroot::Task<void> handshake_connect(
		TP deadline) {
		SSL_set_connect_state(ssl_.get());
		for (;;) {
			cancel_->throw_if_cancelled();
			int const rc = SSL_do_handshake(ssl_.get());
			co_await drain_wbio_until(deadline);
			if (rc == 1) {
				co_return;
			}
			int const err = SSL_get_error(ssl_.get(), rc);
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio(deadline);
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				continue;
			}
			throw TlsError{"TcpTlsStream: handshake failed"};
		}
	}
	[[nodiscard]] wroot::Task<std::size_t> read_some(
		std::span<std::uint8_t> dst,
		ms per_recv) {
		auto const deadline = deadline_after(per_recv);
		for (;;) {
			cancel_->throw_if_cancelled();
			int const n = SSL_read(ssl_.get(), reinterpret_cast<char *>(dst.data()), static_cast<int>(dst.size()));
			if (n > 0) {
				co_return static_cast<std::size_t>(n);
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err == SSL_ERROR_ZERO_RETURN) {
				co_return std::size_t{0};
			}
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio(deadline);
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				co_await drain_wbio_until(deadline);
				continue;
			}
			throw TlsError{"TcpTlsStream: read failed"};
		}
	}
	[[nodiscard]] wroot::Task<void> write_all(
		std::span<std::uint8_t const> src,
		TP deadline) {
		std::size_t sent = 0;
		while (sent < src.size()) {
			cancel_->throw_if_cancelled();
			int const n = SSL_write(
				ssl_.get(),
				reinterpret_cast<char const *>(src.data() + sent),
				static_cast<int>(src.size() - sent));
			if (n > 0) {
				sent += static_cast<std::size_t>(n);
				co_await drain_wbio_until(deadline);
				continue;
			}
			int const err = SSL_get_error(ssl_.get(), n);
			if (err == SSL_ERROR_WANT_READ) {
				co_await fill_rbio(deadline);
				continue;
			}
			if (err == SSL_ERROR_WANT_WRITE) {
				co_await drain_wbio_until(deadline);
				continue;
			}
			throw TlsError{"TcpTlsStream: write failed"};
		}
	}
	[[nodiscard]] wroot::Task<void> write_all(
		std::span<std::uint8_t const> src,
		ms timeout) {
		return write_all(src, deadline_after(timeout));
	}
	[[nodiscard]] wroot::Task<void> close(
		ms close_drain_timeout) {
		if (!ssl_) {
			co_return;
		}
		SSL_shutdown(ssl_.get());
		co_await drain_wbio_until(deadline_after(close_drain_timeout), CancelMode::return_early);
		co_await stream_.async_close();
	}
	[[nodiscard]] SSL *native_handle() const noexcept { return ssl_.get(); }
};

} // namespace conflux::net_tls
