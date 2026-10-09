# conflux HTTP Server API Reference

**Module:** `conflux.http` (first-contact facade; `conflux.net.http.server` remains the lower-level server surface)
**Namespace:** `conflux::http`

---

## Quick start

```cpp
import conflux;
import std;

namespace http = conflux::http;

int main() {
    auto app = http::app();
    app.get("/hello", [](http::RequestView const&) {
        return http::text("hello world");
    });

    return http::exit_code(std::move(app).run({.port = 8080}));
}
```

Use `http::App` for first-contact routes, middleware, WebSocket/SSE, static file
registration, validation, setup, and `run()`. Raw `Router` and
`conflux::http::HttpServer` ownership are lower-level escape hatches for
integrations that need to bypass the app facade.

For request/response copy costs, borrow lifetimes, coroutine ownership rules,
and zero-copy caveats, see [`cost-lifetime-model.md`](cost-lifetime-model.md).

---

## Fallible setup factories

The `App` facade exposes `prepare_server()`, `try_server()`, and `try_run()` so
setup errors can be reported as values. These paths validate app state,
configuration, route metadata, static mounts, and fail-fast capability issues
before constructing the server.

```cpp
auto status = std::move(app).try_run({.port = 8080});
if (!status) {
    std::println(std::cerr, "server setup failed: {}", status.error());
    return 1;
}
return static_cast<int>(*status);
```

`try_config_from_ini(path)` provides the same value-returning style for config load/parse errors. `config_from_ini_checked(path)` remains as the older expected-returning spelling, and `config_from_ini(path)` throws `std::runtime_error` on failure.

### Lower-level server ownership

`conflux::http::HttpServer` construction can allocate eventfds and initialize
TLS contexts before `run()`. Use raw `Router` + `HttpServer::try_create` when an
integration owns routing outside `App` and still wants setup errors as values.

```cpp
auto server = conflux::http::HttpServer::try_create(cfg, std::move(router));
if (!server) {
    std::println(std::cerr, "server setup failed: {}", server.error());
    return 1;
}
return static_cast<int>((*server)->run());
```

### App facade passthroughs

`http::App` keeps the route-registration APIs commonly needed before handing
ownership to `try_server()` or `run()`. Use `app.add(method, path, handler)` for
custom HTTP methods, ordinary verbs for handlers that need request context,
`app.use(...)` for sync middleware, and `app.routes()` / `app.openapi_spec()`
for app-level metadata. Context handlers, async middleware, and the raw router
are extended escape hatches available after `import conflux.http.extended;`.

```cpp
app.add("REPORT", "/reports/{id}", [](http::RequestView const& req) {
    auto id = req.param_as<std::string>("id");
    if (!id) return http::text(id.error().message, 400);
    return http::text(*id);
});

auto routes = app.routes();
```

---

## Server Metrics

`conflux::http::HttpServer::metrics()` returns a passive snapshot of counters accumulated by all
rings. Counter publication is synchronized and the snapshot may be collected
while ring threads are active.

```cpp
struct SendZcMetrics {
    u64 attempts;
    u64 plain_attempts;
    u64 mapped_attempts;
    u64 bytes_requested;
    u64 bytes_sent;
    u64 notifications;
    u64 copied_notifications;
    u64 sends_without_notification;
    u64 errors_enomem;
    u64 errors_other;
    u64 fallback_regular_send;
    u64 tls_bypass;
    u64 tls_bypass_bytes;
    u64 adaptive_disable_count;
};

enum class HttpRejectReason : u8 {
    none,
    malformed_request,
    request_line_too_large,
    header_line_too_large,
    header_block_too_large,
    too_many_headers,
    missing_host,
    duplicate_host,
    malformed_content_length,
    duplicate_content_length,
    content_length_with_transfer_encoding,
    unsupported_transfer_encoding,
    invalid_transfer_encoding,
    invalid_chunk,
    body_too_large,
    expectation_failed,
    header_timeout,
    body_timeout,
};

string_view reject_reason_code(HttpRejectReason) noexcept;
int reject_reason_status(HttpRejectReason) noexcept;
string_view reject_reason_detail(HttpRejectReason) noexcept;

struct HttpRejectionMetrics {
    u64 malformed_request;
    u64 request_line_too_large;
    u64 header_line_too_large;
    u64 header_block_too_large;
    u64 too_many_headers;
    u64 missing_host;
    u64 duplicate_host;
    u64 malformed_content_length;
    u64 duplicate_content_length;
    u64 content_length_with_transfer_encoding;
    u64 unsupported_transfer_encoding;
    u64 invalid_transfer_encoding;
    u64 invalid_chunk;
    u64 body_too_large;
    u64 expectation_failed;
    u64 header_timeout;
    u64 body_timeout;
};

struct HttpServerMetrics {
    u64 sq_dropped;
    u64 cq_overflow;
    u64 accepted_direct_failures;
    u64 zc_notifications_pending;
    u64 recv_bundle_cqes;
    u64 recv_bundle_slices;
    u64 recv_bundle_bytes;
    SendZcMetrics send_zc;
    HttpRejectionMetrics rejections;
    HttpPressureMetrics pressure;
};

HttpServerMetrics conflux::http::HttpServer::metrics() const noexcept;
```

The snapshot covers io_uring pressure (`sq_dropped`, `cq_overflow`), direct-accept
fallbacks, pending SEND_ZC notifications, recv-bundle effectiveness, and SEND_ZC
usage/copy/error/adaptive-disable counters. `plain_attempts` and
`mapped_attempts` split successful SEND_ZC submission attempts by response source.
`fallback_regular_send` counts failed SEND_ZC submissions that fell back to the
regular send path. `tls_bypass` / `tls_bypass_bytes` count large TLS responses
that crossed the SEND_ZC threshold but intentionally used the TLS send path
instead of SEND_ZC, so benchmark runs can separate copy-notification behavior
from TLS-incompatible fallback policy.

Pressure counters live under `HttpServerMetrics::pressure`:

```cpp
struct HttpPressureMetrics {
    u64 accept_rejected;
    u64 connections_closed_for_pressure;
    u64 response_backpressure_events;
    u64 sse_dropped_newest;
    u64 sse_dropped_oldest;
    u64 sse_disconnected_for_pressure;
    u64 websocket_closed_for_pressure;
    u64 drain_started;
    u64 drain_deadline_hit;
    u64 drain_forced_close;
};
```

The snapshot currently covers server-owned drain/accept/WebSocket pressure
directly. Application-owned SSE channels expose per-channel pressure counters
through `SseChannel::pressure_metrics()`; aggregate those in application metrics
when channels are created outside the server.

`conflux.net.metrics` also exposes
`format_pressure_metrics_prometheus(HttpPressureMetrics const&)` for apps that
want to append server pressure counters to an existing Prometheus response.

HTTP/1 parser and dispatch rejections increment passive server counters under
`HttpServerMetrics::rejections`; they are server metrics, not middleware
metrics, and do not require installing application middleware. Classified
HTTP/1 rejection responses use `application/problem+json` with stable
snake-case `code` strings and non-sensitive `detail` text.

| Reason | Status | Counter |
|---|---:|---|
| `malformed_request` | 400 | `rejections.malformed_request` |
| `request_line_too_large` | 414 | `rejections.request_line_too_large` |
| `header_line_too_large` | 431 | `rejections.header_line_too_large` |
| `header_block_too_large` | 431 | `rejections.header_block_too_large` |
| `too_many_headers` | 431 | `rejections.too_many_headers` |
| `missing_host` | 400 | `rejections.missing_host` |
| `duplicate_host` | 400 | `rejections.duplicate_host` |
| `malformed_content_length` | 400 | `rejections.malformed_content_length` |
| `duplicate_content_length` | 400 | `rejections.duplicate_content_length` |
| `content_length_with_transfer_encoding` | 400 | `rejections.content_length_with_transfer_encoding` |
| `unsupported_transfer_encoding` | 400 | `rejections.unsupported_transfer_encoding` |
| `invalid_transfer_encoding` | 400 | `rejections.invalid_transfer_encoding` |
| `invalid_chunk` | 400 | `rejections.invalid_chunk` |
| `body_too_large` | 413 | `rejections.body_too_large` |
| `expectation_failed` | 417 | `rejections.expectation_failed` |
| `header_timeout` | 408 | `rejections.header_timeout` |
| `body_timeout` | 408 | `rejections.body_timeout` |

---

## Hardened request limits

