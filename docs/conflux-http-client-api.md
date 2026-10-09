# Conflux HTTP Client — API & Contract

`conflux::http::HttpClient` — blocking HTTP/1.1 user agent. TLS via OpenSSL (`https://`) when the build has TLS support. Link the `conflux::http_client` component and import the first-contact `conflux.net.http.client` module; the component carries the lower-level client/wire modules plus runtime and DNS dependencies.

Also available: `async_blocking_send` — one-shot helper that runs the async
transport on a temporary socket ring, and `async_send` — coroutine-based async
transport backed by caller-owned `SocketTaskRing`. HTTP and HTTPS (via
`TcpTlsStream`). Happy Eyeballs (RFC 8305) staggered connect.

Status: **Blocking and async transports stable.** The blocking transport uses a
bounded HTTP/1.1 idle-connection pool by default. Async requests remain
one-shot and do not share connections across ring owners.

## Module imports

```cpp
import conflux.net.http.client;   // first-contact client surface
// or, granular:
import conflux.net.http.types;    // HttpError, HttpTimeouts, HttpTelemetry, Url
import conflux.net.http.request;  // ClientRequest, ClientRequest::Builder
import conflux.net.client;        // HttpClient, HttpClientOptions, ClientResponse, ClientResult
import conflux.net.async_client;  // async_blocking_send, async_send
```

All public types live in namespace `conflux::http`.

## Quick start

```cpp
using namespace conflux::http;

HttpClient client{};
auto result = client.blocking_send(
    ClientRequest::get("https://api.example.com/v1/ping")
        .accept_json()
        .bearer("eyJhbGc...")
        .timeouts({.first_byte = std::chrono::seconds{2}})
        .build());

if (!result) {
    std::println(std::cerr, "{}: {}", static_cast<int>(result.error().kind), result.error().message);
    return 1;
}
auto const &resp = *result;
std::println("{} {}", resp.head.status, resp.head.status_text);
std::println("ct={}", resp.head.headers["content-type"]);
std::println("body bytes={}", resp.body.size());
```

The `.build()` is optional — `Builder &&` converts implicitly to `ClientRequest`.

### Fallible request setup

Use the free `try_get` / `try_post` / `try_put` / `try_patch` / `try_del` / `try_head` helpers when URLs come from config or user input and setup should not throw. They parse the URL once, return the same fluent builder on success, and expose `UrlError` directly on failure.

```cpp
auto req_builder = try_get(configured_url);
if (!req_builder) {
    std::println(std::cerr, "bad URL: {}", req_builder.error().message);
    return 1;
}

auto req = std::move(*req_builder).accept_json().build();
```

For method strings computed at runtime, use `try_method(method, url)` for the builder or `try_request(method, url)` for the final request value. Existing `ClientRequest::get/post/...` factories keep the throwing behavior for literal URLs and compact examples.

## Public types

### `Url`

```cpp
struct Url {
    std::string scheme;          // "http" | "https" — lowercased
    std::string host;            // includes brackets for IPv6 ("[::1]")
    u16         port{80};        // defaults: 80 (http), 443 (https)
    std::string path{"/"};
    std::string query;           // raw, no leading '?'
    bool        query_present{false};

    static std::expected<Url, UrlError> parse(std::string_view input);
    bool has_query() const noexcept;
    bool uses_default_port() const noexcept;
    std::size_t origin_form_target_size() const noexcept;
    void append_origin_form_target(std::string& out) const;
    std::size_t host_header_value_size(std::string_view override_host = {}) const noexcept;
    void append_host_header_value(std::string& out, std::string_view override_host = {}) const;
    std::string str() const;
    void set_query_param(std::string_view name, std::string_view value); // percent-encodes
};
```

Parse contract:
- Empty or > 8192 bytes → `UrlError`.
- Missing `://` or scheme not `http`/`https` → `UrlError`.
- IPv6 literals must be bracketed (`http://[::1]:8080/`).
- Malformed IP literals, unbracketed IPv6, invalid registered-name characters,
  and userinfo are rejected during parsing. Fallible setup reports `UrlError`
  before a request can reach the transport.
