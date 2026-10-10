# Prerelease Known Limitations

The first preview is scoped to package consumption and build evidence in this
repository.

- Runtime and benchmark evidence live in separate release artifacts.
- Module and import-std support remains sensitive to the compiler, standard
  library, and CMake import-std support. Module builds accept GCC 15+ and
  Clang 21+ without an upper version bound. Release evidence records the exact
  compiler versions checked with CMake 4.2+ and Ninja.
  Optional reflection currently belongs to the GCC 16 P2996 lane; optional
  standard-SIMD targets are C++26-gated.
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
