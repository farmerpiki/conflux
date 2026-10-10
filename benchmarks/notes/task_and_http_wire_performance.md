# Task ownership and HTTP wire performance

Local performance evidence collected on 2026-10-10. This is development evidence,
not a release throughput or NIC/SEND_ZC claim.

The retained task change coallocates the task state and its shared ownership
control block with `std::make_shared`. It preserves the task/source/control,
completion, cancellation, and executor contracts. The allocation storage now
lasts until the last weak reference is released; the state destructor still runs
when the last strong owner releases it.

The retained HTTP change passes known-length response literals through the
existing append helper and searches only the reserved default-header prefix
when merging request headers. Request literals retain their original form.
The prefix remains valid because the vector reserves room for all defaults
and request fields before constructing that view. Header order,
duplicate fields, override behavior, and validation are preserved.

## Method

- Baseline implementation: `4a27c7eed3772ab0a78f85f5eeb4417be2822252`.
  Both sides use the corrected benchmark accounting and valid input fixtures.
- Work comparisons change only task control-block allocation. HTTP comparisons
  start from the coallocation baseline and isolate the HTTP changes.
- AMD Ryzen 7 5800X, microcode `0xa201211`, Linux `7.2.5-gentoo`, glibc 2.43,
  performance governor, boost enabled, one NUMA node. The host is shared.
- Clang 22.1.8 / libc++ 22 with ThinLTO; GCC 15.3.0 / libstdc++ without LTO.
  Resolved versions are evidence, not project pins. CMake 4.3.4, Ninja 1.13.2,
  liburing 2.14. Release flags are `-O3 -DNDEBUG -g1` plus preset/target flags;
  the existing GCC benchmark `-fno-builtin-memcpy` setting remains enabled.
- CPU 2 for isolated rows; CPUs 2–6 for pool/ring-lane handoffs; CPUs 2 and 3
  for loopback HTTP rows. Pool rows retain their existing four-worker setup.
- Calibration uses short runs, then a fixed shared iteration/batch plan for
  baseline and candidate. Each process collects 50 measured batch samples and
  10 warmup samples (20%). Each row has five alternating baseline/candidate
  process pairs. Work row measured durations were 0.423–0.671 seconds on Clang
  and 0.451–0.642 seconds on GCC. HTTP measured durations were 0.474–0.560 seconds on Clang and
  0.455–0.545 seconds on GCC.
- Tables show medians of the five process statistics. Percentiles describe
  batch-average operation cost, not individual request tail latency. Pipeline
  timings are divided by 100 requests. Synthetic file/socket loops measure
  synthesized task completions, not disk or network throughput.
- No independent builds run during the comparison matrices. Build trees, fixed
  executable copies, source snapshots, plans, raw NDJSON, and profiles are kept
  in an owned disk-cache directory for the investigation, then removed.
  Compact plans, percentile summaries, and counter summaries are retained here. `/tmp/conflux`
  is only an owned symlink to those disk build trees to avoid consuming tmpfs.
  Comparisons use fixed binaries from serial incremental builds rather than
  separate candidate worktrees. O2/PGO lanes and database reporting were not
  used for this scoped investigation.

## Profiling

The Clang persistent-completion profile attributed 14.64% of sampled user-space
cycles to callback move construction and 13.94% to move assignment. Moving the
callback out of a slot remains necessary for callback-triggered table growth.

The GCC live timeout-removal profile attributed 14.37% of user-space cycles to
`make_control_block_shared`, with allocator/free functions also material.
This led to testing coallocation without an ownership-model rewrite.

In Clang request serialization with 16 headers, unsized `string::append` and
`strlen` accounted for 11.28% and 8.30% of sampled user-space cycles. In the
small app path they accounted for 6.61% and 4.48%. User-mode profiles exclude
kernel cycles. `perf record -m 64` keeps profiling buffers below the memlock
budget required by live rings; the initial default-buffer attempt could not
initialize its ring and was excluded.

## Task and coroutine results

All values are ns/operation. Negative p50 changes are improvements. Best/p10
columns include the signed absolute change in parentheses.

### clang-libcxx