- `port == 0` → `invalid_port`.
- An empty port component uses the scheme default (`http://example.com:/` uses port 80).
- Empty path defaults to `/`.
- Query presence is preserved: `/path` and `/path?` remain distinct in rendering,
  request targets, and redirect resolution. `has_query()` is true for an explicit
  delimiter or a nonempty `query`; setting a query parameter marks it present.
- Percent-encoded ASCII registered host names are decoded before DNS, TLS, and
  connection pooling. Escaped authority delimiters, controls, malformed escapes, and
  non-ASCII host names return `invalid_host`. Supply internationalized domains as
  ASCII ACE (`xn--...`) names; Conflux does not perform IDNA conversion.
- Manually assembled `Url` values must already have an ASCII host without URI
  escapes. Client sends reject unsupported host representations before DNS.

### `HttpFields`

Case-insensitive (when constructed with `true`) ordered field map. Used for both request headers and response headers. Vector-backed with linear lookup — `set()` collapses duplicates, `append()` keeps them, `values(name)` returns all.

```cpp
HttpFields h{true};
h.set("Accept", "application/json");
auto v = h["accept"];                 // "application/json", empty view if absent
```

### `HttpTimeouts`

```cpp
struct HttpTimeouts {
    std::chrono::milliseconds resolve       {5'000};
    std::chrono::milliseconds connect       {5'000};
    std::chrono::milliseconds tls           {5'000};
    std::chrono::milliseconds write         {30'000};
    std::chrono::milliseconds first_byte    {30'000};
    std::chrono::milliseconds between_bytes {30'000};
};
```

`<= 0` means indefinite. Blocking connect, TLS, write, and per-read body budgets round up to whole seconds; response-header deadlines and async budgets retain millisecond precision. All request writes share one deadline across headers, body, and partial sends. `between_bytes` bounds async response-body receive as one body deadline after headers are parsed, not as a fresh budget for every fragment. `resolve` is advisory for the blocking client when it falls back to `getaddrinfo`, which honors only the global resolver timeout, not this field.

### `HttpError` & `HttpErrorKind`

```cpp
enum class HttpErrorKind : u8 {
    dns, connect, tls, write, read, timeout,
    protocol, header_too_large, body_too_large,
    decompression, redirect_limit,
};

enum class HttpPhase : u8 {
    resolve, connect, tls, write, first_byte, between_bytes,
};

struct HttpError {
    HttpErrorKind kind{HttpErrorKind::protocol};
    HttpPhase     phase{};
    int           os_errno{0};      // populated for dns/connect/write/read
    int           tls_alert{0};     // OpenSSL ERR_GET_REASON when kind == tls
    std::string   verify_reason;    // X509 verify failure string when applicable
    std::string   message;
};
```

`decompression` is reserved for Phase 2 — Phase 1 does not auto-decode `Content-Encoding`. `redirect_limit` is used when redirect following exhausts `max_redirects`.

### Timeout and I/O classification

Use `HttpError::phase` to decide where a failure happened, and use
`HttpError::kind` to decide whether it was a deadline, OS I/O failure, protocol
failure, or TLS failure.

- Blocking client deadline expiry for response header wait returns
  `HttpErrorKind::timeout` with `phase == HttpPhase::first_byte` and
  `os_errno == 0`.
- Blocking client write/read syscall failures return `HttpErrorKind::write` or
  `HttpErrorKind::read` with the matching phase and `os_errno` from the failed
  operation.
- Async socket deadline/cancellation paths can surface as `HttpErrorKind::read`
  or `HttpErrorKind::write` with the matching phase and `os_errno == 0` when the
  underlying coroutine reports a deadline-style failure rather than an OS errno.
- `os_errno == 0` means the failure is framework-classified, timeout/deadline,
  cancellation, protocol, or TLS state. Do not treat it as errno success.

Async response receive errors use timeout wording only for `ETIMEDOUT`. Other
I/O failures name the header or body receive operation and include the actual
system error; `kind`, `phase`, and `os_errno` retain their existing classification.

For retry policy, prefer phase-based decisions: retry connect/first-byte
timeouts only when the request is idempotent or explicitly replayable; retry
between-byte read failures only when the application can discard the partial
body and safely repeat the request.

### `HttpTelemetry`