`Config` defaults are bounded for web-facing use: 1 MiB request bodies, 30 s
request timeout, 10 s TLS/plain sniff timeout, 8 KiB request lines, 8 KiB
single header lines, 100 headers, 64 KiB aggregate header blocks, and 100000
chunked body chunks. The parser enforces request-line and header-line/count
limits incrementally, before a client has to send the final `\r\n\r\n` header
terminator.

INI configuration exposes these knobs in `[server]`:

```ini
max_body_size = 1048576
max_h2_buffered_body_bytes = 16777216
request_timeout_ms = 30000
tls_sniff_timeout_ms = 10000
max_request_line_size = 8192
max_header_line_size = 8192
max_headers = 100
max_header_block_size = 65536
max_chunks = 100000
max_parameter_fields = 1024
```

`max_h2_buffered_body_bytes` bounds aggregate buffered request payload bytes on
one HTTP/2 connection (16 MiB by default). The server resets a stream with
ENHANCE_YOUR_CALM when additional DATA would exceed this budget. Bytes retained
for deferred requests remain charged until their streams close; ordinary
synchronous requests release their charge after dispatch. Zero admits empty
bodies only. Streaming upload queues use their separate queue capacity.

HTTP/3 has a separate `[http3].max_body_size` knob; it defaults to the same
1 MiB cap as HTTP/1 request bodies. `[http3].max_buffered_body_bytes` bounds aggregate retained buffered request payload bytes per HTTP/3 connection (16 MiB by default). Additional DATA that exceeds this budget resets that stream with H3_EXCESSIVE_LOAD. Synchronous dispatch releases its charge; deferred requests remain charged until their streams close. Zero admits empty buffered bodies only; streaming upload queues retain their separate capacity limit. Mapped-file response readers retain the mapping and submit its window directly without a full file copy.

`Config::feature_fallback` controls how requested optional runtime features are
handled when host capabilities do not match the config:

- `fail_fast`: startup validation rejects explicit capability misses.
- `warn_and_fallback`: validation reports issues and the server uses supported
  paths.
- `silent_fallback`: supported paths are used without public warning.

First-contact code should start with `Config::public_server()` for web-facing
service defaults or `Config::development()` for local development. Advanced
presets are for deployments or measurement harnesses that explicitly own the
tradeoff; see [`configuration.md`](configuration.md) for the preset differences.

Use `Config::summary_redacted()` or `Config::to_json_redacted()` for effective
configuration diagnostics. Secret-like fields are redacted. `conflux::http::HttpServer` also
exposes `startup_report()` for pull-based startup diagnostics; the library does
not print this report by default.

---

## Server request and response types

The first-contact server namespace exposes the canonical request and response vocabulary:

- `http::Request` / `http::RequestView`: zero-copy request view for handlers and middleware;
- `http::OwnedRequest`: explicit owned copy for escaped request data;
- `http::Response`: server response builder/factory type;
- `http::RunStatus` / `http::ServerMetrics`: server run result and metric snapshot types.

```cpp
struct OwnedRequest {
    std::string method;
    std::string path;
    std::string query_string;
    std::string version;
    std::string remote_addr;
    bool        is_tls;
    HttpFields  params;
    HttpFields  headers;  // case-insensitive
    HttpFields  query;
    HttpFields  form;
    HttpFields  cookies;
    std::vector<UploadedFile> files;
    std::string body;
    bool query_present{false};

    bool has_query() const noexcept;
};

struct RequestView {
    std::string_view method;
    std::string_view path;
    std::string_view query_string;
    std::string_view version;
    std::string_view remote_addr;
    bool             is_tls;
    HttpFieldsView   params;
    HttpFieldsView   headers;
    HttpFieldsView   query;
    HttpFieldsView   form;
    HttpFieldsView   cookies;
    std::span<UploadedFile const> files;
    std::string_view body;
    bool query_present{false};

    bool has_query() const noexcept;
    OwnedRequest to_owned() const;
};

using Request = RequestView;
```

### `UploadedFile`

```cpp
struct UploadedFile {
    std::string_view name;          // form field name
    std::string_view filename;      // original filename from Content-Disposition
    std::string_view content_type;
    std::string_view data;          // file bytes (borrowed from request body)

    UploadedFile to_owned() const;  // copies all views into owned strings
};
```

`data` borrows from the request body. Unescaped file metadata also borrows from
the request body; metadata containing quoted-pair escapes is decoded into
file-owned strings while the payload remains borrowed. These views are valid
for the handler's lifetime. Call `to_owned()` to retain the complete file beyond
the handler return. A `filename` parameter identifies a file part even when its
value is empty.

### Query string and path parameters

`path` excludes the query. `query_string` preserves the raw query bytes without
the leading `?`, including ordering, duplicate keys, percent encoding, empty
values, and plus signs; `query` is the parsed convenience view. Reverse proxy
routes forward `query_string` unchanged. `query_present` records an explicit
query delimiter even when the raw query is empty. `has_query()` is true when
that flag is set or `query_string` is nonempty, distinguishing `/path?` from
`/path`. The positional `RequestView` constructor appends an optional
`bool query_present = false` argument after the body. Manually constructed
requests with an empty query and an explicit delimiter must set that flag.

Borrowed, owned, matched, and deferred requests retain query presence.
HTTP/1, HTTP/2, and HTTP/3 preserve it for buffered requests and streaming
uploads. Proxy targets preserve the delimiter, and response-cache lookup and
invalidation use distinct identities for absent and explicitly empty queries.
Trailing-slash and static-directory redirects preserve the same distinction,
including static work executed through an offload pool.

Proxy requests discard incoming `Content-Length` and `Transfer-Encoding` headers;
the client serializer generates a single length for a non-empty forwarded body.

Fixed-string app routes can parse path captures directly into handler
arguments by capture order:

```cpp
app.get<"/items/{id:u64}">([](std::uint64_t id) {
    return http::text(std::format("id={}", id));
});
```

Raw router handlers can inspect parsed query parameters through `req.query`
and matched path captures through `req.params`. For parsed scalar access, use
the typed helpers on `http::RequestView` or
`http::OwnedRequest`. They return `std::expected<T, HttpFieldError>` and allocate error
strings only on failure; successful numeric/bool parsing stays borrowed and
`std::from_chars`-based.

First-contact examples should prefer `http::Path`, `http::Query`,
`http::Header`, `http::Json<T>`, `http::Result<T>`, and typed response helpers.
Use dynamic parameter/header map lookup only when documenting the lower-level
router surface or when the handler truly needs runtime-selected keys.

```cpp
app.get("/items/{id}", [](http::RequestView const& req) -> http::Response {
    auto id = req.param_as<std::uint64_t>("id");
    if (!id) return http::text("bad id", 400);

    auto page = req.optional_query_as<std::uint32_t>("page");
    if (!page) return http::text(page.error().message, 400);

    auto debug = req.optional_header_as<bool>("x-debug");
    if (!debug) return http::text(debug.error().message, 400);

    return http::text(std::format("id={} page={} debug={}",
        *id,
        page->value_or(1),
        debug->value_or(false)));
});
```

Available request helpers:

```cpp
req.param_as<T>(name);             req.optional_param_as<T>(name);
req.header_as<T>(name);            req.optional_header_as<T>(name);
req.query_as<T>(name);             req.optional_query_as<T>(name);
req.form_as<T>(name);              req.optional_form_as<T>(name);
req.cookie_as<T>(name);            req.optional_cookie_as<T>(name);
```

Supported targets are `std::string_view`, `std::string`, `bool`, integral types,
floating-point types, and `http::Uuid`. UUID parsing accepts the canonical
8-4-4-4-12 form with case-insensitive hexadecimal digits; `to_string()`
returns the lowercase canonical form, and `bytes()` exposes the 16-byte value
without allocating. Missing required fields produce
`HttpFieldErrorKind::missing`; malformed values produce `invalid`, `empty`, or
`out_of_range` with `source`, `name`, `value`, and `message` populated.

---

## Typed routes and extractors

Fixed-string app routes can tag path parameter types and pass them directly as
plain handler arguments by capture order:

```cpp
app.get<"/todos/{id:i64}">([](std::int64_t id) {
    return http::text(std::format("todo={}", id));
});

app.get<"/widgets/{id:uuid}">([](http::Uuid id) {
    return http::text(id.to_string());
});
```

The built-in route tags are `string`, `u32`, `i32`, `u64`, `i64`, and `uuid`.
The `uuid` tag requires an `http::Uuid` handler argument and appears as an
OpenAPI string with `format: uuid`.