| Row / depth | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| root/task_value | 80.43 → 68.53 (-11.90) | 80.67 → 68.58 (-12.09) | 80.98 → 68.83 | -15.00% | 81.59 → 70.28 |
| root/posted_value | 81.54 → 71.48 (-10.06) | 81.81 → 71.52 (-10.29) | 82.10 → 71.57 | -12.83% | 82.98 → 71.94 |
| root/operation_value | 81.68 → 68.22 (-13.46) | 81.78 → 68.26 (-13.52) | 81.98 → 68.30 | -16.69% | 82.57 → 68.93 |
| root/task_cancelled | 72.89 → 66.50 (-6.39) | 72.94 → 66.66 (-6.28) | 73.00 → 66.80 | -8.49% | 73.42 → 67.21 |
| root/task_admit_cancel_off | 80.28 → 73.16 (-7.12) | 80.40 → 73.23 (-7.17) | 80.89 → 73.36 | -9.31% | 81.72 → 74.49 |
| root/task_admit_cancel_on | 90.39 → 84.27 (-6.12) | 90.59 → 84.54 (-6.05) | 91.22 → 85.03 | -6.79% | 92.63 → 86.20 |
| root/abandon_drop | 87.25 → 83.48 (-3.77) | 87.29 → 83.52 (-3.77) | 87.37 → 83.57 | -4.35% | 87.84 → 84.14 |
| root/cancel_hook_enabled | 133.86 → 127.23 (-6.63) | 134.04 → 127.67 (-6.37) | 135.66 → 128.53 | -5.26% | 137.59 → 129.20 |
| root/small_fn_inline | 1.33 → 1.32 (-0.01) | 1.35 → 1.33 (-0.02) | 1.43 → 1.35 | -5.59% | 1.68 → 1.50 |
| work/pool_single | 1158.86 → 1140.27 (-18.59) | 1163.54 → 1142.25 (-21.29) | 1168.64 → 1148.44 | -1.73% | 1182.39 → 1160.68 |
| work/pool_join_all_3 | 1886.42 → 1837.53 (-48.89) | 1894.96 → 1843.05 (-51.91) | 1924.43 → 1851.76 | -3.78% | 1943.57 → 1884.17 |
| work/pool_bursty_8 | 4941.49 → 4720.12 (-221.37) | 5057.87 → 4729.45 (-328.42) | 5130.87 → 4808.46 | -6.28% | 5240.56 → 4954.71 |
| work/ring_lane_roundtrip | 13766.17 → 13825.13 (+58.96) | 13874.28 → 13917.21 (+42.93) | 14115.92 → 14207.73 | +0.65% | 15230.47 → 14974.42 |
| eager_chain/flat_int | 22.86 → 22.79 (-0.07) | 22.88 → 22.81 (-0.07) | 22.95 → 22.90 | -0.22% | 23.35 → 23.31 |
| eager_chain/nested_4 | 105.07 → 105.08 (+0.01) | 105.30 → 105.33 (+0.03) | 105.80 → 105.69 | -0.10% | 108.25 → 106.88 |
| ready_task_join | 71.42 → 63.83 (-7.59) | 71.44 → 63.84 (-7.60) | 71.49 → 63.88 | -10.64% | 71.89 → 64.21 |
| synthetic_cqe_task | 111.49 → 101.16 (-10.33) | 111.79 → 101.38 (-10.41) | 112.13 → 102.50 | -8.59% | 113.08 → 103.97 |
| await_synthetic_cqes/depth_32 / 32 | 162.11 → 148.87 (-13.24) | 162.43 → 149.10 (-13.33) | 163.56 → 149.27 | -8.74% | 163.92 → 150.07 |
| await_synthetic_cqes/depth_512 / 512 | 191.53 → 176.37 (-15.16) | 191.88 → 176.49 (-15.39) | 192.12 → 177.09 | -7.82% | 193.65 → 179.63 |
| synthetic_file_read_loop/1m_4k / 256 | 121.78 → 114.68 (-7.10) | 122.78 → 115.03 (-7.75) | 122.92 → 115.66 | -5.91% | 123.46 → 116.70 |
| synthetic_socket_send_loop/1m_64k / 16 | 133.69 → 125.83 (-7.86) | 133.81 → 126.24 (-7.57) | 133.99 → 126.85 | -5.33% | 134.94 → 127.79 |
| cancel_before_completion | 100.90 → 89.62 (-11.28) | 101.11 → 89.66 (-11.45) | 101.38 → 89.75 | -11.47% | 102.30 → 90.18 |
| cancel_after_synthetic_cqe | 118.61 → 113.34 (-5.27) | 118.93 → 113.63 (-5.30) | 119.40 → 114.01 | -4.51% | 124.14 → 114.67 |
| timeout_remove_miss / 64 | 238.77 → 213.89 (-24.88) | 239.29 → 214.52 (-24.77) | 240.85 → 215.42 | -10.56% | 249.70 → 222.73 |
| timeout_remove_miss / 128 | 243.81 → 215.41 (-28.40) | 244.55 → 215.64 (-28.91) | 245.50 → 216.73 | -11.72% | 251.05 → 223.63 |

### gcc-stdcxx

| Row / depth | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| root/task_value | 86.72 → 76.42 (-10.30) | 86.87 → 76.45 (-10.42) | 87.02 → 76.58 | -12.00% | 87.61 → 76.98 |
| root/posted_value | 86.67 → 77.16 (-9.51) | 86.69 → 77.21 (-9.48) | 86.95 → 77.30 | -11.10% | 87.57 → 77.56 |
| root/operation_value | 86.86 → 81.70 (-5.16) | 87.04 → 81.76 (-5.28) | 87.28 → 81.92 | -6.14% | 87.87 → 84.87 |
| root/task_cancelled | 88.94 → 78.64 (-10.30) | 88.95 → 78.96 (-9.99) | 89.48 → 80.18 | -10.39% | 90.60 → 81.20 |
| root/task_admit_cancel_off | 90.90 → 83.63 (-7.27) | 91.36 → 83.64 (-7.72) | 91.74 → 83.77 | -8.69% | 92.54 → 84.30 |
| root/task_admit_cancel_on | 96.82 → 90.23 (-6.59) | 96.95 → 90.36 (-6.59) | 97.72 → 90.97 | -6.91% | 98.51 → 91.18 |
| root/abandon_drop | 99.62 → 87.97 (-11.65) | 99.76 → 88.06 (-11.70) | 100.18 → 88.21 | -11.95% | 101.01 → 88.73 |
| root/cancel_hook_enabled | 141.14 → 132.05 (-9.09) | 141.32 → 132.07 (-9.25) | 141.55 → 132.15 | -6.64% | 143.86 → 132.65 |
| root/small_fn_inline | 2.90 → 2.90 (+0.00) | 2.90 → 2.90 (+0.00) | 2.90 → 2.91 | +0.34% | 2.93 → 2.94 |
| work/pool_single | 1283.36 → 1159.99 (-123.37) | 1285.97 → 1163.40 (-122.57) | 1291.83 → 1169.11 | -9.50% | 1303.46 → 1180.28 |
| work/pool_join_all_3 | 2306.20 → 2236.35 (-69.85) | 2323.00 → 2246.11 (-76.89) | 2340.83 → 2276.75 | -2.74% | 2365.83 → 2297.45 |
| work/pool_bursty_8 | 4963.36 → 4911.29 (-52.07) | 5001.27 → 4930.13 (-71.14) | 5094.17 → 5004.78 | -1.75% | 5258.99 → 5316.51 |
| work/ring_lane_roundtrip | 13606.42 → 13512.51 (-93.91) | 13701.48 → 13626.86 (-74.62) | 13996.23 → 13834.71 | -1.15% | 14911.22 → 14815.67 |
| eager_chain/flat_int | 14.01 → 13.80 (-0.21) | 14.03 → 13.83 (-0.20) | 14.05 → 13.84 | -1.49% | 14.10 → 14.01 |
| eager_chain/nested_4 | 68.05 → 67.44 (-0.61) | 68.09 → 67.64 (-0.45) | 68.30 → 67.72 | -0.85% | 69.00 → 67.95 |
| ready_task_join | 82.08 → 71.79 (-10.29) | 82.45 → 71.87 (-10.58) | 82.81 → 72.03 | -13.02% | 84.46 → 72.51 |
| synthetic_cqe_task | 123.40 → 115.64 (-7.76) | 123.59 → 116.31 (-7.28) | 124.54 → 116.83 | -6.19% | 126.65 → 117.64 |
| await_synthetic_cqes/depth_32 / 32 | 199.78 → 164.10 (-35.68) | 199.96 → 164.24 (-35.72) | 200.27 → 164.62 | -17.80% | 202.21 → 166.89 |
| await_synthetic_cqes/depth_512 / 512 | 221.12 → 195.63 (-25.49) | 221.33 → 195.81 (-25.52) | 221.89 → 196.00 | -11.67% | 223.58 → 197.11 |
| synthetic_file_read_loop/1m_4k / 256 | 144.15 → 136.82 (-7.33) | 144.29 → 137.34 (-6.95) | 144.74 → 138.30 | -4.45% | 145.65 → 139.12 |
| synthetic_socket_send_loop/1m_64k / 16 | 155.26 → 145.70 (-9.56) | 155.43 → 146.22 (-9.21) | 155.89 → 146.72 | -5.88% | 156.84 → 147.72 |
| cancel_before_completion | 99.98 → 96.76 (-3.22) | 100.61 → 97.17 (-3.44) | 101.10 → 97.91 | -3.16% | 102.63 → 99.13 |
| cancel_after_synthetic_cqe | 126.64 → 118.95 (-7.69) | 127.23 → 119.08 (-8.15) | 128.41 → 119.21 | -7.16% | 129.19 → 119.65 |
| timeout_remove_miss / 64 | 237.00 → 238.28 (+1.28) | 237.14 → 238.38 (+1.24) | 237.28 → 238.49 | +0.51% | 238.14 → 239.02 |
| timeout_remove_miss / 128 | 234.09 → 239.55 (+5.46) | 234.27 → 239.69 (+5.42) | 234.54 → 239.91 | +2.29% | 235.41 → 242.69 |