```cpp
struct HttpTelemetry {
    std::chrono::nanoseconds dns, connect, tls, ttfb, body;
    std::optional<std::chrono::nanoseconds> pool_wait;   // blocking pool lookup

    u64  bytes_sent, bytes_received;                     // wire bytes incl. headers
    bool reused_connection{false};                       // blocking pool checkout
    std::string negotiated_protocol;                     // "https/1.1" or empty
    std::string tls_cipher, tls_version;
    bool tls_verified{false};                            // true iff verify_peer && handshake passed
    std::string peer_addr;                               // "ip:port" or "[ip6]:port"
    std::optional<std::string> decoded_encoding;         // reserved; no auto-decode yet
};
```

Always populated on success. On failure the partial telemetry is **not** returned — only `HttpError`.

Both client lanes record `peer_addr` for the connected endpoint. `ttfb` covers
waiting for the final response header block, including informational responses.
`body` covers the remaining body reception after parsing those headers and
excludes connection shutdown. Bytes buffered with the headers can make this
phase very short.

### `ClientResponse`

```cpp
struct ClientResponseHead {
    int                       status{502};
    std::string               status_text{"Bad Gateway"};
    HttpFields                headers{true};         // case-insensitive
    std::vector<std::string>  set_cookies;            // raw Set-Cookie values, in order
    std::string_view          version{"HTTP/1.1"};
};

struct ClientResponse {
    ClientResponseHead head;
    std::string      body;           // already de-chunked / fully assembled
    HttpTelemetry    telemetry;
};

using ClientResult = std::expected<ClientResponse, HttpError>;

using ClientBodyChunkSink = std::function<bool(std::string_view)>;

struct ClientStreamResponse {
    ClientResponseHead head;
    HttpTelemetry      telemetry;
};

using ClientStreamResult = std::expected<ClientStreamResponse, HttpError>;
```

`head.version` is a literal-backed view of the received `HTTP/1.0` or
`HTTP/1.1` version, including streaming responses. It remains valid after
the response storage moves.

Header rules on the response:
- All hop-by-hop headers (`connection`, `keep-alive`, `proxy-connection`, `te`, `trailer`, `trailers`, `transfer-encoding`, `upgrade`, `proxy-authenticate`, `proxy-authorization`) are **stripped** before being placed in `headers`.
- `Set-Cookie` values are **never** in `headers` — they are split into `set_cookies` in arrival order.
- `Content-Length` is retained in `headers`; `Transfer-Encoding` is consumed by the transport and stripped.
- `body` is fully decoded: chunked transfer is de-chunked, `Content-Length` body is read to length, EOF-delimited body is read to socket close.

Body for `HEAD` is always empty even if the server sends one.

## `ClientRequest`

Immutable value object. Construct via `ClientRequest::<verb>(url)` factories that return a `Builder`.

```cpp
class ClientRequest {
public:
    static Builder get   (std::string_view url);
    static Builder post  (std::string_view url);
    static Builder put   (std::string_view url);
    static Builder patch (std::string_view url);
    static Builder del   (std::string_view url);
    static Builder head  (std::string_view url);
    static Builder method(std::string_view m, std::string_view url);

    // Fallible free-function equivalents in namespace conflux::http:
    // try_get/try_post/try_put/try_patch/try_del/try_head/try_method/try_request

    std::string_view method()    const noexcept;
    Url const &      url()       const noexcept;
    HttpFields const &headers()  const noexcept;
    std::string const &body()    const noexcept;
    HttpTimeouts     timeouts()  const noexcept;
    bool             verify_peer() const noexcept;
    std::string_view server_name() const noexcept;
    int              max_redirects() const noexcept;
};
```

The factories **throw `std::invalid_argument`** if the URL fails to parse. For fallible construction, parse `Url::parse` first and pass the result via `.url(Url)`. Both typed URL builder entry points normalize the scheme to lowercase. Clients validate the scheme, port, host, request-target form, and wire fields before resolving or connecting; invalid constructed URLs return a protocol error.

### `ClientRequest::Builder`

Chained, supports both lvalue (`Builder &`) and rvalue (`Builder &&`) overloads — chaining off a temporary works without dangling. Implicitly convertible to `ClientRequest` on rvalue, or call `.build() &&`.