Typed query, header, cookie, and form extractors make requiredness explicit.
Use `RequiredQuery`, `RequiredHeader`, `RequiredCookie`, and `RequiredForm`
when a missing field should reject the request. Use `OptionalQuery`,
`OptionalHeader`, `OptionalCookie`, and `OptionalForm` when absence is allowed.
The shorter `Query`, `Header`, `Cookie`, and `Form` spellings remain available
as low-ceremony shorthands, but their missing-field behavior depends on the
target type: string-view targets produce an empty view, scalar targets fail
conversion, and `std::optional<T>` targets produce `std::nullopt`. Public docs
and examples should prefer the explicit required/optional aliases whenever the
route contract matters.

```cpp
app.get(
    "/search",
    [](http::RequiredQuery<"q"> q,
       http::OptionalQuery<"page", std::uint32_t> page,
       http::OptionalHeader<"x-trace-id"> trace_id) {
        auto const page_number = page.value_or(1);
        return http::text(std::format("q={} page={} trace={}\n",
                                      q.get(),
                                      page_number,
                                      trace_id.value_or("none")));
    });
```

The HTTP server owns the request storage for the dispatch lifetime. Handlers,
middleware, and extractors receive `http::Request` / `http::RequestView` unless
they explicitly ask for `http::OwnedRequest`.

Typed app handlers can receive PATCH JSON bodies directly. `http::JsonPatch`
requires `Content-Type: application/json-patch+json`, parses the body, and
validates RFC 6902 operation shape before invoking the handler. `http::MergePatch`
requires `application/merge-patch+json`. Both use the route/app JSON body limit,
return `application/problem+json` on extractor failure, and record the matching
PATCH content type in OpenAPI metadata.

---

## Handlers

The first-contact handler mental model is: accept `http::RequestView` or typed
extractors, then return `http::Response` or a typed JSON value. Accepting
`OwnedRequest` explicitly materializes an owned copy. Return
`conflux::work::Task<http::Response>` only when the handler has real suspension
points. Both ordinary response handlers and task-returning handlers start on the
HTTP ring thread. Conflux does not silently offload blocking work: disk I/O,
DNS, DB calls, client HTTP, sleeps, and heavy CPU work must move through an
explicit async API or an explicit worker/offload path.

Request bodies are bounded and buffered unless an async app handler explicitly
accepts `http::UploadBody` or `http::MultipartUpload`. A streaming extractor
starts the handler after headers, leaves `RequestView::body`, form fields, and
uploaded-file views empty, and consumes the same bounded raw upload stream.
HTTP/1, HTTP/2, and HTTP/3 all feed payload bytes incrementally and enforce
global and route-local body limits. Concurrent raw-body reads are rejected.

```cpp
app.post("/upload", [](http::UploadBody body) -> conflux::work::Task<http::Response> {
    std::uint64_t bytes = 0;
    while (true) {
        auto next = co_await body.read();
        if (!next) co_return http::upload_error_response(next.error());
        if (!*next) break;
        bytes += (*next)->bytes().size();
    }
    co_return http::text(std::format("{}", bytes));
});
```

HTTP/1 and HTTP/2 ordinary and upload context routes provide a
`RequestContext::ring` backed by their socket task ring. HTTP/3 ordinary and
upload context routes provide an empty `RequestRingRef`; check its boolean value
before using `as<SocketTaskRing>()`. Passing that empty reference to the public
`async_send(client, ctx.ring, request)` overload returns an already completed
`Task<ClientResult>` with `HttpErrorKind::protocol`, `HttpPhase::connect`,
`os_errno == 0`, and message `async HTTP client request ring is unavailable`.

`UploadBody::save_to()` additionally requires an active async file reader. The
HTTP/1 and HTTP/2 server-ring paths provide one; HTTP/3 handlers should consume
chunks with `read()` or `discard()` until its separate QUIC owner gains async
file integration.

`MultipartUpload` is the streaming counterpart to buffered `Multipart`. Its
`read()` returns `PartBegin`, `Data`, and `PartEnd` alternatives, followed by
`std::nullopt` at EOF. The parser handles boundaries split across transport
chunks, drains any epilogue before EOF, preserves boundary-like bytes that are
not valid delimiter lines, and reports malformed/truncated input through
`UploadErrorKind::malformed_body`.

```cpp
app.post("/multipart", [](http::MultipartUpload upload)
    -> conflux::work::Task<http::Response> {
    while (true) {
        auto next = co_await upload.read();
        if (!next) co_return http::upload_error_response(next.error());
        if (!*next) break;
        if (auto* begin = std::get_if<http::MultipartPartBegin>(&**next)) {
            // begin->headers, name, filename, and content_type
        } else if (auto* data = std::get_if<http::MultipartPartData>(&**next)) {
            auto bytes = data->bytes();
            // consume or copy bytes before the next read
        }
    }
    co_return http::no_content();
});
```

Buffered and streaming multipart parsing decode quoted-pair escapes in `name`,
`filename`, and `boundary` parameters. `MultipartPartBegin::has_filename` records
whether the part supplied a `filename` parameter; `is_file()` remains true for
`filename=""`.

`MultipartPartBegin` header and metadata views and `MultipartPartData` bytes are
valid until the next `MultipartUpload::read()` call. Copy anything that must be
retained. Defaults cap each part at 16 KiB of headers, 100 headers, and the
request at 1000 parts; data events are at most 64 KiB. The total request remains
subject to the server and route body limits. `MultipartUpload` is move-only,
single-consumer, async-only, and cannot be combined with buffered body
extractors or raw `UploadBody`. `discard()` validates and drains the complete
multipart stream so a successfully consumed request can remain reusable.
Parser failures increment `metrics.uploads.multipart_parse_errors`.
The part-header byte limit excludes the terminating CRLFCRLF sequence, including
when that sequence arrives across multiple upload chunks.

```cpp
// First-contact handler: runs inline on the HTTP ring thread and borrows the request.
app.get("/ping", [](http::RequestView const& req) -> http::Response {
    return http::text("pong");
});

// Task-returning handler: use only when the work has suspension points.
app.post("/echo", [](http::RequestView const& req) -> conflux::work::Task<http::Response> {
    co_return http::text(req.body);
});

// Explicit worker placement for blocking/heavy work.
// Requires import conflux.http.extended.
auto pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 2});
app.get("/slow", [pool](http::RequestView const&) -> http::Response {
    return http::offload(pool, [] {
        return http::text("done");
    });
});
```

---

## Extended router reference

Raw `Router`, context handlers, and async context middleware are extended escape
hatches for integrations that bypass the `App` facade or need ring-context
access. First-contact applications should stay on `App`, `RequestView`, typed
extractors, and `Response` until they have a concrete need for this surface.

Raw router path patterns support `{param}` segment captures and `*` wildcards.
Raw handlers can inspect captures through `req.params`; fixed-string app routes
should prefer typed captures.

Capture names must be unique within a single pattern, including typed and
wildcard captures. `Router` registration throws `std::invalid_argument` for
duplicate names; `App::validate()` reports `invalid_pattern`.

