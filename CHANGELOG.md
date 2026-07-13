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

### Fixed

### Security

### Removed

### Known Limitations

- Public support is limited to release SKUs and toolchain lanes with attached
  release evidence.