The eager-chain and inline-callback rows are controls that do not exercise the
changed allocation path. Most task/source rows improve. GCC live timeout
removal is +0.51% at depth 64 and +2.29% at depth 128 (+5.37 ns); Clang improves
10.56% and 11.72%. Ring-lane latency is essentially flat. These measurements do
not justify changing scheduler defaults or claiming every kernel workload wins.

## Rejected io_uring candidates

A trivial-inline-callback relocation path made the Clang small-callback row
23.64% slower (10.87 → 13.44 ns), despite modest persistent-dispatch gains. It
was reverted. Removing redundant resets from freed slots improved Clang shared
callbacks 7.26%, but slowed its persistent dispatch roughly 2–3% and did not
improve live-ring rows consistently. That change was reverted too. The final
io_uring completion table and callback representation remain the baseline.

### Trivial callback relocation, clang-libcxx

| Row / depth | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| small_callback / 1 | 10.85 → 13.37 (+2.52) | 10.85 → 13.40 (+2.55) | 10.87 → 13.44 | +23.64% | 10.97 → 13.66 |
| shared_callback / 1 | 15.91 → 14.83 (-1.08) | 15.93 → 14.88 (-1.05) | 16.02 → 14.90 | -6.99% | 16.23 → 15.17 |
| multishot_dispatch_depth_128 / 128 | 9.14 → 8.67 (-0.47) | 9.14 → 8.68 (-0.46) | 9.16 → 8.70 | -5.02% | 9.21 → 8.73 |

### Slot cleanup, clang-libcxx

| Row / depth | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| small_callback | 10.80 → 10.57 (-0.23) | 10.81 → 10.58 (-0.23) | 10.82 → 10.59 | -2.13% | 10.86 → 10.78 |
| shared_callback | 15.97 → 14.89 (-1.08) | 16.01 → 14.91 (-1.10) | 16.12 → 14.95 | -7.26% | 16.50 → 15.15 |
| large_callback | 16.52 → 16.36 (-0.16) | 16.55 → 16.43 (-0.12) | 16.60 → 16.52 | -0.48% | 16.77 → 16.82 |
| multishot_dispatch_depth_8 / 8 | 9.07 → 9.28 (+0.21) | 9.08 → 9.29 (+0.21) | 9.08 → 9.30 | +2.42% | 9.13 → 9.36 |
| multishot_dispatch_depth_32 / 32 | 9.14 → 9.36 (+0.22) | 9.16 → 9.37 (+0.21) | 9.17 → 9.38 | +2.29% | 9.24 → 9.43 |
| multishot_dispatch_depth_128 / 128 | 9.03 → 9.28 (+0.25) | 9.04 → 9.30 (+0.26) | 9.05 → 9.32 | +2.98% | 9.10 → 9.37 |
| multishot_dispatch_depth_512 / 512 | 8.99 → 9.27 (+0.28) | 8.99 → 9.28 (+0.29) | 9.00 → 9.30 | +3.33% | 9.03 → 9.36 |
| completion_dispatch_depth | 11.71 → 11.63 (-0.08) | 11.72 → 11.63 (-0.09) | 11.73 → 11.65 | -0.68% | 11.82 → 11.77 |
| completion_dispatch_depth / 32 | 12.29 → 12.10 (-0.19) | 12.36 → 12.12 (-0.24) | 12.48 → 12.18 | -2.40% | 14.07 → 13.70 |
| completion_dispatch_depth / 512 | 12.33 → 12.11 (-0.22) | 12.36 → 12.13 (-0.23) | 12.41 → 12.16 | -2.01% | 12.48 → 12.24 |
| nop_submit_cqe / 64 | 68.13 → 67.86 (-0.27) | 68.17 → 67.91 (-0.26) | 68.24 → 67.97 | -0.40% | 68.65 → 68.69 |
| timeout_remove_miss / 64 | 238.80 → 242.63 (+3.83) | 240.47 → 243.23 (+2.76) | 245.35 → 244.40 | -0.39% | 249.63 → 246.97 |
| nop_submit_cqe / 128 | 63.90 → 63.89 (-0.01) | 63.97 → 63.91 (-0.06) | 64.03 → 63.97 | -0.09% | 64.48 → 64.84 |
| timeout_remove_miss / 128 | 243.82 → 246.72 (+2.90) | 244.07 → 246.81 (+2.74) | 245.78 → 247.09 | +0.53% | 246.45 → 247.84 |