```cpp
using NextHandler = CloneableFunction<Response(RequestView const&)>;
using MiddlewareFunction = CloneableFunction<Response(RequestView const&, NextHandler const&)>;

template<class R>
concept HandlerResult = std::same_as<R, Response>
                     || std::same_as<R, root::Task<Response>>;

template<class F>
concept ViewHandler = requires(std::decay_t<F>& fn, RequestView const& req) {
    { std::invoke(fn, req) } -> HandlerResult;
};

template<class F>
concept RequestHandler = requires(std::decay_t<F>& fn, OwnedRequest const& req) {
    { std::invoke(fn, req) } -> HandlerResult;
};

template<class F> concept RouteHandler = ViewHandler<F> || RequestHandler<F>;

template<class F>
concept ContextHandlerFunction = requires(std::decay_t<F>& fn,
                                          RequestView const& req,
                                          RequestContext const& ctx) {
    { std::invoke(fn, req, ctx) } -> std::same_as<root::Task<Response>>;
};

template<class F>
concept ContextMiddlewareFunction = requires(std::decay_t<F>& fn,
                                             RequestView const& req,
                                             RequestContext const& ctx,
                                             ContextNextHandler const& next) {
    { std::invoke(fn, req, ctx, next) } -> std::same_as<root::Task<Response>>;
};

template<class F> concept AsyncMiddleware = ContextMiddlewareFunction<F>;

template<class F>
concept ViewMiddleware = requires(std::decay_t<F>& fn,
                                  RequestView const& req,
                                  NextHandler const& next) {
    { std::invoke(fn, req, next) } -> std::same_as<Response>;
};

template<class F>
concept RequestMiddleware = requires(std::decay_t<F>& fn,
                                     OwnedRequest const& req,
                                     NextHandler const& next) {
    { std::invoke(fn, req, next) } -> std::same_as<Response>;
};

template<class F>
concept Middleware = ViewMiddleware<F> || RequestMiddleware<F> || AsyncMiddleware<F>;

class Router {
public:
    using Handler = NextHandler;
    using Middleware = MiddlewareFunction;

    template<RouteHandler F> Router& get    (std::string_view path, F&&);
    template<RouteHandler F> Router& post   (std::string_view path, F&&);
    template<RouteHandler F> Router& put    (std::string_view path, F&&);
    template<RouteHandler F> Router& patch  (std::string_view path, F&&);
    template<RouteHandler F> Router& del    (std::string_view path, F&&);
    template<RouteHandler F> Router& options(std::string_view path, F&&);

    template<ContextHandlerFunction F>
    Router& add_context(std::string_view method, std::string_view path, F&& handler);
    template<ContextHandlerFunction F> Router& get_context    (std::string_view path, F&&);
    template<ContextHandlerFunction F> Router& post_context   (std::string_view path, F&&);
    template<ContextHandlerFunction F> Router& put_context    (std::string_view path, F&&);
    template<ContextHandlerFunction F> Router& patch_context  (std::string_view path, F&&);
    template<ContextHandlerFunction F> Router& del_context    (std::string_view path, F&&);
    template<ContextHandlerFunction F> Router& options_context(std::string_view path, F&&);

    template<typename F> Router& ws (std::string_view path, F&& handler);
    template<typename F> Router& sse(std::string_view path, F&& handler);

    Router& serve_static(std::string_view url_prefix,
                         std::string root_dir,
                         conflux::http::StaticOptions const& = {});

    template<class F> requires ::Middleware<F>
    Router& use(F&&);
    template<AsyncMiddleware F>
    Router& use_async(F&&);

    template<typename F> Router& group(std::string_view prefix, F&& fn);
    template<typename F> Router& on_not_found(F&& handler);
    template<typename F> Router& on_error(F&& handler);

    std::vector<RouteInfo> route_infos() const;
};
```

The public concepts are intended for user helpers and diagnostics.

---

## Lifecycle and pressure

`conflux::http::HttpServer::drain(options)` is the explicit graceful-shutdown entry point. It
uses the same ring wakeup path as `shutdown()`, but records drain intent and
pressure counters so shutdown behavior is visible in metrics.

```cpp
http::DrainOptions opts{
    .deadline = 30s,
    .stop_accepting = true,
    .close_idle = true,
    .finish_requests = true,
    .finish_streams = false,
    .websocket_policy = http::DrainStreamPolicy::close_with_reason,
    .sse_policy = http::DrainStreamPolicy::close_with_retry,
};
auto report = server.drain(opts);
```

`shutdown()` remains the convenience wrapper for ordinary stop requests.
`app.run(...)`, `app.try_run(...)`, and `http::run(...)` keep their existing
behavior. `app.prepare_server(...)` returns a constructed `conflux::http::HttpServer` through
the fallible setup path without binding/listening until `run()` is called; use it
when a controller thread needs to call `port()`, `metrics()`, `drain()`, or
`shutdown()`.

The preview lifecycle API is intentionally small. `run()` owns bind/listen and
the blocking ring loop. `port()` is the readiness wait: after `run()` starts on
another thread, `port()` blocks until ring 0 has called `listen()` and returns
the actual port. There are no separate public `listen()`, `ready()`,
`stop_accepting()`, `close_idle()`, or `finish_streams()` methods; those
behaviors are selected through `DrainOptions` and reported through
`DrainReport`. `App::validate()` / `App::try_run()` / `App::try_server()` remain
the pre-listen validation paths.

| Situation | Default behavior | Config knob | Metric |
|---|---|---|---|
| New connection while draining | Stop accepting; close any accepted late socket | `DrainOptions::stop_accepting` | `pressure.accept_rejected` |
| Idle keep-alive during drain | Close | `DrainOptions::close_idle` | `DrainReport::idle_closed` |
| Active normal request during drain | Let current send finish until deadline | `DrainOptions::finish_requests`, `deadline` | `DrainReport::requests_finished`, `pressure.drain_deadline_hit` |
| SSE channel full | Drop newest by default | `SseOverflowPolicy` / `OverflowPolicy` vocabulary | `SseChannel::pressure_metrics()` |
| SSE stream during drain | Close unless stream finishing is requested | `DrainOptions::finish_streams`, `sse_policy` | `DrainReport::streams_closed` |
| WebSocket during drain | Close/handoff path is pressure-accounted | `DrainOptions::websocket_policy` | `pressure.websocket_closed_for_pressure` |
| Slow streaming client | Close at drain deadline | `DrainOptions::deadline` | `pressure.drain_forced_close` |
| Ring CQ pressure | Report kernel CQ overflow and fatal overflow status | Ring sizing / runtime config | `cq_overflow`, fatal `RunStatus` |

Boundary policy ownership is split deliberately. The HTTP server owns
accept/admission, in-flight response send, drain, WebSocket handoff, and kernel
ring overflow accounting. Application-owned queues keep their own capacity and
overflow policy: SSE channels expose `SseOverflowPolicy`, WebSocket broadcast
queues should choose an `OverflowPolicy` before calling `WsConn`, work pools use
bounded `WorkPoolOptions` queues where `enqueue(job)` rejects on stop/full, and
PostgreSQL pools use `PoolConfig::acquire_timeout` as their queue wait bound.

The shared overflow vocabulary is:

```cpp
enum class OverflowPolicy : std::uint8_t {
    reject,
    drop_oldest,
    drop_newest,
    close_connection,
    backpressure,
};
```

SSE keeps the narrower `SseOverflowPolicy` spelling because it has an existing
channel API. `DropNewest`, `DropOldest`, and `Disconnect` map to
`drop_newest`, `drop_oldest`, and `close_connection`.

HTTP/1.1 drain behavior is implemented by the server ring shutdown path. HTTP/2
and HTTP/3 keep their existing experimental behavior in this branch; full GOAWAY
or QUIC drain correctness should be treated as separate protocol work.
Application background tasks and certificate reload controllers are outside
`HttpServer` ownership in this preview. Tie them to the same process supervisor
or application cancellation source that calls `drain()` so they do not outlive
the server state they reference.

## `http::Response`

```cpp
class Response {
public:
    static std::string_view status_text_for(int status) noexcept;
    static Response with_body(std::string body, std::string content_type);
    static Response with_body(std::string body, std::string content_type, int status);
    static Response with_body(std::string body, std::string content_type, int status, std::string status_text);
    static Response text(std::string body);
    static Response text(std::string body, int status);
    static Response text(std::string body, int status, std::string status_text);
    static Response html(std::string body);
    static Response html(std::string body, int status);
    static Response html(std::string body, int status, std::string status_text);
    static Response json(std::string already_serialized_body);
    static Response json(std::string already_serialized_body, int status);
    static Response json(std::string already_serialized_body, int status, std::string status_text);
    static Response redirect(std::string_view location, int status = 302);
    static Response not_found(std::string_view path = {});
    static Response bad_request(std::string_view detail = {});
    static Response unauthorized(std::string_view www_authenticate);
    static Response forbidden(std::string_view detail = {});
    static Response method_not_allowed(std::initializer_list<std::string_view> allowed = {});
    static Response unprocessable_entity(std::string_view detail = {});
    static Response uri_too_long();
    static Response header_fields_too_large();
    static Response content_too_large();
    static Response bad_gateway(std::string_view detail = {});
    static Response gateway_timeout();
    static Response no_content();
    static Response sse(std::shared_ptr<SseChannel>);
    static Response deferred(std::shared_ptr<DeferredResponse>);
    static Response internal_error(std::string_view detail = {});
};
```

`http::text/html/json(body, status)` fills the standard reason phrase
for known status codes, so `http::text("bad", 400)` is enough for ordinary errors.
Use the three-argument overload when a custom reason phrase is required.

The first-contact `conflux.http` facade exposes matching free functions such
as `http::text(...)`, `http::not_found(...)`, `http::bad_request(...)`,
`http::unauthorized(...)`, `http::method_not_allowed(...)`,
`http::content_too_large()`, and `http::gateway_timeout()`.

