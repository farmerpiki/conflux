# Prerelease Known Limitations

The first preview is scoped to package consumption and build evidence in this
repository.

- Runtime and benchmark evidence live in separate release artifacts.
- C++26 is required in both interface modes. GCC requires 16.2 or newer, and
  module builds also support Clang 21 or newer. Release evidence records the
  compiler versions checked with CMake 4.2+ and Ninja. Reflection and
  standard SIMD depend on compiler and standard-library capability probes.
- Runtime-facing components require a host that can configure and run against
  real liburing.
- DB examples and generated DB headers require `CONFLUX_POSTGRES_PROVIDER=LIBPQ`,
  libpq headers, real liburing/runtime support, and the `conflux_pg` target.
  When DB is disabled, DB examples and DB headers are skipped even if libpq is
  installed on the host.
- Header-interface package smoke is a generated compatibility-artifact lane and
  should not require import-std discovery. It is not the design center for new
  API work and is best-effort outside the component/toolchain matrix covered by
  release evidence.
