# Changelog

All notable user-facing changes should be recorded here before a public tag.

This project is pre-v1. Breaking changes are allowed before 1.0, but they must
be called out explicitly. Security-relevant behavior changes always belong under
`Security`.

## Unreleased

### Added

- Preview release governance now has root `SECURITY.md`, `SUPPORT.md`,
  `CHANGELOG.md`, and `RELEASE_POLICY.md` entrypoints.

### Changed

- The module aggregate profiles now expose only application facades from
  `curated`, supported customization contracts from `extended`, and public
  component roots from `complete`. Removed leaf modules remain available
  through explicit imports.
- The curated HTTP response surface no longer transitively exposes
  `conflux.utils`; HTTP status names remain available from `conflux::http`.

### Fixed

### Security

### Removed

### Known Limitations

- Public support is limited to release SKUs and toolchain lanes with attached
  release evidence.