### Slot cleanup, gcc-stdcxx

| Row / depth | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| small_callback | 10.93 → 10.72 (-0.21) | 10.94 → 10.72 (-0.22) | 10.95 → 10.73 | -2.01% | 11.02 → 10.77 |
| shared_callback | 11.87 → 11.90 (+0.03) | 11.88 → 11.91 (+0.03) | 11.90 → 11.92 | +0.17% | 11.98 → 11.98 |
| large_callback | 15.32 → 15.51 (+0.19) | 15.34 → 15.52 (+0.18) | 15.38 → 15.55 | +1.11% | 15.53 → 15.72 |
| multishot_dispatch_depth_8 / 8 | 8.19 → 7.96 (-0.23) | 8.19 → 7.96 (-0.23) | 8.21 → 7.97 | -2.92% | 8.26 → 8.00 |
| multishot_dispatch_depth_32 / 32 | 8.26 → 8.22 (-0.04) | 8.27 → 8.27 (+0.00) | 8.28 → 8.37 | +1.09% | 8.31 → 8.42 |
| multishot_dispatch_depth_128 / 128 | 8.19 → 8.19 (+0.00) | 8.19 → 8.20 (+0.01) | 8.20 → 8.21 | +0.12% | 8.25 → 8.27 |
| multishot_dispatch_depth_512 / 512 | 8.14 → 7.96 (-0.18) | 8.15 → 7.97 (-0.18) | 8.16 → 7.98 | -2.21% | 8.19 → 8.02 |
| completion_dispatch_depth | 12.20 → 12.09 (-0.11) | 12.21 → 12.10 (-0.11) | 12.25 → 12.12 | -1.06% | 12.43 → 12.29 |
| completion_dispatch_depth / 32 | 12.09 → 12.16 (+0.07) | 12.22 → 12.34 (+0.12) | 12.30 → 12.57 | +2.20% | 12.53 → 13.28 |
| completion_dispatch_depth / 512 | 12.15 → 11.91 (-0.24) | 12.16 → 11.92 (-0.24) | 12.17 → 11.99 | -1.48% | 12.25 → 12.06 |
| nop_submit_cqe / 64 | 68.59 → 68.57 (-0.02) | 68.67 → 68.67 (+0.00) | 68.78 → 68.74 | -0.06% | 69.13 → 68.99 |
| timeout_remove_miss / 64 | 236.51 → 238.14 (+1.63) | 236.65 → 238.24 (+1.59) | 236.83 → 238.48 | +0.70% | 239.97 → 240.22 |
| nop_submit_cqe / 128 | 64.73 → 64.68 (-0.05) | 64.76 → 64.73 (-0.03) | 64.81 → 64.78 | -0.05% | 65.03 → 65.05 |
| timeout_remove_miss / 128 | 234.60 → 235.88 (+1.28) | 234.70 → 235.99 (+1.29) | 234.97 → 236.24 | +0.54% | 236.68 → 238.33 |

## Benchmark repairs

These repairs precede the relevant comparisons and are applied to both sides:

- completion warmup is counted in sink validation and runs only once;
- depth/operation scaling applies to best/p10/p50/p99, batch, and warmup metadata;
- completion, timeout, kernel-state, and synthetic-coroutine rows honor filters;
- work output includes p99 and imports the current callback-erasure module;
- client and server output includes batch percentiles and warmup metadata;
  client sample storage is allocated outside allocation-counting intervals;
- the app-path fixture supplies raw query data to the current `RequestView` API;
- response-head fixtures match the prefix consumed by real clients, excluding
  the final CRLF separator;
- workpool timing aggregates use named fields instead of stale positional
  initialization that assigned timings to the wrong members and failed to build.

HTTP static-cache eviction checks the minimum iterator directly for the empty
case, and asynchronous staggered connect keeps its source pair in a named
object. These preserve behavior while removing GCC release warnings.

## HTTP results

Client rows below compare the bounded default-header search with the post-task
baseline. They retain the original request-literal spelling. Response-parser
source is unchanged. Server/app rows compare known-length response appends
through the existing helper against the same post-task baseline.

The 16-header request improves 4.56% on Clang and 7.16% on GCC. Its allocation
count remains two and its request length remains 512 bytes; allocated storage
remains 1,160 bytes on Clang and 1,153 bytes on GCC. Response-head allocations
and bytes are also unchanged. Default overrides are essentially flat. Live
client/server results are mostly flat and do not support a throughput claim.

