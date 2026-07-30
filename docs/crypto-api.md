# Crypto API

Import `conflux.crypto` and link `conflux::crypto`. All names below live in
`conflux::crypto`.

## Base64

`base64_encode` emits padded RFC 4648 Base64. `base64url_encode` uses the URL
alphabet and omits padding. Both accept `std::span<unsigned char const>`;
`to_unsigned_span(string_view)` provides a non-owning byte view for strings.

Decoding has result-bearing and compatibility forms:

```cpp
std::expected<std::string, Base64DecodeError>
try_base64_decode(std::string_view);

std::expected<std::string, Base64DecodeError>
try_base64url_decode(std::string_view);
```

The `try_` functions distinguish valid empty input from malformed input and
reject invalid alphabets, padding, lengths, and non-canonical trailing bits.
`base64_decode` and `base64url_decode` remain convenience functions that return
an empty string for either valid empty input or an error. Use the result-bearing
forms at authentication, protocol, and persistence boundaries.

## Hash and authentication helpers

```cpp
std::array<unsigned char, 20> sha1(std::span<unsigned char const>);
std::array<unsigned char, 32> sha256(std::span<unsigned char const>);
std::array<unsigned char, 20> hmac_sha1(
    std::span<unsigned char const> key,
    std::span<unsigned char const> message);
std::array<unsigned char, 32> hmac_sha256(
    std::span<unsigned char const> key,
    std::span<unsigned char const> message);

HmacSha256Key hmac_sha256_key(std::span<unsigned char const> key);
std::array<unsigned char, 32>
hmac_sha256_precomputed(
    HmacSha256Key const&,
    std::span<unsigned char const> first,
    std::span<unsigned char const> second = {});
```

The precomputed SHA-256 key form is useful when one key authenticates many
messages. `constant_time_eq` has byte-span and string-view overloads for
comparing authentication values without content-dependent early exit. SHA-1 is
provided for protocol compatibility; do not select it for new security designs.

## AES-256-GCM

`aes_gcm_encrypt` and `aes_gcm_decrypt` return
`std::expected<std::vector<unsigned char>, std::string>`. They require a 32-byte
key and 12-byte IV. Encryption appends the 16-byte authentication tag;
decryption expects ciphertext and tag together and rejects inputs shorter than
the tag or with failed authentication.

The caller owns IV generation and must never reuse an IV with the same key.
Generate a fresh IV for every encryption with
`conflux::utils::crypto_random_bytes(iv)`, then store or transmit that IV with
the ciphertext and tag. Fixed IVs belong only in deterministic test vectors.
Additional authenticated data may be empty but must match for decryption. The
current implementation requires its accelerated AES-GCM backend and reports an
error when that backend is unavailable.

Application sealing should use the nonce-owning envelope API:

```cpp
auto sealed = aes_gcm_seal(key, plaintext, aad);
auto plaintext = aes_gcm_open(key, *sealed, aad);
```

The returned byte vector encodes `version || 12-byte nonce || ciphertext ||
16-byte tag`. `aes_gcm_seal` generates a fresh nonce internally.
`AesGcmEnvelopeOptions::max_plaintext_bytes` defaults to 16 MiB and bounds both
sealing and envelope parsing. Unknown versions, truncated envelopes, incorrect
AAD, and authentication failures are rejected. Use the nonce-managed primitive
only for protocols that already define nonce generation and transport.

## OpenSSL ownership

The `conflux.crypto` value API does not expose OpenSSL contexts or transfer
OpenSSL ownership to callers. The stream-TLS and HTTP/3 QUIC implementations,
plus direct native OpenSSL integration, share the stateless deleters and
`std::unique_ptr` aliases from the internal `conflux.openssl_raii` support
module. `conflux.net.tls` exports the corresponding
`UniqueSslCtx`, `UniqueSsl`, `UniqueBio`, `UniqueEvpPkey`,
`UniqueEvpPkeyCtx`, `UniqueEvpCipherCtx`, and `UniqueX509` aliases for low-level
native-handle integration.

Code that integrates with OpenSSL below the stream-TLS API imports
`conflux.openssl_raii` and links the `_openssl_raii` support target. It does not
define a local deleter or call an OpenSSL object-free function directly.

An allocating OpenSSL result is placed in its matching unique owner before any
later operation can fail. `.get()` is a borrow. `.release()` is used only when
an OpenSSL API explicitly takes ownership; ordinary handoffs move the unique
owner. OpenSSL process initialization keeps the library's supported exit
cleanup enabled, while object destruction remains deterministic at the owning
C++ scope. Framework-owned threads that perform TLS also carry the pointer-free
`OpenSslThreadCleanup` scope guard, which releases OpenSSL's per-thread error
and random-number-generator state when that thread finishes.