URL / verb:
```cpp
.method(sv) .url(sv) .url(Url)
.query(name, value)
.query_params(HttpFields const &)
```

Headers:
```cpp
.header(name, value)
.headers(HttpFields)            // merges, last-wins per name
.bearer(token)                  // Authorization: Bearer <token>
.basic(user, pass)              // Authorization: Basic <base64>
.user_agent(sv) .accept(sv) .accept_json()
.content_type(sv)
.if_match(etag) .if_none_match(etag)
.if_modified_since(time_point) .if_unmodified_since(time_point)
```

Body (debug builds assert that body is set at most once unless `clear_body()` is called between):
```cpp
.body(std::string)              // takes ownership
.body_view(std::string_view)    // copies into request
.body_form(HttpFields)          // sets Content-Type: application/x-www-form-urlencoded
.body_json_raw(std::string)     // sets Content-Type: application/json
.clear_body()
```

JSON request-body serialization lives in optional HTTP JSON modules instead of
`ClientRequest::Builder`, so `conflux.net.http.request` stays free of a JSON
module dependency. Reusable/framework code should use the provider-explicit
`conflux.net.http.json` helpers; app code can import the native convenience edge
when it intentionally chooses the current `conflux.json` adapter:

```cpp
import conflux.net.http.json;

auto b = ClientRequest::post("https://example.test/submit");
conflux::http::codec::json::set_body_with<CustomProvider>(b, value);
auto req = std::move(b).build();
```

```cpp
import conflux.net.http.native_json;

auto b = ClientRequest::post("https://example.test/submit");
conflux::http::codec::json::set_body(b, doc);
auto req = std::move(b).build();
```

Execution policy: `.timeouts()` overrides the entire timeout set, including values equal to the built-in defaults. Without it, requests inherit the client defaults. Redirects preserve whether the override was supplied.
```cpp
.timeouts(HttpTimeouts)
.follow_redirects(int max = 10) .disable_redirects()
.verify_peer(bool)
.server_name(sv)                 // SNI override; defaults to URL host
```

## `HttpClient`

```cpp
struct HttpClientOptions {
    HttpTimeouts default_timeouts;
    bool         verify_peer{true};
    std::string  ca_bundle_path;                 // empty → OpenSSL default paths
    std::size_t  max_header_bytes   {64 * 1024};
    std::size_t  max_body_bytes     {16 * 1024 * 1024};
    std::size_t  max_buffered_bytes {4 * 1024 * 1024}; // caps transient dechunk buffering
    bool         reuse_connections  {true};
    std::size_t  max_idle_connections {8};
    std::chrono::milliseconds idle_connection_timeout {30000};
    HttpFields   default_headers;                // merged into every request, request wins
    std::vector<std::string> extra_redirect_sensitive_headers;
    void*        resolver{nullptr};              // conflux::net::dns::Resolver*, optional
};

class HttpClient {
public:
    explicit HttpClient(HttpClientOptions opts = {});
    HttpClientOptions const &options() const noexcept;
    ClientResult blocking_send(ClientRequest const& req) const;
    ClientStreamResult blocking_send_streaming(
        ClientRequest const& req,
        ClientBodyChunkSink sink) const;
};
```

`max_buffered_bytes` limits transient buffering while dechunking responses in
the blocking and async clients. It is not a streaming or backpressure API; the
response body is still materialized subject to `max_body_bytes`.

Cross-origin redirects strip `Authorization`, `Proxy-Authorization`, `Cookie`,
`X-Api-Key`, `X-Api-Token`, `X-Auth-Token`, and `X-CSRF-Token` from both
request-local and default headers. Add application-specific credential header
names to `extra_redirect_sensitive_headers`; matching is case-insensitive.

### `blocking_send` contract