### Client, clang-libcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| wire_get_minimal / 1 | 146.32 → 149.58 (+3.26) | 147.31 → 150.31 (+3.00) | 147.82 → 150.88 | +2.07% | 149.48 → 152.79 |
| wire_get_16_headers / 1 | 1130.36 → 1076.98 (-53.38) | 1131.66 → 1078.77 (-52.89) | 1133.44 → 1081.70 | -4.56% | 1141.68 → 1093.11 |
| wire_get_defaults_override / 1 | 1140.82 → 1139.31 (-1.51) | 1142.45 → 1140.41 (-2.04) | 1144.37 → 1142.24 | -0.19% | 1148.87 → 1146.59 |
| wire_post_64k / 1 | 652.12 → 634.75 (-17.37) | 653.00 → 635.94 (-17.06) | 654.65 → 636.92 | -2.71% | 659.45 → 639.22 |
| head_simple_cl / 1 | 276.07 → 282.48 (+6.41) | 276.59 → 282.94 (+6.35) | 277.35 → 283.86 | +2.35% | 280.27 → 285.99 |
| head_64_headers / 1 | 3838.22 → 3837.51 (-0.71) | 3841.91 → 3844.75 (+2.84) | 3848.96 → 3848.94 | -0.00% | 3877.81 → 3872.79 |
| head_32_set_cookie / 1 | 2639.29 → 2660.97 (+21.68) | 2643.27 → 2665.52 (+22.25) | 2648.98 → 2673.77 | +0.94% | 2695.12 → 2690.12 |
| live_get_64b / 1 | 66810.22 → 67385.90 (+575.68) | 67171.10 → 67719.46 (+548.36) | 67867.81 → 68275.31 | +0.60% | 69116.68 → 69741.12 |
| live_post_4k / 1 | 65999.61 → 66261.85 (+262.24) | 66563.83 → 66486.50 (-77.33) | 66828.14 → 66836.35 | +0.01% | 71318.31 → 71705.01 |
| live_resp_64_headers / 1 | 71073.80 → 71076.67 (+2.87) | 71301.21 → 71322.43 (+21.22) | 73143.42 → 71720.08 | -1.95% | 73695.55 → 73037.48 |

### Server and app, clang-libcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| get_ping / 1 | 420.77 → 404.46 (-16.31) | 426.66 → 405.76 (-20.90) | 430.07 → 407.71 | -5.20% | 436.17 → 411.04 |
| get_param / 1 | 594.28 → 550.48 (-43.80) | 595.08 → 554.40 (-40.68) | 596.48 → 556.77 | -6.66% | 598.14 → 561.03 |
| not_found / 1 | 647.39 → 633.14 (-14.25) | 648.37 → 636.27 (-12.10) | 651.46 → 638.17 | -2.04% | 658.47 → 641.25 |
| middleware_x4 / 1 | 1074.38 → 1058.01 (-16.37) | 1075.95 → 1059.13 (-16.82) | 1081.93 → 1063.19 | -1.73% | 1091.03 → 1070.66 |
| json_small / 1 | 414.23 → 392.45 (-21.78) | 415.54 → 393.39 (-22.15) | 416.46 → 395.37 | -5.06% | 424.12 → 397.33 |
| app_query_params / 1 | 1049.65 → 1042.28 (-7.37) | 1051.30 → 1047.02 (-4.28) | 1053.22 → 1049.94 | -0.31% | 1060.51 → 1056.87 |
| multipart_mixed / 1 | 3631.81 → 3672.80 (+40.99) | 3662.45 → 3694.88 (+32.43) | 3692.97 → 3728.05 | +0.95% | 3742.22 → 3754.89 |
| get_json / 1 | 12850.80 → 12867.00 (+16.20) | 12878.43 → 12875.08 (-3.35) | 12916.16 → 13106.19 | +1.47% | 13002.16 → 13275.98 |
| context_exact / 1 | 21591.56 → 21739.45 (+147.89) | 21688.82 → 21776.42 (+87.60) | 21752.24 → 21829.71 | +0.36% | 22054.89 → 22248.13 |
| pipeline_100 / 100 | 7386.02 → 7350.49 (-35.53) | 7400.49 → 7367.52 (-32.96) | 7413.00 → 7389.29 | -0.32% | 7475.55 → 7441.51 |
| post_echo_4k / 1 | 15097.22 → 15267.42 (+170.20) | 15114.76 → 15277.05 (+162.29) | 15157.16 → 15305.57 | +0.98% | 15333.62 → 15412.91 |

### Client, gcc-stdcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| wire_get_minimal / 1 | 100.59 → 97.09 (-3.50) | 100.65 → 97.26 (-3.39) | 100.78 → 97.48 | -3.27% | 101.33 → 98.42 |
| wire_get_16_headers / 1 | 683.06 → 631.42 (-51.64) | 684.20 → 632.52 (-51.68) | 685.10 → 636.08 | -7.16% | 688.91 → 640.77 |
| wire_get_defaults_override / 1 | 713.98 → 712.54 (-1.44) | 714.84 → 714.19 (-0.65) | 715.98 → 715.55 | -0.06% | 720.06 → 717.67 |
| wire_post_64k / 1 | 393.44 → 384.93 (-8.51) | 394.23 → 386.38 (-7.85) | 395.20 → 387.26 | -2.01% | 397.71 → 389.88 |
| head_simple_cl / 1 | 285.84 → 290.41 (+4.57) | 286.77 → 291.22 (+4.45) | 290.35 → 292.38 | +0.70% | 294.88 → 296.48 |
| head_64_headers / 1 | 4846.18 → 4825.57 (-20.61) | 4868.48 → 4836.82 (-31.66) | 4989.07 → 4976.39 | -0.25% | 5116.72 → 5022.51 |
| head_32_set_cookie / 1 | 2984.29 → 2863.26 (-121.03) | 2994.79 → 2865.87 (-128.92) | 3001.32 → 2871.82 | -4.31% | 3017.33 → 2890.64 |
| live_get_64b / 1 | 71089.72 → 71050.86 (-38.86) | 71603.85 → 71380.63 (-223.22) | 71938.43 → 71791.17 | -0.20% | 72771.36 → 72684.86 |
| live_post_4k / 1 | 73128.25 → 73220.57 (+92.32) | 73267.92 → 73415.53 (+147.61) | 73593.79 → 73773.90 | +0.24% | 74324.13 → 74951.96 |
| live_resp_64_headers / 1 | 75499.30 → 75331.34 (-167.96) | 75762.69 → 75435.97 (-326.72) | 75989.68 → 75771.48 | -0.29% | 76727.78 → 76329.63 |