`Response::unauthorized(challenge)` and `http::unauthorized(challenge)` require
an explicit, nonempty `WWW-Authenticate` field value. Empty challenges,
challenges containing only spaces or tabs, and values containing forbidden
field controls throw
`std::invalid_argument`. `http::problem::unauthorized(challenge, code, detail)`
uses the same challenge-first contract and includes the field in its problem
response. Choose the authentication scheme for the application.
`method_not_allowed(allowed)` always includes `Allow`; an omitted or empty
method list produces the legal empty field value.

JSON response bodies are explicit raw strings at this layer. Structured JSON
serialization belongs at the call site or in `conflux.net.http.response_json`
helpers.

Typed cookie attributes can be built before appending a `Set-Cookie` header:

```cpp
auto response = http::text("ok");
response.set_cookie(
    http::cookie("session", id)
        .path("/")
        .http_only()
        .secure()
        .same_site(http::SameSite::Lax));
```

`http::cookie(...)` formats the attribute string for `Response::set_cookie(...)`
and response-builder `.cookie(...)` storage paths.

`CookieBuilder` construction and `Response::set_cookie(...)` throw
`std::invalid_argument` for an empty or non-HTTP-token cookie name, or a value
outside the RFC 6265 cookie-octet range. Empty values and optionally double-quoted
values are accepted; quotes must enclose the entire value, and the enclosed
bytes must still be cookie-octets. Values are stored unchanged without encoding.
`Response::set_cookie(...)` revalidates names and values even when public builder
fields have been changed after construction.

The shared `conflux.net.http.types` predicate
`http::is_valid_cookie_value(value)` provides the same value check as an inline,
`constexpr`, `noexcept` function.

Typed `.path(...)`, `.domain(...)`, and `.expires(...)` arguments accept empty
strings and ASCII bytes from space through `~`, excluding `;`; invalid bytes
throw `std::invalid_argument` before attributes are appended. This byte check
preserves HTTP-date spaces and commas and does not validate domain or date
semantics. `.attribute(...)`, the public `attributes` field, and the raw
attribute-string overload of `Response::set_cookie(...)` retain their explicit
raw behavior; callers are responsible for those attribute strings.

---

## SSE (Server-Sent Events)

### SSE route handler

```cpp
// SSE handlers are registered with router.sse(), not router.get().
router.sse("/events", [](RequestView const& req, std::shared_ptr<SseChannel> const& ch) {
    ch->send("data: hello\n\n");
    ch->close();
});
```

If an SSE route handler throws, its channel closes and any queued events are
sent before the stream terminates. The already-started response retains its
status; the original exception reaches the work pool's `raw_exception_sink`.
HTTP/1.1 sends the terminal chunk and closes the TCP connection, as it does
when an SSE handler completes normally.

### `SseOverflowPolicy`

```cpp
enum class SseOverflowPolicy { DropNewest, DropOldest, Disconnect };
```

### `SseBroadcaster`

```cpp
class SseChannel {
public:
    bool send(std::string frame);
    // Copies `frame`; the caller may release or mutate the source immediately.
    bool send_view(std::string_view frame);
    bool send_event(std::string_view type, std::string_view data);
    void on_close(std::function<void()> callback);
    void close();
};

class SseBroadcaster {
public:
    std::shared_ptr<SseChannel> subscribe();
    void broadcast(std::string_view event, std::string_view data);
    void broadcast_data(std::string_view data);
};
```

`send_text` rejects invalid UTF-8 with `std::invalid_argument` before writing a frame.
`on_close` callbacks run once when the SSE channel closes. Middleware can attach
them to an SSE response returned through the facade path:

Event names reject CR and LF. Event data is encoded one `data:` field per
logical line for both direct channels and broadcasters. If one encoded frame is
larger than `max_queue_bytes`, `DropNewest` and `DropOldest` both drop that new
frame; neither policy permits the queue to exceed its configured hard cap.

```cpp
app.use([](http::RequestView const& req, auto const& next) {
    auto response = next(req);
    if (response.is_sse()) {
        response.sse_channel_ptr()->on_close([] {
            record_stream_closed();
        });
    }
    return response;
});
```

Async context middleware is an advanced path that requires the extended HTTP
surface and explicit executor/task placement:

```cpp
// Requires import conflux.http.extended.
app.use([](http::RequestView const& req,
           http::RequestContext const& ctx,
           auto const& next) -> conflux::work::Task<http::Response> {
    auto response = co_await next(req, ctx);
    response.headers["x-async-middleware"] = "1";
    co_return response;
});
```

---

## WebSocket

```cpp
app.ws("/ws", [](RequestView const& req, WsConn& ws) {
    while (auto frame = ws.recv()) {
        if (frame->opcode == WsConn::Opcode::Text) {
            ws.send_text(frame->payload);
        }
    }
});
```

`WsConn` provides blocking connection-local operations on the worker that owns the
upgraded connection. There is no server-owned WebSocket outbound backlog after
handoff: `send_text`, `send_binary`, and `send_ping` write the frame on the
owning worker thread under a connection-local send mutex. Slow peer backpressure
therefore blocks that WebSocket worker, not an HTTP ring thread. Applications
that need queued broadcast semantics should put an explicit queue in front of
`WsConn`, choose an `OverflowPolicy`, and account that queue in application
metrics.

```cpp
std::optional<WsConn::Frame> recv();
bool send_text(std::string_view);
bool send_binary(std::span<std::byte const>);
bool send_ping(std::string_view = {});
void on_close(std::function<void()> callback);
void close(uint16_t code = 1000, std::string_view reason = {});
```

WebSocket routing is implemented as a GET route that returns a `WsUpgrade`
response. The router handles the Upgrade/101 handshake transparently.
`send_text` rejects invalid UTF-8 with `std::invalid_argument` before writing a frame.
`on_close` callbacks run once when the connection closes through `close()` or
handler teardown.
`HttpPressureMetrics::websocket_closed_for_pressure` counts server-owned
handoff pressure, such as a full/closed WebSocket worker pool or a failed
blocking-fd transition before the handler owns the connection.

---

## Static/realtime component modules

`conflux::http::StaticOptions` is exported by `conflux.net.http.static_files` / `conflux::http_static`.
Server request vocabulary (`UploadedFile`, `Request`, `RequestView`,
`CloneableFunction`) is exported by `conflux.net.http.server_types`, which is
part of `conflux::http_core`. SSE and WebSocket types/helpers (`SseOverflowPolicy`,
`SseChannel`, `SseBroadcaster`, `WsConn`, `WsUpgrade`) are exported by
`conflux.net.http.realtime` / `conflux::http_realtime`. HTTP response
vocabulary (`Response`, `DeferredResponse`, mapped/streamed body carriers)
is exported by `conflux.net.http.response` / `conflux::http_response`. Static
path/cache helpers live in `conflux.net.http.static_core` /
`conflux::http_static_core`. Static root-dir ownership, contained `openat2`
probing, GET/PUT/DELETE execution paths, and async file helper coroutines live
in `conflux.net.http.static_async` / `conflux::http_static_async`. Static
route-registration internals live in `conflux.net.router_static`: the module
exports a concrete handler bundle, while `router_impl` only installs prepared
GET/PUT/DELETE routes. `conflux.net.router` still re-exports the public surface
modules so existing router imports keep working while implementation bulk is
split into smaller package targets.

## Static file serving

```cpp
struct StaticOptions {
    std::string              cache_control{"max-age=3600, public"};
    bool                     precompressed{true};      // serve .gz/.br sidecar if present
    bool                     directory_listing{false};
    std::shared_ptr<WorkPool> offload_pool{};          // explicit worker placement for blocking file reads
    StaticFileCacheConfig    file_cache{};             // in-memory cache; disabled by default
    bool                     allow_put{false};
    bool                     allow_delete{false};
};

app.serve_static("/assets", "./public", conflux::http::StaticOptions{
    .precompressed = true,
    .cache_control = "max-age=86400, public",
});
```

Precompressed sidecars must have modification and change timestamps at least as recent as the original file; writes therefore invalidate older variants. Precompressed serving: if `Accept-Encoding: gzip` is present and `file.gz` exists next to `file`, the `.gz` sidecar is served directly with `Content-Encoding: gzip`. Same for `.br`. No runtime compression.

Every byte-range request against an empty representation returns `416 Range
Not Satisfiable` with `Content-Range: bytes */0` and an empty body.

`allow_put` / `allow_delete` enable write operations on the served directory. Off by default. Writes enforce `If-Match`, `If-Unmodified-Since`, and `If-None-Match` in protocol order. Mutation admission uses parent-directory filesystem identity and filename, so root and parent aliases share the same lease. Concurrent mutations of the same path return `503` with `Retry-After: 1`; the admission lease covers asynchronous writes through completion. External filesystem writers must coordinate with the service when conditional-write guarantees are required.