Sequence:
1. **DNS** — uses `opts.resolver` (`conflux::net::dns::Resolver*`) when provided; otherwise uses `getaddrinfo(AF_UNSPEC, SOCK_STREAM)`. Tries addresses until one connects or the connect deadline expires.
2. **Connect** — non-blocking + `poll(POLLOUT)` honoring one `timeouts.connect` deadline across staggered address attempts. A pending attempt remains active while another address starts after 250 ms; the alternate address family is tried second when available. Successful connections cancel remaining attempts. Records `peer_addr` in telemetry.
3. **TLS handshake** (https only) — `SSL_connect` honoring `timeouts.tls`. SNI from `.server_name()` else URL host. Hostname verification on when `verify_peer && opts.verify_peer`. Builds a fresh `TlsContext` per new connection — no session cache.
4. **Send** — request line + merged headers (`opts.default_headers` first, then request, request wins). Skips caller-supplied hop-by-hop and `Content-Length` headers, including defaults. `Host` is regenerated from the URL unless explicitly set on the request (used by the proxy's `preserve_host` option). Emits `Connection: keep-alive` when the blocking pool is enabled and `Connection: close` otherwise, plus one `Content-Length` calculated from a non-empty body. Exact `POST`, `PUT`, and `PATCH` methods also send `Content-Length: 0` when their body is empty; other methods omit the field for empty bodies. No `Transfer-Encoding: chunked` is sent.
5. **Receive headers** — read until `\r\n\r\n`, adding 4096 bytes of read-ahead to `opts.max_header_bytes` with the read budget saturating at `SIZE_MAX`. Header validation still enforces the configured header cap. This applies to blocking, streaming, and async response-head reads, including retries after informational responses. Records `ttfb`. Informational `100`, `102`, and `103` responses are consumed until a final response arrives; `101` remains the protocol-switch response.
6. **Parse status + headers** — requires HTTP/1.0 or HTTP/1.1, an exact three-digit status, valid header syntax, and a supported transfer coding. The client decodes only a single final `chunked` transfer coding and rejects other codings or ordering. It drops hop-by-hop fields, separates `Set-Cookie`, and captures `Content-Length` / `Transfer-Encoding`.
7. **Receive body** — chunked → de-chunk; `Content-Length` → read exact; otherwise → read to EOF. Capped at `opts.max_body_bytes` regardless of mode; async receive also enforces `timeouts.between_bytes` as one body deadline after headers.
8. **Settle the connection** — return an eligible self-delimited HTTP/1.1 connection to the bounded idle pool; otherwise close it.

Method-specific:
- `HEAD`, `1xx`, `204`, and `304` skip body receive; final `body` is empty.
- CONNECT tunnels are unsupported; requests return a protocol error before DNS resolution or connection establishment.

The body limit applies to received payload, including bytes delivered with the
headers. Representation lengths advertised by HEAD or 304 responses do not
consume this limit. EOF-delimited responses succeed only on a clean transport
close; a timeout or failed read returns an error in buffered and streaming mode.
IPv6 brackets are retained in HTTP authorities and removed for resolution and
certificate checks. Numeric IP addresses are verified as IP identities and are
not sent as SNI names.

Blocking TLS operations try OpenSSL before waiting for socket readiness, so
buffered plaintext is consumed immediately. Handshake retries share one absolute
deadline and wait for the direction requested by OpenSSL.
`TlsStream::read_some_status` distinguishes data, clean EOF, timeout, and error;
its optional `max_bytes` bounds the read to a remaining body length. The boolean
`read_some` reports whether data was read.

The blocking pool is shared by copies of one `HttpClient` and synchronized for
concurrent callers. Its key contains scheme, host, port, effective TLS server
name, and peer-verification policy. Reuse requires HTTP/1.1 without
`Connection: close` (or explicit HTTP/1.0 keep-alive) and a complete
`Content-Length`, chunked, `HEAD`, `204`, or `304` response boundary.
EOF-delimited, upgraded, malformed, interrupted, and over-read responses are
closed instead of pooled. Idle sockets are probed before checkout and removed
after `idle_connection_timeout`; the oldest idle entry is closed when
`max_idle_connections` is reached. Set `reuse_connections = false`, set the
idle count to zero, or use a non-positive idle timeout to disable pooling.

`HttpTelemetry::reused_connection` identifies a checkout from the pool and
`pool_wait` records time spent checking the synchronized idle pool. DNS,
connect, and TLS timing remain zero for a reused request.

Use `blocking_send(...)` for caller-thread socket/poll/TLS I/O.

### `blocking_send_streaming` contract

`blocking_send_streaming(req, sink)` uses the same blocking HTTP/1.1 transport
but sends de-chunked body bytes to `sink(std::string_view)` as they arrive
instead of storing them in `ClientResponse::body`.

```cpp
HttpClient client{};
std::string rendered;

auto response = client.blocking_send_streaming(
    ClientRequest::get("http://127.0.0.1:8080/events").build(),
    [&](std::string_view chunk) {
        rendered.append(chunk);
        return true;
    });
```

The sink view is valid only for the callback duration. Return `true` to keep
reading. Returning `false` stops the transfer and reports a `HttpErrorKind::read`
failure with `phase == HttpPhase::between_bytes`.

The method still enforces `max_header_bytes`, `max_body_bytes`, and
`max_buffered_bytes`. For `Transfer-Encoding: chunked`, chunks passed to the sink
are decoded body bytes, not wire chunk frames. For `HEAD`, the sink is not called.

Automatic redirect following is intentionally not part of this streaming entry
point yet; redirect bodies would otherwise be indistinguishable from the final
response body at the sink. Callers that need redirects should resolve them before
opening a streaming response.

### Error mapping

| Failure | `kind` | `phase` | populated |
|---|---|---|---|
| configured resolver / `getaddrinfo` returns an error or no addresses | `dns` | `resolve` | — |
| All addresses fail to `connect` | `connect` | `connect` | `os_errno` |
| TLS context construction fails | `tls` | `tls` | `message` |
| TLS handshake fails | `tls` | `tls` | `tls_alert`, `verify_reason` (when verify failed) |
| Invalid outgoing URL, method, target, Host, or header field | `protocol` | `write` | `message` |
| `send` fails | `write` | `write` | `os_errno` |
| Headers exceed cap or no `\r\n\r\n` arrived | `header_too_large` / `protocol` | `first_byte` | `message` |
| Status line malformed / non-numeric / out of `[100,599]` | `protocol` | `first_byte` | `message` |
| Invalid response field or framing, or too many informational responses | `protocol` | `first_byte` | `message` |
| Advertised Content-Length exceeds `max_body_bytes` for a response with a body | `body_too_large` | `first_byte` | `message` |
| Received body exceeds `max_body_bytes` | `body_too_large` | `between_bytes` | `message` |
| Chunked decode invalid or `recv` failed mid-body | `read` (or `protocol`) | `between_bytes` | `os_errno` |
| Redirect limit exhausted or followed redirect URL is invalid, including absolute and network-path references | `redirect_limit` / `protocol` | `first_byte` | `message` |

Outgoing wire validation uses `write` for request preparation even before socket I/O. Response-head validation uses `first_byte`, including nested Content-Length parsing failures. These validation errors leave `os_errno` at zero.

Body processing uses `between_bytes`, including body-limit failures in buffered and streaming responses. Redirect decisions use `first_byte` because they depend on the received response head. Body-limit and redirect validation errors leave `os_errno` at zero.

Timeout errors identify the waiting phase. Blocking header and body read deadlines use `HttpErrorKind::timeout`; write failures and async I/O errors retain their phase-specific kind and report `ETIMEDOUT` in `os_errno`.

## Chunked decoding

Standalone chunked-body parsing now lives in `conflux.net.http_server_helpers`.
Import that module and call `conflux::http::decode_chunked(...)` or `conflux::http::decode_chunked_incremental(...)` when you need to process already-received chunked data outside the client transport.

## What this client does NOT do (yet)

Anything that depends on a later client phase:
- **No async connection pool** — caller-owned `SocketTaskRing` and
  `UringExecutor` requests remain one-shot because a pooled socket cannot move
  between unrelated ring owners. Blocking and async clients therefore have
  intentionally different reuse behavior.
- **No HTTP/2 or HTTP/3** — server-side modules exist but the client speaks HTTP/1.1 only. `negotiated_protocol` is hard-coded to `"https/1.1"` for TLS responses.
- **No content-coding decode** — `gzip`/`br`/`zstd` bodies arrive un-inflated. Caller must decode (the `conflux.net.compress` module is server-side).
- **No request streaming / chunked send** — body is buffered in full; no `Transfer-Encoding` on the wire.
- **No proxy support on the client itself** — `src/net/proxy.cxx` is a *server-side* reverse-proxy handler that uses `HttpClient` internally; it is not an HTTP-proxy client.
- **No cookie jar** — `Set-Cookie` is captured in `head.set_cookies` for inspection only.
- **No retry / backoff.**

## Threading

`HttpClient` is cheap and copyable. Copies share a synchronized bounded idle
connection pool; an active connection belongs exclusively to the caller that
checked it out. `blocking_send` and `blocking_send_streaming` are reentrant and
may be called from multiple threads. The blocking transport waits on the caller
thread for `poll`/socket/TLS I/O.

## TLS contract

- HTTPS support is enabled only when `CONFLUX_HAS_TLS=1` for the client target. In builds without TLS support, the HTTP client still builds and plain `http://` requests work, but any `https://` request fails with `kind == tls`, `message == "TLS not available (built without TLS)"`.
- `verify_peer == true` is the default. Verification uses either `opts.ca_bundle_path` or OpenSSL's default trust store.
- SNI and hostname verification both target `request.server_name()` if set, else `url.host`. To talk to a server whose certificate names a host that differs from the IP you're dialing, set both `.url("https://10.0.0.5/...")` and `.server_name("api.internal")`.
- `tls_cipher` / `tls_version` / `tls_verified` and `negotiated_protocol` describe the terminal redirect hop. Durations and byte counters aggregate all hops; a terminal plain HTTP connection has empty TLS identity fields and `tls_verified == false`.

## Limits & defaults summary

| Knob | Default | Hard cap |
|---|---|---|
| `max_header_bytes` | 64 KiB | option-controlled |
| `max_body_bytes` | 16 MiB | option-controlled |
| `max_idle_connections` | 8 | option-controlled |
| `idle_connection_timeout` | 30 s | option-controlled |
| URL length | — | 8192 bytes (`Url::parse`) |
| receive buffer per `recv` | 4096 | hard-coded |
| connect/tls/resolve timeout | 5 s | option-controlled |
| write/first-byte/between-bytes timeout | 30 s | option-controlled |

## Async client (`async_send`)

**Module:** `conflux.net.async_client` — not re-exported from `conflux.net.http`.

```cpp
import conflux.net.http.client;
import conflux.net.async_client;

struct AsyncClientRunOptions {
    unsigned ring_entries = 256;
};

[[nodiscard]] ClientResult
conflux::http::async_blocking_send(
    HttpClient const& client,
    ClientRequest const& req,
    AsyncClientRunOptions opts = {});

[[nodiscard]] ClientResult
conflux::http::async_blocking_send(
    HttpClient const& client,
    ClientRequest&& req,
    AsyncClientRunOptions opts = {});

[[nodiscard]] conflux::work::root::Task<ClientResult>
conflux::http::async_send(
    HttpClient const& client,
    SocketTaskRing&   ring,
    ClientRequest const& req);

[[nodiscard]] conflux::work::root::Task<ClientResult>
conflux::http::async_send(
    HttpClient const& client,
    RequestRingRef ring,
    ClientRequest const& req);
```

Use `async_blocking_send(...)` when a caller wants the async transport behavior
without manually creating a `SocketTaskRing`. It blocks the caller while it owns
and pumps a temporary io_uring ring, returns `ClientResult`, and accepts both
lvalue and temporary `ClientRequest` values without casts. Request phase
deadlines still come from `ClientRequest::timeouts()`.

If temporary ring initialization fails, `async_blocking_send(...)` returns
`ClientResult` with `kind == protocol`, `phase == connect`, `os_errno` set to
the positive errno value, and a message naming `io_uring_queue_init`. Runtime
pump failures are also converted to `ClientResult` protocol errors; programmer
errors such as invalid request construction can still throw before the helper is
called.

Runs on the caller's `SocketTaskRing`. The `client`, `ring`, and `req` must all
outlive the coroutine; do not destroy them while the task is suspended.
Cancellation is routed through `SocketTaskRing` and is best effort for
already-submitted DNS, connect, TLS, write, and read work. Once `async_send`
has produced a terminal `ClientResult` or error, later cancellation does not
rewrite that result.

The `RequestRingRef` overload accepts `RequestContext::ring`. An empty reference
returns an already completed `Task<ClientResult>` containing an error with
`kind == HttpErrorKind::protocol`, `phase == HttpPhase::connect`, `os_errno == 0`,
and message `async HTTP client request ring is unavailable`. It performs no DNS
or transport work. HTTP/1 and HTTP/2 context routes provide a request ring;
HTTP/3 context routes currently provide an empty reference. HTTP/3 handlers can
use the existing `async_send` overload with an explicitly supplied, caller-owned
`UringExecutor` for outbound requests.

**Features:**

- HTTP and HTTPS (async TLS via `TcpTlsStream` with memory BIOs, deadline-aware handshake/read/write; TLS request writes retain one absolute deadline across drains and retries, and nonpositive receive timeouts remain indefinite)
- Happy Eyeballs (RFC 8305 v1): `staggered_parallel_connect` with 250 ms stagger, 10 ms fast-fail poll
- Write timeout: `submit_send_timeout_borrowed` (linked SQE + timeout)
- Cancellation-safe close: `CloseState` shields close SQE from outer cancel

**Limitations vs `blocking_send`:**

| Feature | `blocking_send` | `async_send` |
|---|---|---|
| HTTP/1.1 | Yes | Yes |
| HTTPS / TLS | Yes | Yes (via `TcpTlsStream`) |
| Happy Eyeballs | Yes (250 ms stagger) | Yes (RFC 8305 stagger) |
| Connection pool | Yes, bounded HTTP/1.1 idle pool | No |
| Redirect following | Yes | Yes |
| Content-encoding decode | No | No |
| Write timeout | Yes | Yes (linked SQE) |
| Cancellation | N/A | Via `SocketTaskRing` cancel |

Error kinds, `ClientResult`, and `ClientResponse` shapes are identical to `blocking_send`.

### Server context-route dispatch and client calls

Context routes are server-side. They use `Request` / `Response` and live
on the server import surface. Use this shape when a route needs the ring context
to call `async_send` without blocking the HTTP ring thread.

```cpp
import conflux.http;
import conflux.net.async_client;

using ContextHandler =
    CloneableFunction<root::Task<Response>(RequestView const&, RequestContext const&)>;

Router& Router::get_context(std::string_view path, F&& handler);
std::optional<Response>
Router::dispatch_context(RequestView const&, RequestContext const&);
```

Use `dispatch_context(...)` because the function returns an optional response immediately and
represents context/deferred route probing, not an awaitable async operation.

## Stability

Blocking and async surfaces stable. Both support HTTP and HTTPS.

Remaining transport gaps:
- async pooled connections / keep-alive across caller-owned ring contexts
- content-coding decode (gzip/br/zstd bodies arrive raw)
- JSON document request-body helpers are free functions in `conflux.net.http.json`; there is intentionally no `body_json(NodeRef)` member on `ClientRequest::Builder`. The helpers are provider-boundary based, so framework-facing code should not call `Document::dump()` directly.

Builder/Request/Response/Telemetry/Error shapes are not expected to change.

A TLS server-name override is retained across same-origin redirects and cleared for redirects to another origin. The redirected URL supplies the new TLS identity.

A 303 redirect drops the request body and its content metadata from both request headers and client defaults. These defaults remain cleared for later hops in that redirect chain. A 307 or 308 redirect retains the method, body, and content metadata.

HTTP/1 response parsers reject status codes outside 100–599 as protocol errors.

Both clients apply one precise `first_byte` deadline across all response-header fragments and informational responses. Blocking TLS request headers and body share one write deadline, which successful partial writes do not renew.

Resolved redirect URLs are validated before request construction; oversized relative redirects return a protocol error through `ClientResult`. Async phase deadlines saturate at the clock maximum for very large positive budgets, and nonpositive DNS resolve budgets remain indefinite.

Blocking TLS socket writes suppress SIGPIPE per write without changing process signal handlers, including TLS records emitted during handshake, reads, and shutdown. Blocking buffered and streaming response body deadlines report `HttpErrorKind::timeout` for fixed-length, chunked, and EOF framing.
