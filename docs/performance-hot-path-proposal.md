# Performance Hot-Path Remaining Work

Status: two profiling-gated investigations remain.

Completed completion-record, JSON reserve, WorkPool contention, and SIMD
dispatch slices are no longer retained as tasks here. Their current contracts
live in code, tests, benchmark notes, and `benchmarks/reproducibility.md`.

No optimization is accepted from intuition alone. Every implementation change
needs fixed baseline/candidate binaries, a rollback path, and release-profile
evidence on the affected toolchains.

## Task Control-Block Ownership

Current `Task`, `TaskSource`, and `TaskControl` state is held through
`std::shared_ptr<ControlBlockInterface<T>>`. Coroutine frame pooling does not
remove that separate ownership cost.

Do not start an ownership rewrite until allocation telemetry shows the control
block is material in representative task and application workloads. First run
the existing frame-pool presets against the same binaries to separate coroutine
frame cost from control-block cost.

If the gate is met, prototype an intrusive-refcounted control block for hot
internally owned tasks while preserving the public task surface. Keep shared
ownership only where a user-visible escape hatch or cross-thread state requires
it.

Required invariants:

- task result, join, abandon, cancellation, and exception semantics do not
  change;
- producer, completer, awaiter, and cancellation refcounts are race-safe;
- abandoned or cross-thread tasks cannot use freed state;
- pending-completion destruction has sanitizer and stress coverage.

Evidence must include `work`, `task_creation`, `task_chain_composition`, and
`workpool_enqueue_dequeue`, allocation counters, tail latency, and contention or
cache-line data if layout changes. Revert unless the default path passes the
correctness matrix and produces a stable release-profile win.

## PGO Promotion

PGO generation/use presets exist. The missing decision is whether any training
workload is representative and reproducible enough to promote PGO in a release
lane.

For a selected component:

1. Define and version the training inputs and iteration policy.
2. Compare PGO and equivalent non-PGO release binaries on the same idle host.
3. Record compiler, standard library, LTO mode, target CPU/ISA, CMake cache,
   binary size, build/link time, and profile-generation cost.
4. Check workloads outside the training set for overfitting.
5. Keep non-PGO release presets as the default unless the evidence is stable
   enough for CI or release-candidate reproduction.

Candidate training sets are the JSON corpus and route payloads, representative
HTTP server/concurrency workloads, `file_copy_coro`, and Work task-chain rows.
Do not combine unrelated components into one promotion ticket.

## Evidence Rules

- Release binaries are the acceptance proof; `perf-*` binaries are for symbols,
  counters, and attribution.
- Keep Clang, GCC 15, and GCC 16 results separate. LTO and no-LTO lanes are not
  interchangeable baselines.
- Use fixed before/after binaries and preserve raw NDJSON and run IDs.
- Report best, p10, median, and p99. Report median as percentage change; include
  absolute ns/iteration changes for best and p10.
- Record allocation count/bytes and tail latency for ownership changes.
- Record binary size and build time for template, dispatch, PGO, LTO, or layout
  changes.
- Do not make public performance claims without the release evidence required
  by `docs/release-checklist.md` and `benchmarks/reproducibility.md`.

For a separate baseline and candidate source tree, derive artifact locations
from the selected preset rather than assuming a checked-in build directory:

```sh
BASE_BUILD_DIR="$(python3 "$BASE_SRC/scripts/cmake-preset-build-dir.py" "$BASE_SRC" "$PRESET")"
CAND_BUILD_DIR="$(python3 "$CAND_SRC/scripts/cmake-preset-build-dir.py" "$CAND_SRC" "$PRESET")"
```

## Non-Goals

- No broad task-runtime rewrite without the allocation gate.
- No lock-free reclamation without an independently measured synchronization
  bottleneck and reviewed lifetime protocol.
- No manual branch hints, forced inline annotations, or new ISA dispatch without
  generated-code and benchmark evidence.
- No scheduler default change from a microbenchmark alone.