`StreamedFile::on_complete(callback)` lets middleware observe streamed static
body completion where the response carries a `StreamedFile`. The callback runs
once with `StreamedFileResult::completed` after the file body is delivered, or
`StreamedFileResult::failed` if the stream is abandoned or the send path fails.
Cancelling a streamed static response stops future response work owned by the
server, but already-submitted async file reads, sends, or zero-copy notifications
may still complete and are handled through the response/connection state. Drain
and request deadlines own timeout behavior for this path.

---

## Middleware

Password storage uses the dedicated `conflux.net.password_hash` boundary; see `docs/auth-password-hashing.md` for Argon2id/PBKDF2 formats and login-time rehash migration.

Middleware wraps every matched route. Applied outermost-first in registration order.

```cpp
app.use([](http::RequestView const& req, auto const& next) {
    auto response = next(req);
    response.headers.set("x-middleware", "1");
    return response;
});
```

### Built-in: access log

```cpp
app.use(make_access_log_middleware([](std::string const& line) {
    std::println("{}", line);
}));
// Logs: [ISO8601] METHOD path status bytes elapsed_ms
```

### Built-in: observability

`http::observability()` is the app-facing facade for request IDs, W3C
`traceparent` propagation, structured access logs, and Prometheus text metrics:

```cpp
auto app = conflux::http::app();
app.use(conflux::http::observability({
    .service_name = "api",
    .metrics_path = "/metrics",
}));
```

The metrics route is registered by default and can be disabled with
`register_metrics_route = false`. `app.validate()` reports the normal duplicate
route issue if `metrics_path` collides with another `GET` route. Request metrics
use route patterns such as `/users/{id}` and `<unmatched>` for 404s; unknown
or extension methods are reported as `OTHER`; query
strings are never metric labels. Structured logs redact `Authorization`,
`Proxy-Authorization`, `Cookie`, `Set-Cookie`, `X-Api-Key`, `X-Api-Token`,
`X-Auth-Token`, and `X-CSRF-Token` by default.

Runtime pressure and work-pool metrics require explicit sources, for example
`ObservabilitySinks{.pressure_metrics = [&server] { return
server.metrics().pressure; }}` and `ObservabilityOptions::work_pools`.
Work-pool samples include `work_pool_queue_stats_enabled`; queue/rejection/job
counters stay zero unless `CONFLUX_WORK_QUEUE_STATS` is enabled. Streaming
responses currently measure response creation/header commit duration; stream
owners should export close-duration metrics separately if needed.
Parser/admission rejections are bridged into the same registry for servers
created through `App`; manual `Router` + `conflux::http::HttpServer` users can install
`observability_server_hooks()` explicitly.

---

## OpenAPI / Route metadata

Facade applications expose richer app metadata:

```cpp
auto routes = app.routes();          // AppRouteInfo: source, extractors, limits, auth, schemas
auto statics = app.static_mounts();  // AppStaticMountInfo: prefix, root, source location
auto table = app.route_table();      // printable startup/debug route table
auto spec = app.openapi_spec();      // app metadata backed OpenAPI JSON
```

`import conflux.http.extended;` also exposes `http::openapi_handler(app, title, version)`
for mounting the generated spec as a route handler, `http::use_async(app, mw)`
for codebases that prefer an explicit async-middleware spelling, plus
`http::router(app)` and `http::route_infos(app)` for integrations that
deliberately need the lower-level router metadata. The curated `App` surface
keeps `openapi_spec()` as plain data and uses `app.use(...)` as the single
middleware registration path.

`app.validate()` returns source locations for route and static-mount issues.
`ValidationReport::detailed_summary()` includes both the reported source and any
related source, such as the earlier registration for a duplicate route.
Stable diagnostic codes are included in summaries. For example:

```text
GET /same [http.route.duplicate]: duplicate route at src/app.cxx:42 related src/app.cxx:41
```

JSON extractor failures return problem JSON with grep-friendly codes. A type
mismatch decode failure is reported as:

```json
{"code":"json.decode.type_mismatch","stage":"decode","kind":"wrong_kind","detail":"expected object"}
```

The lower-level router still exposes minimal route metadata for advanced users:

```cpp
struct RouteInfo {
    std::string              method;
    std::string              path_pattern;  // OpenAPI style: /users/{id}
    std::vector<std::string> path_params;   // captured parameter names
};

auto infos = router.route_infos();
// Use with conflux.net.openapi to generate an OpenAPI spec document
```

`conflux.net.openapi` consumes router `route_infos()` and produces a minimal
OpenAPI 3.x JSON document. Import the narrow module directly when linking
`conflux::http_openapi`; the complete `conflux.net.http` umbrella also re-exports
it.

---

## Concurrency model

Each `SocketTaskRing` ring thread runs an independent io_uring loop. HTTP
handlers execute on the ring thread. This is the server execution contract, not a
compatibility detail to hide with automatic offload.

Synchronous handlers must be short, bounded, and non-blocking. Blocking disk I/O,
DNS, blocking client calls, database calls, sleeps, and heavy CPU work stall the
ring and must be made explicit through coroutine suspension, caller-visible
executor/work-pool placement, or raw syscall-style helpers whose `blocking_*`
names advertise calling-thread blocking behavior. See `docs/execution-model.md` for the shared task/executor contract and
`docs/concurrency-naming-model.md` for the code-review naming/placement guide.

CPU pinning: set `ring_core` and `worker_core_base` in `Config`; benchmark context is tracked in [`../benchmarks/reproducibility.md`](../benchmarks/reproducibility.md).

---

## JSON route responses

First-contact application routes should return structured values with
`http::json(value)`:

```cpp
import conflux.http;

app.get("/api/count", [] {
    return http::json(Count{.value = 42});
});
```

Raw serialized JSON can still use `Response::json(std::string)` in lower-level
router code. Framework/reusable code that needs provider control should use
`http::codec::json`, which keeps the JSON boundary explicit instead of binding
route code to one concrete DOM:

```cpp
import conflux.net.http.response_json;

router.get("/api/count", [](RequestView const &) {
    return conflux::http::codec::json::response_or_internal_error_with<MyProvider>(
        static_cast<i64>(42));
});

router.post("/api/items", [](RequestView const &) {
    auto resp = conflux::http::codec::json::try_response_with<MyProvider>(
        ItemCreated{.id = 7},
        {.status = kHttpCreated, .status_text = "Created"});
    return resp ? std::move(*resp) : Response::internal_error();
});
```

For typed route registration, `conflux.net.http.app_json` keeps both request-body
decode and response serialization provider-explicit. Typed body helpers default
to `DecodeOptions{.copy_input = false}`, so providers that support direct struct
decode can read from the live request body without building an owning DOM. Pass
`DecodeOptions{.copy_input = true}` when a route intentionally needs the
provider's owning fallback.

```cpp
import conflux.net.http.app_json;

conflux::http::codec::json::routes<MyProvider>(app)
    .get("/api/count", [] { return Count{.value = 42}; })
    .post_body<CreateItem>("/api/items", [](CreateItem const& body) {
        return ItemCreated{.id = body.name};
    }, {.status = kHttpCreated, .status_text = "Created"});
```

Application code that intentionally uses the current native provider can import
`conflux.net.http.native_json` and use the default-provider overloads:

```cpp
import conflux.net.http.native_json;

router.get("/api/count", [](RequestView const &) {
    return conflux::http::codec::json::response_or_internal_error(static_cast<i64>(42));
});
```

`try_response_with` returns
`std::expected<Response, json::boundary::Error>` and preserves
provider-neutral serialization failures. `response_or_internal_error_with` is
the route helper for handlers that must return `Response`; it returns a
fixed JSON 500 body when serialization fails.

---

## Graceful shutdown

```cpp
server.request_shutdown(); // async-signal-safe: wake rings via eventfd only
server.shutdown();         // normal thread-side graceful shutdown
controller.join();         // join the thread on which the application called run()
```

In-flight requests are allowed to complete. New accepts stop immediately. A configurable drain timeout closes connections that exceed it.
Destroying a server from its external owner thread while `run()` is active requests shutdown and waits for that invocation to return before releasing server state.

---

## Error handlers

