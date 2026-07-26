# Contributing

Conflux is currently pre-v1. Public APIs may still change before v1 when the
change simplifies the final API, fixes a wrong contract, or improves the runtime
model.

Before sending changes:

- configure and build with one of the checked-in CMake presets;
- run the relevant test binary or `ctest` lane for the changed component;
- compile examples when public API or package targets change;
- use release/perf presets for benchmark claims;
- update docs when public names, behavior, packaging, or security posture
  changes.

Tests are contracts. Do not relax an existing test just to fit an
implementation change; add coverage for new behavior when the contract changes.
The fuller policy is in [`docs/project-policy.md`](docs/project-policy.md).

## First change walkthrough

1. Start with the smallest development preset that owns the change:
   `dev-core`, `dev-json`, or `dev-http`; use `dev-all` only for cross-component
   work.
2. Build the affected target, then run its test executable or the matching
   CTest label through `scripts/run-ctest.sh`.
3. Run `scripts/run-guards.sh --changed` for fast, diff-aware source and
   documentation checks. `scripts/run-guards.sh --all` runs every build-free
   guard; public API changes also require the compile-fail and package/header
   smoke owned by that component.
4. Format touched C++ with the checked-in clang-format policy, run
   `git diff --check`, and update the owning API or contract document.
5. Before committing a correctness-sensitive change, repeat the focused build
   and tests in both a Clang/libc++ and GCC/libstdc++ supported preset.

Module interface edits rebuild their import closure; private implementation-unit
edits are the fast iteration path. Build directories live below
`/tmp/conflux/<preset>`, so a focused `dev-*` preset also keeps iteration and
disk cost bounded.

## clangd and editor diagnostics

Every preset enables `CMAKE_EXPORT_COMPILE_COMMANDS`; point clangd 21 at the
selected build directory, for example:

```sh
clangd --compile-commands-dir=/tmp/conflux/dev-json
```

Use the same compiler family as the configured preset. Module completion still
depends on clangd's CMI support and can lag command-line compilation; the
repository-root `clangd-diags.py` driver is a small diagnostic probe for
reproducing that difference, not a replacement build. Treat the preset build
and the generated module dependency scan as authoritative when editor and
compiler disagree.