### Server and app, gcc-stdcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| get_ping / 1 | 422.41 → 405.32 (-17.09) | 423.22 → 406.13 (-17.09) | 423.89 → 407.62 | -3.84% | 426.85 → 410.06 |
| get_param / 1 | 597.50 → 594.88 (-2.62) | 599.43 → 596.23 (-3.20) | 604.41 → 597.24 | -1.19% | 609.09 → 600.77 |
| not_found / 1 | 704.74 → 701.93 (-2.81) | 707.34 → 702.33 (-5.01) | 709.55 → 704.30 | -0.74% | 714.11 → 707.31 |
| middleware_x4 / 1 | 962.33 → 976.73 (+14.40) | 963.80 → 977.63 (+13.83) | 966.10 → 979.08 | +1.34% | 970.48 → 985.66 |
| json_small / 1 | 444.15 → 443.52 (-0.63) | 444.99 → 443.66 (-1.33) | 445.96 → 444.56 | -0.31% | 451.54 → 448.17 |
| app_query_params / 1 | 1103.41 → 1104.08 (+0.67) | 1104.33 → 1105.44 (+1.11) | 1105.85 → 1115.93 | +0.91% | 1109.94 → 1124.66 |
| multipart_mixed / 1 | 3530.92 → 3513.87 (-17.05) | 3537.47 → 3520.54 (-16.93) | 3551.90 → 3538.94 | -0.36% | 3626.84 → 3637.30 |
| get_json / 1 | 13738.45 → 13672.40 (-66.05) | 13745.13 → 13706.88 (-38.25) | 13788.25 → 13737.18 | -0.37% | 13974.55 → 13849.11 |
| context_exact / 1 | 24598.51 → 24800.04 (+201.53) | 24646.20 → 24836.31 (+190.11) | 24731.92 → 24895.87 | +0.66% | 25000.55 → 25174.26 |
| pipeline_100 / 100 | 7883.15 → 7901.43 (+18.29) | 7889.23 → 7912.51 (+23.27) | 7913.64 → 7934.17 | +0.26% | 7971.20 → 8014.58 |
| post_echo_4k / 1 | 15923.49 → 15993.65 (+70.16) | 15981.54 → 16020.48 (+38.94) | 16011.60 → 16071.65 | +0.38% | 16262.88 → 16351.61 |

### Rejected combined HTTP candidate

Changing request literals to string views together with the bounded search
improved serialization, but increased the Clang 32-cookie parser row by 9.79%.
A filtered cycle profile reproduced the slowdown (2,673.28 → 2,918.52 ns).
The response-parser instructions were identical after normalizing relocated
addresses and RIP-relative references, suggesting a code-layout effect. Request
literal changes were reverted. No forced alignment or prediction hints were
introduced.

The first server candidate used string-view `operator+=` directly. GCC
middleware was 3.93% slower and query parameters 1.92% slower. Using the existing
append helper gives the retained results above. GCC middleware remains a small
regression; the repeat below records it explicitly.

#### Combined candidate, clang-libcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| wire_get_16_headers / 1 | 1128.76 → 1037.78 (-90.98) | 1130.62 → 1038.93 (-91.69) | 1131.87 → 1040.12 | -8.11% | 1139.72 → 1045.83 |
| head_simple_cl / 1 | 273.69 → 282.15 (+8.46) | 274.07 → 283.34 (+9.27) | 274.69 → 284.30 | +3.50% | 278.15 → 286.27 |
| head_32_set_cookie / 1 | 2645.87 → 2903.44 (+257.57) | 2650.06 → 2908.00 (+257.94) | 2655.88 → 2915.77 | +9.79% | 2703.20 → 2928.10 |

#### Combined candidate, gcc-stdcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| middleware_x4 / 1 | 963.34 → 999.59 (+36.25) | 964.37 → 1002.40 (+38.03) | 966.11 → 1004.05 | +3.93% | 971.18 → 1014.97 |
| app_query_params / 1 | 1101.44 → 1122.31 (+20.87) | 1102.87 → 1123.71 (+20.84) | 1103.99 → 1125.16 | +1.92% | 1107.02 → 1131.49 |

### Follow-up comparisons

Five more alternating pairs use the original shared plans. Clang timeout
removal again improves 9–13%; GCC depth 128 again regresses about 2% (4.78 ns).
Clang ping, JSON, and middleware gains repeat. Parameter extraction is mixed
between passes and is not claimed as a reliable gain. GCC ping and JSON
improve, while middleware remains 2.19% slower in this repeat.

#### Follow-up, clang-libcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| timeout_remove_miss / 64 | 238.56 → 213.04 (-25.52) | 239.72 → 214.68 (-25.04) | 240.02 → 217.32 | -9.46% | 249.26 → 221.64 |
| timeout_remove_miss / 128 | 242.67 → 214.19 (-28.48) | 244.75 → 214.39 (-30.36) | 247.94 → 216.49 | -12.68% | 251.47 → 220.94 |
| get_ping / 1 | 420.88 → 399.81 (-21.07) | 421.47 → 400.48 (-20.99) | 422.44 → 401.52 | -4.95% | 424.69 → 405.12 |
| get_param / 1 | 564.42 → 570.62 (+6.20) | 565.42 → 571.63 (+6.21) | 568.71 → 572.86 | +0.73% | 572.84 → 575.86 |
| middleware_x4 / 1 | 1094.06 → 1060.19 (-33.87) | 1095.12 → 1065.02 (-30.10) | 1099.63 → 1068.03 | -2.87% | 1109.22 → 1075.22 |
| json_small / 1 | 423.87 → 392.05 (-31.82) | 425.24 → 392.96 (-32.28) | 427.40 → 393.86 | -7.85% | 430.14 → 397.04 |

#### Follow-up, gcc-stdcxx