Expected application failures should stay in the value channel:
`http::Result<T>`, `std::unexpected`, and problem responses are normal handler
outcomes and preserve typed status/details without exception unwinding. A
thrown exception is the safety net for an unexpected handler or task failure;
dispatch catches it, invokes `on_error` when configured, and otherwise produces
the framework's internal-error response. Do not throw for validation,
authorization, not-found, or other routine HTTP outcomes.

`http::Problem` owns private response storage and serialized metadata. Its
`code()`, `type()`, `title()`, `detail()`, and `instance()` getters return borrowed
read-only string views; `extensions()` and `fields()` return read-only spans,
and `status()` returns the HTTP status. Use `code(value)`, `status(value)`,
`type_uri`, `title_text`, `detail_text`, `instance_uri`, `extension`, and `field`
to update metadata. `status(value)` also updates the standard HTTP reason
phrase; the JSON title remains separately controlled by `title_text`.
`header(name, value)` updates response headers.

Factories and `Problem{status, title, code, detail}` construction return problems
with JSON already prepared. Construction uses the standard HTTP reason phrase
for the status independently of the JSON title. After metadata changes,
`problem.response()` finalizes the dirty serialization cache and returns a
borrowed `Response const&`. This observer requires mutable Problem ownership;
const metadata observation does not serialize. `std::move(problem).take_response()`
finalizes and transfers the Response, and `into_response` uses that operation.
Unchanged responses reuse their existing serialized body. Borrowed metadata,
body views, and `Response` observations must not outlive their owner or be reused
across any owner mutation. After changing a `Problem`, reacquire `response()` to
finalize pending serialization before reading its response or borrowing its body.
Direct aggregate construction, public member mutation, and explicit `rebuild()`
are replaced by the constructor, getters, and tracked setters described in the
[migration guide](migration/http-response-problem.md).

```cpp
router.on_not_found([](http::RequestView const& req) -> http::Response {
    return http::Response::json(R"({"error":"not found"})", 404);
});

router.on_error([](http::RequestView const& req, std::exception const& ex) -> http::Response {
    // log ex, return 500
    return http::Response::internal_error();
});
```

### Conditional retrieval and response caching

`etag_middleware()` generates validators and conditional 304 responses for
successful GET/HEAD representations. Generated 304 responses retain cookies and
applicable response metadata, including CORS and security policy fields. Body
framing and content digests are removed. Error responses retain their status.
For unsafe methods, configure `ETagOptions::current_etag` to obtain the current
representation validator before invoking the write handler. Return `nullopt`
when no representation exists. A matching If-None-Match then returns 412 without
invoking the handler. Without this callback, unsafe-method conditions belong to
the handler; the middleware does not turn a completed write into a 304.
Applications must coordinate validator checks with concurrent writes and place
authorization before validator lookup.

The shared response cache honors request no-store, max-age, and min-fresh, including quoted numeric values, and response s-maxage. Pragma: no-cache bypasses reuse when the request has no Cache-Control field.
Apparent age accepts IMF-fixdate, RFC850, and asctime Date fields. Cache hits
include the greater of the supplied Age and apparent age, plus time in the cache.
An unparseable nonempty Date prevents storage.
Successful unsafe requests invalidate all stored variants for their target URI.
A retrieval already in progress cannot repopulate an invalidated cache entry.
Repeated Cache-Control and Vary fields are processed together. Conflicting or
repeated freshness directives prevent storage, as do cookies in either response
cookie representation.

Static retrieval supports If-None-Match lists, wildcard and weak comparison;
If-None-Match takes precedence over If-Modified-Since. If-Range must match the
strong ETag or modification date before a range is served. Conditional 304
responses preserve validators and cache policy.
Negotiated static and eligible dynamically compressed responses include
Accept-Encoding in Vary for identity and encoded representations. Dynamic
compression removes Content-Digest, Repr-Digest, Digest, and Content-MD5 fields
from headers and trailers when it changes the representation bytes. Identity
responses retain these fields.

HTTP/2 forwards the validated authority as the effective Host header and joins
split Cookie fields before routing. SSE streams on one connection retain separate
wait identities and buffers. HTTP/1 SSE retains response status, headers, and
cookies while applying chunked framing. Mapped and streamed file payload carriers
remain unsupported over HTTP/2 and return an explicit 500 response.

`DeferredResponse::on_complete(callback)` observes the final response, including
timeout responses. Callbacks registered before or during completion finish before
`is_ready()` becomes true or `take_ready()` can consume the response. Registration
after publication and before consumption invokes the callback immediately;
registration after consumption returns false. Callbacks run outside the response
lock on the registering or completing thread. They may inspect the supplied
response and re-enter observer registration, and should be short. Response-cache
invalidation uses this hook so deferred writes invalidate before publication.

`ParserLimits::max_parameter_fields` (server key `max_parameter_fields`, default 1024) bounds query parameters and form fields separately, including multipart parts. Requests exceeding the bound are rejected before handler dispatch. HTTP/3 applies `request_timeout_ms` to incomplete request streams, independently of connection activity.

Static-file responses retain the selected file descriptor through buffered reads, mapping, or streamed sends, so atomic pathname replacements cannot mix validators with another file’s payload. External writers should use atomic replacement and coordinate in-place changes with the service. Explicit deferred deadlines remain active when transport timeouts are disabled; deferred SSE and WebSocket results use the normal transport setup. The default CSRF cookie is `__Host-csrf_token` and requires HTTPS with its default `Secure; Path=/` attributes. For plain HTTP development, use an unprefixed `cookie_name` such as `csrf_token` and remove `Secure` from `cookie_attrs`.

On safe requests, CSRF middleware regenerates missing or malformed cookie values
and publishes the replacement in both `Set-Cookie` and the token response header.
Protected methods reject malformed cookie values with 403 even when the submitted
header or form token matches. Cookie values use the RFC 6265 byte grammar,
including optional surrounding quotes; valid values are preserved unchanged.

HTTP/2 and HTTP/3 enforce `max_header_line_size` on each decoded field (name,
value, and two separator bytes). HTTP/3 also applies the field-count and aggregate
byte limits cumulatively to initial headers and request trailers; trailers are
discarded rather than merged into admitted request headers. `max_request_line_size` bounds the method and
request target plus ten bytes for a synthetic request line. Both protocols send
100 Continue before waiting for content under a supported expectation, or reject
unsupported expectations with 417. Malformed buffered multipart bodies are
rejected before handler dispatch, including incomplete closing boundaries and
oversized part headers.

HTTP/2 accepts the TE token `trailers` without regard to ASCII case. HTTP/3
validates Retry tokens for ten seconds and preserves the original and Retry
connection IDs when accepting the replacement connection. Its wildcard UDP
listener sends replies from the destination address and interface of the
received packet, including on hosts with multiple local addresses.

Response-cache authorities are case-insensitive and normalize default ports for
lookup and invalidation. Static-file cache budgets account for representation
metadata, keys, and retained string storage as well as payload bytes, so empty
files consume budget and a zero-byte budget disables admission.

Static directory requests without a trailing slash return 308 with the query string preserved. Filesystem root mounts retain `/`; failures opening a configured static root are logged and remain available to application validation.

Trailing-slash middleware preserves raw `query_string` bytes and query presence
in both add and remove modes, including bare flags, repeated fields, percent-escape case,
`+` encoding, and empty components. Manually assembled requests containing parsed
query fields without a raw query or explicit delimiter are percent-encoded from
those fields.

Buffered and streaming form-data require one valid Content-Disposition field with a name parameter for each part. Boundary lines accept up to 1024 bytes of spaces or tabs as transport padding. Sending an empty raw SSE frame succeeds without queueing or waking the transport; closed channels still reject it. HTTP dates use English names independently of the application locale.

Forced shutdown disconnects a socket with a pending zero-copy notification, retaining its response storage until the kernel releases it. Normal draining allows the client to continue reading the in-flight response.

HTTP/1.0 SSE responses use connection-close framing; HTTP/1.1 SSE responses use chunked transfer coding. All HTTP/1 responses follow the parsed request version, including immediate, deferred, mapped-file, streamed-file, and rejection responses. HTTP/1.0 keep-alive connections select the response version again for each subsequent request. A valid completed request line records the version while headers are still arriving, so parser rejections and header timeouts use the current request version. Before a valid request line is available, errors use HTTP/1.1.

`DeferredResponse::transform(response, mapper)` applies a response transformation immediately to a ready response or after terminal deferred completion. It preserves the source deadline and forwards cancellation. Nested completion observers receive the terminal response. A shorter deadline on an existing or later nested source also constrains the transformed response, including subsequent shortening. Nested envelopes preserve Vary dimensions, combining field names without regard to case and retaining `Vary: *`.

