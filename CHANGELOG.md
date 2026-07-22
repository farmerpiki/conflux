# Changelog

All notable user-facing changes should be recorded here before a public tag.

This project is pre-v1. Breaking changes are allowed before 1.0, but they must
be called out explicitly. Security-relevant behavior changes always belong under
`Security`.

## Unreleased

### Added

- Preview release governance now has root `SECURITY.md`, `SUPPORT.md`,
  `CHANGELOG.md`, and `RELEASE_POLICY.md` entrypoints.
- Process `run` and `async_run_in` now accept explicit execution-time and
  combined captured-output limits and report one mutually exclusive stop
  reason.
- Base64 decoding now has result-bearing `try_base64_decode` and
  `try_base64url_decode` entry points that distinguish malformed input from a
  valid empty payload.
- Crypto, file-watch, SMTP, and template components now have focused API
  references linked from the component and documentation maps.

### Changed

- The module aggregate profiles now expose only application facades from
  `curated`, supported customization contracts from `extended`, and public
  component roots from `complete`. Removed leaf modules remain available
  through explicit imports.
- The curated HTTP response surface no longer transitively exposes
  `conflux.utils`; HTTP status names remain available from `conflux::http`.
- The HTTP facade no longer exposes WebSocket handshake, frame-parser, UTF-8,
  and socket/TLS send-loop machinery from `conflux::http::detail`; those
  implementation facilities now live in a support partition with no exported
  names in normal builds.
- App allocation, task/tuple traits, and route-verb mixin machinery are no
  longer exported from `conflux::http::detail`.
- The direct App defer module no longer exports its deferred-response allocation
  helper.
- App response-builder concepts and mixin types are no longer exported from the
  direct App types module; the public builder methods remain available.
- Loaded HTML templates now escape expression output by default; `raw` and
  `safe` remain explicit opt-outs, and non-HTML/inline templates remain raw.
- HTTP request objects preserve the raw query string separately from the parsed
  query view, including through reverse-proxy forwarding.
- Blocking HTTP client connection reuse is documented as the default bounded
  behavior; async requests remain one-shot per caller-owned ring.
- OpenSSL contexts, sessions, BIOs, certificates, keys, and cipher contexts now
  share stateless-deleter `std::unique_ptr` ownership from a neutral support
  module across stream TLS, HTTP/3 QUIC, deferred handoffs, and test/benchmark
  helpers; framework TLS threads also scope OpenSSL per-thread cleanup with a
  one-byte destructor guard.

### Fixed

- HTTP clients now consume informational responses correctly, reject malformed
  status lines and unsupported transfer-coding chains, and suppress bodies for
  HEAD, informational, 204, and 304 responses.
- Empty static representations now return a correct `416` response for every
  byte-range request.
- SSE event encoding now rejects line breaks in event names, emits one `data:`
  field per logical line, and preserves the configured hard queue-byte cap.
- Process descriptor mappings now validate sources/destinations, support cycles,
  and preserve mapped destinations when inherited descriptors are closed.
- File-watch shutdown and registration now synchronize descriptor access and
  discard kernel-removed watches without racing descriptor reuse.
- PostgreSQL parameters preserve the distinction between null C strings and
  empty strings, and invalid pool bounds are rejected at construction.
- Rate-limit factories reject invalid windows and overflowing request/burst
  totals instead of weakening enforcement.

### Security

- SMTP command arguments now reject control characters, whitespace, and
  caller-supplied envelope delimiters before writing to the socket.
- Trusted-forwarded-address selection now walks proxy chains from right to left
  and does not fall back to `X-Real-IP` for invalid or entirely trusted chains.
- Shared response caches now bypass authenticated, cookie-bearing, and explicit
  no-cache requests unless an application supplies a separate private-cache
  policy.
- HTML template expressions are escaped by default for loaded `.html` and
  `.htm` templates.
- HTTP client response parsing now rejects ambiguous or unsupported wire
  framing instead of accepting it as a normal response.
- OpenSSL initialization now retains supported process-exit cleanup instead of
  disabling it, so sanitizer runs release library-global allocations after all
  scoped TLS owners are destroyed.

### Removed

### Known Limitations

- Public support is limited to release SKUs and toolchain lanes with attached
  release evidence.
