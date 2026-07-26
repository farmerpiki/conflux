# Compiler Workaround Removal Gates

Status: open maintenance TODO

Re-test these gates whenever a supported compiler point release changes and
before each preview release. A workaround is removed only after its original
failing configuration passes the focused reproducer plus the owning
configure/build/test lane.

## GCC 15 module workarounds

- `cmake/ConfluxCompilerWorkarounds.cmake`: retry the template and HTTP-send
  implementation units without source-local `-O0`. Remove each override when
  the GCC 15 release lane compiles, links, and passes its focused tests, or when
  GCC 15 leaves the supported matrix.
- `src/work/root_tasks.cxx` and `src/work/root_core.cxx`: restore direct
  `std::source_location::current()` defaults only when a consumer-TU
  reproducer links on every supported GCC 15 point release and GCC 16.
- `cmake/CompilerOptions.cmake`: retry GCC 15 ASan+UBSan module builds. Remove
  the sanitizer exclusion when the full debug test lane no longer reproduces
  the `cp/module.cc` `tree_node` ICE.

## Clang 21 module workaround

- `cmake/CompilerOptions.cmake`: retry module and installed-package smokes with
  the distribution `_FORTIFY_SOURCE` setting. Remove the explicit fortify
  override once the optimized module, generated-header, and install-tree lanes
  link without `pass_object_size` declaration mismatches.

## Evidence

Record compiler/CMake versions and the exact focused commands in the release
evidence bundle. “No longer observed in an incremental build” is not sufficient;
each removal needs a clean build of the configuration that originally failed.