For proxy handlers that serve multiple requests, use `blocking_proxy(req, opts, client)` with a persistent `HttpClient` owned by the service to reuse upstream connections. The two-argument convenience overload creates a client for that call.

Proxy helpers preserve existing `Via` fields and append the received HTTP
version and `ProxyOptions::via_pseudonym` on forwarded requests and responses.
Manually assembled requests without version metadata use HTTP/1.1.
The pseudonym defaults to `conflux` and must be a nonempty HTTP token; invalid
configuration returns 500 before contacting upstream. Client response metadata
preserves the upstream HTTP/1.0 or HTTP/1.1 version used for its `Via` entry.

For OPTIONS and TRACE, one decimal `Max-Forwards` value is required when the
field is present. Malformed and repeated values return 400. Positive values decrement before
forwarding; counters beyond the supported range forward as `UINT64_MAX`. Zero stops locally: OPTIONS
returns an empty 204, and TRACE returns an empty 501 without reflecting request
fields or content. Other methods leave `Max-Forwards` semantics unchanged.


`ProxyOptions::timeout_sec` sets the DNS resolution, connect, TLS handshake,
write, first-byte, and body-read phase budgets for each forwarded request.
Nonpositive values disable those phase deadlines. This request override also
applies when a persistent client has different default timeouts. DNS resolution
remains advisory for blocking system `getaddrinfo`, as described in the
[client timeout contract](conflux-http-client-api.md#httptimeouts).

Cache policy middleware uses the completed response and its effective Content-Type, preserving explicit Cache-Control fields. HTTP/3 canceled writers leave other streams usable. Empty successful representations satisfy `If-None-Match: *`.

The low-level HTTP/1 parser overload accepting `HeaderScanState` retains delimiter positions and header counts between fragments. Extend the same request prefix until parsing completes or rejects it; the state resets on completion or rejection. The server uses this overload for fragmented headers.

Tracing validates W3C traceparent identifiers, versions, flags, and version-00 length, preserving valid incoming flags. Tracing completion hooks and production observability operate on terminal deferred responses. Observability retains request metadata and input-byte counts without copying bodies or uploads; query logging includes the separate query string only when enabled. JWT validation rejects JOSE critical headers because critical extensions are unsupported. Header, chunk-size, and trailer byte limits use consistent delimiter accounting across fragments.

HTTP response serializers and policy middleware read standardized field names without regard to case, including when `Response::headers` is replaced with an initializer list or a case-sensitive `HttpFields`. `HttpFields::header_value(name)`, `header_count(name)`, and `erase_header(name)` apply HTTP case rules independently of the generic container lookup setting. `erase_header` removes all matching names and returns the removal count; generic `erase` still follows the container lookup setting. Query and form lookup retain their configured behavior.

Authentication middleware rejects repeated Authorization fields with 401; proxy helpers reject them with 400 before contacting upstreams. HTTP/2 sends response trailers when SSE channels close, as it does for buffered bodies.

HTTP/2 checks response submission before registering an SSE wait. A failed
submission closes the channel and resets the stream; failure to queue the reset
closes the connection. Failed SETTINGS or GOAWAY submissions also close the
connection, and submission failures are logged.

Basic-auth middleware escapes quotes and backslashes in configured realms when
preparing its `WWW-Authenticate` challenge. Construction throws
`std::invalid_argument` for forbidden field controls (C0 bytes other than HTAB,
or DEL); empty realms and HTAB are permitted. Missing, ambiguous, malformed, and
rejected credentials use the same prepared challenge. The default realm remains
`Restricted`, and failed-attempt throttling retains its existing behavior.

Facade bearer policies and required Bearer/Basic extractors also reject repeated
Authorization fields with their normal 401 challenge. Optional and plain
extractors treat ambiguous credentials as absent or empty. Required Basic authentication
emits a `Basic realm="Restricted"` challenge when credentials are missing or ambiguous. Tracing and request-ID
middleware replace regenerated identifiers with a single case-insensitively
matched field, preserving unrelated duplicate fields. Ambiguous incoming
request IDs are regenerated even when incoming identifiers are trusted.

WebSocket handshakes combine repeated Connection and Upgrade list fields. Sec-WebSocket-Key and Sec-WebSocket-Version must each occur exactly once.

Static jobs retain their mount directory and cache through completion, including after a router is destroyed. Queued work does not retain its own offload pool; router or caller ownership controls executor teardown. Structured access logs use nonblocking pipe/FIFO output and report pressure drops through `dropped_lines()`. The default stderr sink opens an independent descriptor, preserving the process stderr flags. Regular-file logging remains subject to filesystem latency.

HTTP/1 rejects repeated Content-Type and Cookie fields before dispatch; HTTP/2 and HTTP/3 reject repeated Content-Type while joining their permitted split Cookie fields. Proxy helpers apply the same ambiguity checks to caller-constructed requests. HTTP/2 streaming upload responses are delivered before any NO_ERROR reset used to stop unread request content.

Multipart boundaries use the RFC 2046 grammar, contain at most 70 characters, and cannot end in a space in either buffered or streaming uploads. Compression matches media type names and JSON suffixes without regard to ASCII case. Bodyless responses omit Content-Digest while retaining applicable representation metadata such as Repr-Digest. HTTP/3 requires negotiated `h3` ALPN and closes incompatible handshakes with the TLS no-application-protocol alert.

HTTP/1 upload middleware that responds before an outstanding body is consumed
advertises `Connection: close` before sending the final response. Empty uploads
finish their producer without cancellation, preserve normal persistence and
pipelined following requests, and do not send unnecessary `100 Continue`.
Static files ignore malformed or reversed byte-range specifications even when
the representation is empty; valid unsatisfiable ranges still return 416.
Generated directory listings require acceptable identity encoding, return 406
when it is excluded, and include `Vary: Accept-Encoding`.
Dynamic compression and static encoding selection accept HTTP decimal qvalues
from 0 to 1 with at most three fractional digits, including `0.` and `1.`.
Malformed qvalues have quality zero.

Compression preserves metadata-only HEAD responses with a nonzero representation length when identity encoding is acceptable. If identity is forbidden, it returns 406 because the absent representation cannot be encoded to determine its metadata. HEAD responses that retain the full buffered representation are compressed normally. Deferred transformations preserve intermediate envelope headers and cookies; response-cache invalidation uses the effective Location and Content-Location fields after those envelopes are merged.

Response-cache invalidation uses a global generation: any successful unsafe-method
invalidation prevents insertion by responses that began before it, including
responses for other resource keys. This conservative guard does not retain a
history of generations for individual resources.

Server drain, deferred response, route timeout, and authentication throttle deadlines saturate at the clock limits when durations exceed the clock representation. Cache policy MIME prefixes match without regard to ASCII case. Forwarding middleware borrows request bodies and uploaded files; replacement headers and remote addresses remain owned through deferred completion. Authentication throttle storage uses separate namespaces for raw subjects and long-subject digests.

Deferred completion checks the response deadline while claiming completion; late results resolve to 504 and request deadline cancellation. HTTP/1 and HTTP/2 wake for the earliest pending deferred deadline while retaining the existing cadence for ordinary connection maintenance. Shortening a pending deferred deadline wakes its transport. HTTP/1.0 transfer-coded requests are rejected and closed. HTTP/3 indexes complete connection IDs including their length.

CORS middleware makes its configured policy authoritative for requests with an Origin, including completed deferred responses and upstream proxy fields. It removes existing allow-origin, credentials, expose, methods, headers, and max-age fields before applying the permitted grant. Denied origins retain no grant fields; requests without Origin preserve handler fields and add `Vary: Origin`. Forwarding middleware trusts only peers matching `trusted_proxies`; an empty list trusts nobody.

Server construction failures release captured route state and initialized descriptors. With `port = 0`, ring zero selects one ephemeral listener port and every other ring binds that same port, including when sharing the io_uring worker pool. Startup failure and early shutdown release workers awaiting port publication.

Ring submission interruptions still allow completion processing. Temporary resource-pressure errors (`EAGAIN`, `EBUSY`, and `ENOMEM`) drain available completions before retrying, with a one-millisecond backoff when no completions are available. A continuous second without a successful submission, or an unexpected permanent submission error, logs a diagnostic and ends the server with `fatal_internal_exception`.

Asynchronous static DELETE resolves and pins a nested parent directory beneath
the mount before unlinking the basename. A directory replaced with a symlink
between validation and submission cannot redirect deletion outside the mount.
Files directly under the mounted root reuse its existing descriptor.