| Row / operations per iteration | Best base → candidate (Δ ns) | p10 base → candidate (Δ ns) | p50 base → candidate | p50 Δ | p99 base → candidate |
|---|---:|---:|---:|---:|---:|
| timeout_remove_miss / 64 | 235.53 → 235.96 (+0.43) | 235.69 → 236.05 (+0.36) | 235.90 → 236.19 | +0.12% | 236.75 → 236.82 |
| timeout_remove_miss / 128 | 233.16 → 238.18 (+5.02) | 233.48 → 238.24 (+4.76) | 233.65 → 238.43 | +2.05% | 234.79 → 239.18 |
| get_ping / 1 | 419.35 → 403.84 (-15.51) | 419.95 → 404.88 (-15.07) | 421.02 → 406.16 | -3.53% | 424.37 → 409.51 |
| get_param / 1 | 599.92 → 594.68 (-5.24) | 600.17 → 595.87 (-4.30) | 603.50 → 597.93 | -0.92% | 609.12 → 600.81 |
| middleware_x4 / 1 | 956.74 → 978.23 (+21.49) | 957.93 → 979.79 (+21.86) | 960.41 → 981.46 | +2.19% | 965.71 → 987.67 |
| json_small / 1 | 442.37 → 432.55 (-9.82) | 443.29 → 434.98 (-8.31) | 444.87 → 436.00 | -1.99% | 447.93 → 439.18 |

## Counter diagnostics

One filtered `perf stat` process per binary/row, using four times the original
batch size, 50 samples, and 20% warmup. Counters include startup and warmup and
are divided by measured plus warmup operations, so these are approximate
per-operation values. Warmup for app rows is taken from the explicit command.
All ten requested user-space events were counted: cycles, instructions,
branches, branch misses, cache references/misses, L1 data loads/misses, and
DTLB loads/misses. Events are multiplexed and scaled. No kernel/syscall counter
claim is made. Small cache/TLB counts are particularly sensitive to noise.

Task-value instructions fall 8.78% on Clang and 10.77% on GCC; request-build
instructions fall 4.06% and 6.54%. The unchanged cookie parser has essentially
unchanged instruction counts. GCC timeout removal uses fewer instructions but
more cycles and L1 misses, consistent with the repeated wall-time penalty.
Clang ping uses fewer instructions but this single multiplexed counter run is
slower, unlike its two uninstrumented matrices. Thus the counter run supports
reduced work, not a guaranteed latency improvement on every invocation.

| Compiler / row | User cycles base → candidate | Instructions base → candidate (Δ) | CPI base → candidate | Branch misses base → candidate | Cache misses base → candidate | L1 misses base → candidate | DTLB misses base → candidate |
|---|---:|---:|---:|---:|---:|---:|---:|
| clang-libcxx / root_task_value | 370.73 → 313.50 | 1036.09 → 945.07 (-8.78%) | 0.358 → 0.332 | 0.056 → 0.056 | 0.081 → 0.083 | 0.127 → 0.126 | 0.001 → 0.001 |
| clang-libcxx / timeout_remove_miss | 731.33 → 616.65 | 2170.96 → 1915.70 (-11.76%) | 0.337 → 0.322 | 0.396 → 0.393 | 0.702 → 1.218 | 31.057 → 34.306 | 0.022 → 0.030 |
| clang-libcxx / wire_get_16_headers | 5270.55 → 5085.08 | 19578.57 → 18783.99 (-4.06%) | 0.269 → 0.271 | 4.839 → 5.859 | 1.222 → 1.202 | 2.117 → 8.002 | 0.017 → 0.015 |
| clang-libcxx / head_32_set_cookie | 12528.94 → 12421.94 | 50163.89 → 50161.86 (-0.00%) | 0.250 → 0.248 | 13.885 → 13.613 | 3.180 → 3.230 | 11.264 → 5.379 | 0.041 → 0.042 |
| clang-libcxx / get_ping | 2010.12 → 2034.78 | 5531.34 → 5398.20 (-2.41%) | 0.363 → 0.377 | 0.438 → 2.334 | 0.497 → 0.486 | 0.807 → 0.882 | 0.006 → 0.006 |
| clang-libcxx / middleware_x4 | 5060.32 → 4982.33 | 14800.17 → 14528.41 (-1.84%) | 0.342 → 0.343 | 4.330 → 6.557 | 1.257 → 1.259 | 3.503 → 2.482 | 0.018 → 0.019 |
| gcc-stdcxx / root_task_value | 406.01 → 359.56 | 1063.83 → 949.29 (-10.77%) | 0.382 → 0.379 | 0.062 → 0.063 | 0.090 → 0.091 | 0.156 → 0.158 | 0.001 → 0.001 |
| gcc-stdcxx / timeout_remove_miss | 655.99 → 683.06 | 2103.01 → 2034.52 (-3.26%) | 0.312 → 0.336 | 0.319 → 0.388 | 0.688 → 0.874 | 30.698 → 34.376 | 0.031 → 0.027 |
| gcc-stdcxx / wire_get_16_headers | 3205.77 → 2964.83 | 13039.33 → 12186.25 (-6.54%) | 0.246 → 0.243 | 2.525 → 4.452 | 0.749 → 0.736 | 2.551 → 1.287 | 0.010 → 0.010 |
| gcc-stdcxx / head_32_set_cookie | 13966.38 → 13387.14 | 50897.35 → 50854.39 (-0.08%) | 0.274 → 0.263 | 42.261 → 42.475 | 3.393 → 3.463 | 5.890 → 5.745 | 0.044 → 0.041 |
| gcc-stdcxx / get_ping | 1965.49 → 1877.26 | 5846.38 → 5795.85 (-0.86%) | 0.336 → 0.324 | 0.329 → 0.328 | 0.479 → 0.489 | 0.845 → 0.814 | 0.006 → 0.006 |
| gcc-stdcxx / middleware_x4 | 4592.49 → 4732.74 | 13696.33 → 13649.66 (-0.34%) | 0.335 → 0.347 | 1.812 → 2.807 | 1.155 → 1.178 | 4.109 → 2.019 | 0.017 → 0.017 |

