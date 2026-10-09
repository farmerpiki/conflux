# HTTP Security Corpus

This corpus tracks parser/security cases that must remain covered by tests or fuzz
inputs before v1. It is intentionally request-smuggling focused because the HTTP
server is web-facing and the parser accepts hostile input.

## Covered in the HTTP parser/security E2E suite

The primary raw-wire cases live in `tests/http_parser_rejection_e2e.cxx`.
Timeout behavior is split into `tests/http_slowloris_e2e.cxx` and the focused
HTTP lifecycle tests; configuration defaults live in `tests/config_test.cxx`.

### Request line and headers

- request target longer than the configured line limit returns `414`;
- incomplete request lines are capped by the same configured line limit and return
  `414` instead of waiting for the full header terminator;
- malformed method token returns `400`;
- empty request target returns `400`;
- oversized single header line returns `431`;
- incomplete header lines and incremental header counts are capped before the
  final header terminator and return `431`;
- excessive header count returns `431`;
- obsolete folded header lines return `400`;
- NUL bytes in headers return `400`;
- header lines without `:` return `400`;
- field names containing spaces before `:` return `400`;
- HTTP/1.1 requests with missing, duplicate, or syntactically invalid `Host` return `400`;
- absolute-form requests use the request-target authority for routing and redirects.

### Framing and smuggling

- malformed `Content-Length` returns `400`;
- duplicate `Content-Length` returns `400`, even when values match;
- any request containing both `Content-Length` and `Transfer-Encoding` returns
  `400`;
- a `Content-Length` + `Transfer-Encoding` smuggling attempt followed by a
  pipelined request is closed before the pipelined request can execute;
- unsupported transfer codings return `400`;
- transfer codings after `chunked` return `400`;
- duplicate `Transfer-Encoding` headers return `400`;
- empty transfer-coding tokens return `400`;
- `Transfer-Encoding: CHUNKED` is accepted as the canonical case-insensitive
  form.

`tests/http_protocol_e2e.cxx` also covers streaming uploads with headers and body
received together:
`POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\nConnection: close\r\n\r\nZ\r\n`.
The pending `100 Continue` send retains its storage until completion, followed
by a complete `400` response. An oversized chunk similarly produces a complete
`413` response. Successful uploads send their final response before the next
pipelined request, including when the upload handler returns a deferred response.

### Chunked body bounds

- too many chunks return `400`;
- oversized trailers return `400`;
- huge declared chunks return `413`;
- chunk extensions accept permitted whitespace before the semicolon, including
  on the final zero-sized chunk.

### Configured defaults

- the default server config exposes bounded request body, request-line,
  header-line, header-count, aggregate-header, chunk-count, request-timeout,
  and TLS-sniff-timeout knobs;
- the INI parser accepts those knobs in `[server]`;
- the HTTP/3 body cap is separately configurable as `[http3].max_body_size` and
  defaults to the HTTP/1 body cap.

### Timeout hardening

- `request_timeout_ms` and `tls_sniff_timeout_ms` are configured defaults and
  are exercised by the server timeout/reaping path. Dedicated raw-wire E2E
  coverage verifies incomplete-header `header_timeout` and incomplete-body
  `body_timeout` rejection responses.

## Client response framing

`tests/http_client_e2e.cxx` covers rejection of
`HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n2\r\nok\r\n0\r\n\r\n`.
Blocking, asynchronous, and streaming clients reject HTTP/1.0 transfer encoding
as a protocol error in the response-header phase, including when the peer sends
`Connection: close`.

## Response cache isolation and freshness

`tests/http_response_cache_e2e.cxx` covers host isolation, exact raw query
identity, delimiter-bearing keys, and query-specific `Vary` rules. Cache keys
include the request's TLS scheme, Host authority, path, and raw query. Variant
metadata belongs to that complete request identity and is removed with its last
cached response. Hits retain elapsed freshness through `Age`, including the
origin's supplied age and apparent age from `Date`; already stale responses
are not stored. Cached responses are immutable snapshots, so body copies run
outside the shared LRU mutex and remain valid across eviction.

## Maintenance rule

When changing HTTP parser behavior, add the smallest raw-wire request here first,
then add or update the corresponding test/fuzz input. Prefer raw socket E2E
coverage for request-smuggling cases because pipeline and close behavior are part
of the contract, not just parser return codes.
