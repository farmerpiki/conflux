module;
#include <cstddef>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

export module conflux.openssl_raii;
import std;

export namespace conflux::openssl_raii {

class OpenSslThreadCleanup {
public:
	OpenSslThreadCleanup() = default;
	OpenSslThreadCleanup(OpenSslThreadCleanup const &) = delete;
	OpenSslThreadCleanup &operator =(OpenSslThreadCleanup const &) = delete;
	~OpenSslThreadCleanup() noexcept { OPENSSL_thread_stop(); }
};

struct SslCtxDeleter {
	void operator ()(
		SSL_CTX *p) const noexcept {
		SSL_CTX_free(p);
	}
};

struct SslDeleter {
	void operator ()(
		SSL *p) const noexcept {
		SSL_free(p);
	}
};

struct BioDeleter {
	void operator ()(
		BIO *p) const noexcept {
		BIO_free(p);
	}
};

struct EvpPkeyDeleter {
	void operator ()(
		EVP_PKEY *p) const noexcept {
		EVP_PKEY_free(p);
	}
};

struct EvpPkeyCtxDeleter {
	void operator ()(
		EVP_PKEY_CTX *p) const noexcept {
		EVP_PKEY_CTX_free(p);
	}
};

struct EvpCipherCtxDeleter {
	void operator ()(
		EVP_CIPHER_CTX *p) const noexcept {
		EVP_CIPHER_CTX_free(p);
	}
};

struct X509Deleter {
	void operator ()(
		X509 *p) const noexcept {
		X509_free(p);
	}
};

using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;
using UniqueBio = std::unique_ptr<BIO, BioDeleter>;
using UniqueEvpPkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using UniqueEvpPkeyCtx = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using UniqueEvpCipherCtx = std::unique_ptr<EVP_CIPHER_CTX, EvpCipherCtxDeleter>;
using UniqueX509 = std::unique_ptr<X509, X509Deleter>;

static_assert(sizeof(UniqueSslCtx) == sizeof(SSL_CTX *));
static_assert(sizeof(UniqueSsl) == sizeof(SSL *));
static_assert(sizeof(UniqueBio) == sizeof(BIO *));
static_assert(sizeof(UniqueEvpPkey) == sizeof(EVP_PKEY *));
static_assert(sizeof(UniqueEvpPkeyCtx) == sizeof(EVP_PKEY_CTX *));
static_assert(sizeof(UniqueEvpCipherCtx) == sizeof(EVP_CIPHER_CTX *));
static_assert(sizeof(UniqueX509) == sizeof(X509 *));
static_assert(sizeof(OpenSslThreadCleanup) == 1);

} // namespace conflux::openssl_raii