## Shared measurement plans

The following batch sizes apply to both binaries in each compiler lane. Every
main/follow-up process uses `--iterations 50*batch --samples 50 --batch batch
--warmup 10*batch`; operation counts multiply by the listed operations per
iteration. Work and synthetic rows use `--filter` with the row name. Timeout
rows use `--filter timeout_remove_miss --depth N --config-name depth_N`.
HTTP client/app rows use `--case`; server rows use `--only`. Work pool/ring-lane
rows use CPUs 2–6, live HTTP rows use CPUs 2 and 3, and other rows use CPU 2.
Executable names follow the source benchmark target names: work rows use
`conflux_work_benchmarks`, coroutine rows use `conflux_synthetic_cqe_coro_bench`,
and timeout rows use `conflux_uring_timeout_bench`. HTTP rows use
`conflux_http_client_bench`, `conflux_http_app_path_bench`, and
`conflux_http_server_bench`, respectively.

| Group / row | Operations per iteration | Clang batch | GCC batch |
|---|---:|---:|---:|
| work / root/task_value | 1 | 146499 | 130771 |
| work / root/posted_value | 1 | 141644 | 129099 |
| work / root/operation_value | 1 | 145244 | 121818 |
| work / root/task_cancelled | 1 | 149881 | 123840 |
| work / root/task_admit_cancel_off | 1 | 132346 | 119489 |
| work / root/task_admit_cancel_on | 1 | 121169 | 99971 |
| work / root/abandon_drop | 1 | 118794 | 113405 |
| work / root/cancel_hook_enabled | 1 | 78722 | 74157 |
| work / root/small_fn_inline | 1 | 6211181 | 3215435 |
| work / work/pool_single | 1 | 8629 | 9058 |
| work / work/pool_join_all_3 | 1 | 5280 | 4410 |
| work / work/pool_bursty_8 | 1 | 1991 | 1920 |
| work / work/ring_lane_roundtrip | 1 | 656 | 664 |
| work / eager_chain/flat_int | 1 | 436301 | 712759 |
| work / eager_chain/nested_4 | 1 | 93783 | 146843 |
| work / ready_task_join | 1 | 155982 | 138620 |
| work / synthetic_cqe_task | 1 | 96563 | 85013 |
| work / await_synthetic_cqes/depth_32 | 32 | 2063 | 1811 |
| work / await_synthetic_cqes/depth_512 | 512 | 112 | 100 |
| work / synthetic_file_read_loop/1m_4k | 256 | 337 | 280 |
| work / synthetic_socket_send_loop/1m_64k | 16 | 4914 | 4247 |
| work / cancel_before_completion | 1 | 110841 | 102166 |
| work / cancel_after_synthetic_cqe | 1 | 87812 | 83313 |
| work / timeout_remove_miss / depth 64 | 64 | 692 | 661 |
| work / timeout_remove_miss / depth 128 | 128 | 356 | 333 |
| http / wire_get_minimal | 1 | 70988 | 100787 |
| http / wire_get_16_headers | 1 | 9636 | 15813 |
| http / wire_get_defaults_override | 1 | 9236 | 14214 |
| http / wire_post_64k | 1 | 16364 | 25613 |
| http / head_simple_cl | 1 | 35838 | 35249 |
| http / head_64_headers | 1 | 2574 | 2025 |
| http / head_32_set_cookie | 1 | 3730 | 3498 |
| http / live_get_64b | 1 | 150 | 139 |
| http / live_post_4k | 1 | 149 | 135 |
| http / live_resp_64_headers | 1 | 136 | 131 |
| http / get_ping | 1 | 24309 | 24847 |
| http / get_param | 1 | 17832 | 17385 |
| http / not_found | 1 | 15750 | 14120 |
| http / middleware_x4 | 1 | 9533 | 10221 |
| http / json_small | 1 | 24256 | 22409 |
| http / app_query_params | 1 | 9884 | 9056 |
| http / multipart_mixed | 1 | 2824 | 2849 |
| http / get_json | 1 | 755 | 714 |
| http / context_exact | 1 | 448 | 379 |
| http / pipeline_100 | 100 | 14 | 13 |
| http / post_echo_4k | 1 | 642 | 604 |

## Validation and limitations

Final source was built warning-free in both debug profiles across 64 work,
coroutine, io_uring, file/socket, client, and HTTP test targets. Each compiler
selected 1,610 cases: 1,607 passed and three were skipped for unsupported
IOPOLL/SEND_ZC capabilities. Clang ran with ASan and UBSan; GCC used its debug
preset. Final test times were 111.25 seconds and 66.57 seconds, respectively.
The HTTP security corpus, cancellation, carrier/race/channel paths, shutdown,
SSE/WebSocket/TLS, backpressure, slowloris, and async-client coverage passed.

Release benchmark targets built warning-free in both compiler lanes, and the
matrices checked emitted operation/warmup counts against their shared plans.
All 14 touched C++ files match clang-format 21 output; `git diff --check` is
clean. Benchmark accounting/fixture repairs are separate from implementation
changes and were used on both comparison sides. No tests were modified.

Two GCC loopback processes failed to connect during warmup and produced no
retained measured samples. About 48,700 host TIME_WAIT sockets were observed;
connection pressure is a possible cause, not an established diagnosis. Short
and full-count replays subsequently passed, and the remaining fixed-plan
matrix completed. No networking sysctl was changed. A GCC diagnostic profile
that overlapped the start of a build was excluded; all comparison matrices and
counter captures ran without concurrent builds.

The final completion-table and callback code matches the baseline. Task
coallocation is retained for its broad task/coroutine gains, with the explicit
GCC timeout-removal tradeoff above. Response appends reduce instruction work
but have mixed small wall-time changes. End-to-end loopback tests, synthesized
file/socket completions, and user-space counters cannot establish production
NIC, storage, TLS, multishot, or SEND_ZC throughput. No release graphs, scheduler
defaults, ownership interfaces, or dependency constraints were changed.
