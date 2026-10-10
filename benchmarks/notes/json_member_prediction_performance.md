# JSON member prediction performance

On 10 October 2026, moving fixed member-name safety checks to compile time
reduced GCC wide-object decode medians by 5.65–14.76% and the borrowed
array-of-objects decode median by 6.27%, against commit
`556e397df17c95dc37dafd7ce398857739cc87c1`. GCC's small ordered object rose
2.67% (5.11 ns); its shuffled counterpart changed 0.05%. The result is a
tradeoff across object shapes, not a universal speedup.

The baseline GCC array profile attributed 28.44% of sampled cycles to
`fp_match_plain_key`, including its constant-propagation clone, and 9.32% to
libc `memcmp`. Assembly showed a repeated ASCII/escape safety scan over fixed
member names. The only caller now evaluates that existing safety predicate
with `if constexpr`; unsafe names still return false without advancing the
cursor, preserving the reader fallback. Name metadata was already consteval.
Bounds, closing quotes, colons, duplicate policies, and public interfaces retain
their existing behavior. The implementation changes twelve source lines.

Clang already eliminated the safety scan. Both benchmark executables have
byte-for-byte identical `.text` sections between baseline and candidate, and
unchanged text/data/BSS sizes. Their timing differences are reported below;
this experiment establishes no Clang code-generation improvement.

## Method

- AMD Ryzen 7 5800X, CPU affinity 2, microcode `0xa201211`, one NUMA node.
- Linux `7.2.5-gentoo`, glibc 2.43; performance governor, boost enabled.
- Shared host; no other owned builds or benchmarks during measurement.
- Clang 22.1.8/libc++ 22/ThinLTO; GCC 15.3.0 p8/libstdc++/no LTO.
- CMake 4.3.4, Ninja 1.13.2; unchanged release presets with `-O3 -DNDEBUG -g1`.
- Baseline built first; candidate rebuilt incrementally in the same configured
  release trees. Baseline executables were preserved. Benchmark sources stayed
  unchanged; no PGO. Each compiler is compared separately.
- Eight calibration samples fix each row's batch at about 10 ms of baseline
  work. Each measured process uses 100 samples and warmup of 20% of its
  measured iterations. Five alternating baseline/candidate pairs per row.
- Cells contain medians of five process statistics; percentiles describe batch
  mean costs. Iterations = 100 × batch; warmup = 20 × batch.
- Builds and evidence remained in disk-cache storage through `/tmp/conflux`
  for the iteration series, with cleanup deferred until the series finished.

## Timings

All times and absolute deltas are ns per decode or parse. Negative deltas mean
less time. The `reader/direct/array_objects` row dispatches eligible strict
objects to the fast decoder; it is not an isolated JsonReader benchmark.

### Clang with libc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `order/medium/declaration` | 52632 | 134.55 → 132.68 (-1.87) | 135.35 → 133.11 (-2.24) | 136.02 → 134.03 | 137.35 → 135.37 | -1.46% |
| `order/medium/shuffled` | 50000 | 147.43 → 148.62 (+1.19) | 148.34 → 149.58 (+1.24) | 149.23 → 151.00 | 151.54 → 153.81 | +1.19% |
| `order/wide64/declaration` | 6836 | 1,434.36 → 1,397.73 (-36.63) | 1,449.20 → 1,405.85 (-43.35) | 1,454.19 → 1,436.18 | 1,496.28 → 1,455.38 | -1.24% |
| `order/wide64/shuffled` | 6524 | 1,440.90 → 1,436.87 (-4.03) | 1,449.78 → 1,448.87 (-0.91) | 1,488.44 → 1,466.80 | 1,508.95 → 1,502.54 | -1.45% |
| `unknown/wide64/interleaved_ignore` | 5456 | 1,783.40 → 1,783.43 (+0.03) | 1,804.26 → 1,788.07 (-16.19) | 1,836.73 → 1,819.65 | 1,894.67 → 1,842.83 | -0.93% |
| `unknown/wide64/interleaved_reject` | 47394 | 182.86 → 183.09 (+0.23) | 183.16 → 183.39 (+0.23) | 183.42 → 183.78 | 185.21 → 186.14 | +0.20% |
| `duplicate/name/last_wins` | 52632 | 141.23 → 143.15 (+1.92) | 141.60 → 143.31 (+1.71) | 142.08 → 143.72 | 143.96 → 145.63 | +1.15% |
| `duplicate/vector/first_wins` | 52357 | 152.95 → 152.20 (-0.75) | 153.64 → 152.66 (-0.98) | 154.08 → 154.45 | 155.51 → 155.11 | +0.24% |
| `duplicate/json5/name/last_wins` | 12316 | 778.12 → 782.65 (+4.53) | 782.16 → 785.50 (+3.34) | 785.29 → 793.18 | 792.81 → 800.54 | +1.00% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1439 | 6,972.68 → 6,979.11 (+6.43) | 6,977.68 → 6,984.87 (+7.19) | 6,984.69 → 6,996.00 | 7,055.66 → 7,031.15 | +0.16% |
| `strings/owned/escaped_long` | 615 | 16,278.82 → 16,292.15 (+13.33) | 16,281.88 → 16,296.73 (+14.85) | 16,718.36 → 16,716.50 | 16,762.57 → 16,752.34 | -0.01% |
| `decode/manual/reader/direct/array_objects` | 10396 | 958.28 → 959.43 (+1.15) | 965.60 → 967.03 (+1.43) | 973.48 → 974.86 | 996.80 → 1,000.93 | +0.14% |
| `parse/file/citm_catalog catalog` | 5 | 2,023,047.80 → 2,023,334.40 (+286.60) | 2,026,083.60 → 2,026,436.20 (+352.60) | 2,032,559.80 → 2,028,600.20 | 2,044,013.00 → 2,041,959.40 | -0.19% |

### GCC with libstdc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `order/medium/declaration` | 45249 | 189.89 → 192.47 (+2.58) | 190.47 → 194.74 (+4.27) | 191.18 → 196.29 | 193.64 → 199.33 | +2.67% |
| `order/medium/shuffled` | 45249 | 210.67 → 208.33 (-2.34) | 211.53 → 209.78 (-1.75) | 212.01 → 212.12 | 213.59 → 215.20 | +0.05% |
| `order/wide64/declaration` | 7284 | 1,296.30 → 1,112.89 (-183.41) | 1,306.31 → 1,115.03 (-191.28) | 1,313.69 → 1,119.73 | 1,336.10 → 1,137.38 | -14.76% |
| `order/wide64/shuffled` | 9067 | 1,128.19 → 1,057.67 (-70.52) | 1,142.61 → 1,065.95 (-76.66) | 1,145.66 → 1,080.89 | 1,157.49 → 1,108.59 | -5.65% |
| `unknown/wide64/interleaved_ignore` | 6239 | 1,479.06 → 1,396.56 (-82.50) | 1,483.87 → 1,402.90 (-80.97) | 1,493.73 → 1,424.12 | 1,505.53 → 1,463.97 | -4.66% |
| `unknown/wide64/interleaved_reject` | 40000 | 226.62 → 220.24 (-6.38) | 227.19 → 220.68 (-6.51) | 227.92 → 221.19 | 231.10 → 222.51 | -2.95% |
| `duplicate/name/last_wins` | 38462 | 210.79 → 201.54 (-9.25) | 211.81 → 204.01 (-7.80) | 212.66 → 206.28 | 214.09 → 210.94 | -3.00% |
| `duplicate/vector/first_wins` | 41667 | 215.95 → 210.08 (-5.87) | 217.41 → 211.54 (-5.87) | 219.38 → 213.46 | 222.76 → 216.68 | -2.70% |
| `duplicate/json5/name/last_wins` | 3825 | 2,545.43 → 2,562.04 (+16.61) | 2,550.57 → 2,573.22 (+22.65) | 2,559.18 → 2,580.33 | 2,597.30 → 2,599.16 | +0.83% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1399 | 7,093.62 → 7,086.41 (-7.21) | 7,096.53 → 7,091.97 (-4.56) | 7,103.41 → 7,099.89 | 7,161.49 → 7,126.23 | -0.05% |
| `strings/owned/escaped_long` | 1218 | 8,505.93 → 8,273.09 (-232.84) | 8,509.69 → 8,276.90 (-232.79) | 8,515.37 → 8,283.07 | 8,583.30 → 8,355.37 | -2.73% |
| `decode/manual/reader/direct/array_objects` | 6789 | 1,466.28 → 1,368.20 (-98.08) | 1,467.22 → 1,370.99 (-96.23) | 1,468.93 → 1,376.89 | 1,480.01 → 1,412.24 | -6.27% |
| `parse/file/citm_catalog catalog` | 5 | 2,130,683.60 → 2,142,133.20 (+11,449.60) | 2,136,037.80 → 2,145,050.80 (+9,013.00) | 2,140,435.80 → 2,151,364.40 | 2,161,509.60 → 2,161,942.40 | +0.51% |

## Hardware counters and profiles

One separate `perf stat` process per binary and selected row collected user-mode
counters. Counts include startup, corpus setup, measured work, and 20% warmup;
they are divided by measured iterations plus warmup. Multiplexed counts are
estimates. IPC is instructions/cycle; CPI is cycles/instruction.

Cells show baseline → candidate (percentage delta); ratio rows show values only.

| Counter per decode | Clang array | GCC array | Clang small ordered | GCC small ordered |
|---|---:|---:|---:|---:|
| Cycles | 4,636.33 → 4,639.31 (+0.06%) | 6,981.41 → 6,504.65 (-6.83%) | 651.11 → 636.41 (-2.26%) | 905.55 → 912.02 (+0.71%) |
| Instructions | 23,907.06 → 23,870.25 (-0.15%) | 34,656.14 → 30,845.44 (-11.00%) | 2,696.76 → 2,686.07 (-0.40%) | 3,559.25 → 3,422.94 (-3.83%) |
| Branches | 5,513.63 → 5,520.14 (+0.12%) | 8,531.83 → 7,530.75 (-11.73%) | 587.16 → 587.75 (+0.10%) | 848.97 → 823.47 (-3.00%) |
| Branch misses | 4.45 → 4.47 (+0.48%) | 9.32 → 8.34 (-10.50%) | 0.28 → 0.29 (+1.83%) | 0.33 → 0.33 (-1.81%) |
| L1I load misses | 0.23 → 0.22 (-5.57%) | 0.36 → 0.36 (-0.32%) | 0.05 → 0.04 (-6.06%) | 0.05 → 0.05 (+0.87%) |
| L1D loads | 5,484.59 → 5,499.70 (+0.28%) | 8,020.95 → 7,767.65 (-3.16%) | 663.44 → 661.87 (-0.24%) | 979.41 → 948.48 (-3.16%) |
| L1D load misses | 4.03 → 3.93 (-2.61%) | 6.09 → 6.19 (+1.60%) | 0.59 → 0.59 (-0.31%) | 0.69 → 0.68 (-1.48%) |
| Cache references | 13.38 → 14.00 (+4.67%) | 20.29 → 22.17 (+9.27%) | 2.28 → 2.30 (+0.93%) | 2.77 → 2.72 (-1.84%) |
| Cache misses | 1.96 → 2.03 (+3.36%) | 2.96 → 3.18 (+7.24%) | 0.34 → 0.37 (+8.21%) | 0.41 → 0.40 (-1.43%) |
| dTLB loads | 0.99 → 0.98 (-1.91%) | 1.53 → 1.48 (-3.58%) | 0.19 → 0.19 (+0.35%) | 0.22 → 0.22 (+2.09%) |
| dTLB load misses | 0.05 → 0.04 (-15.29%) | 0.06 → 0.06 (-10.35%) | 0.01 → 0.01 (+8.24%) | 0.01 → 0.01 (+5.72%) |
| IPC | 5.156 → 5.145 | 4.964 → 4.742 | 4.142 → 4.221 | 3.930 → 3.753 |
| CPI | 0.194 → 0.194 | 0.201 → 0.211 | 0.241 → 0.237 | 0.254 → 0.266 |

GCC array cycles fell 6.83% and instructions fell 11.00%. The small ordered
case used 3.83% fewer instructions but 0.71% more cycles in this counter run;
removing instructions did not establish a speedup for that case.

Sampling used `cycles:u` at 999 Hz, DWARF call graphs, and no-children reports.
The candidate GCC array profile showed struct decode 30.44%, plain-key matching
21.29%, vector decode 16.31%, libc `memcmp` 15.53%, and integer parsing 8.80%.
Clang showed struct decode 73.07% and vector decode 18.87%. Symbol shares are
relative, not absolute costs or evidence of a libc slowdown. GCC's generic
matcher shrank from 218 to 181 bytes; its raw-name safety loop is absent.

## Allocations and binary sizes

All reported allocation counts and bytes per iteration matched the baseline
exactly in every process pair. Ordered/shuffled medium rows used 1 allocation
and 64 bytes; wide decode and ignored unknown members used 0/0. Array objects
used 2/1,536; the numeric reuse control used 5/15,624. Escaped strings used
8/10,200 with Clang and 9/11,755 with GCC. The DOM catalog row does not report
allocation counters. These are benchmark-local allocation measurements.

| Compiler / executable | Text bytes, baseline → candidate | ELF bytes, baseline → candidate |
|---|---:|---:|
| clang / `conflux_json_bench` | 2,685,373 → 2,685,373 (+0) | 10,066,160 → 10,066,160 |
| clang / `conflux_json_direct_struct_bench` | 1,245,524 → 1,245,524 (+0) | 4,436,040 → 4,436,048 |
| gcc / `conflux_json_bench` | 3,690,180 → 3,764,516 (+74,336) | 18,418,432 → 18,639,288 |
| gcc / `conflux_json_direct_struct_bench` | 2,275,012 → 2,294,440 (+19,428) | 11,028,832 → 11,096,312 |

GCC text grew 2.01% in the broad benchmark and 0.85% in the focused benchmark.
The extra Clang ELF bytes in the focused binary are outside `.text`.

## Rejected whitespace experiment

A separate JsonReader experiment replaced checked-whitespace error results with
booleans and propagated the stored error at callers. Defining the small boolean
templates in the class improved its first Clang result, but the broader run
still regressed small decode cases under both compilers. It was discarded
entirely before the member-prediction comparison, including its added helper
instantiations. The table records representative rows from five alternating
pairs, against the same original baseline, using the method above.

### Clang, rejected inline boolean variant

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 12020 | 772.40 → 791.61 (+19.21) | 775.09 → 794.02 (+18.93) | 777.50 → 798.34 | 784.09 → 804.13 | +2.68% |
| `order/medium/declaration` | 58824 | 132.83 → 139.40 (+6.57) | 133.33 → 139.71 (+6.38) | 134.15 → 140.02 | 135.41 → 140.95 | +4.38% |
| `order/medium/shuffled` | 49752 | 147.74 → 151.65 (+3.91) | 148.45 → 152.06 (+3.61) | 149.22 → 152.60 | 151.68 → 154.32 | +2.27% |
| `duplicate/vector/first_wins` | 58480 | 153.23 → 159.53 (+6.30) | 153.71 → 160.12 (+6.41) | 154.10 → 160.74 | 155.50 → 162.11 | +4.31% |

### GCC, rejected inline boolean variant

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 3767 | 2,572.01 → 1,652.96 (-919.05) | 2,579.58 → 1,655.65 (-923.93) | 2,586.32 → 1,658.95 | 2,619.02 → 1,670.79 | -35.86% |
| `order/medium/declaration` | 47394 | 189.74 → 199.07 (+9.33) | 190.21 → 199.51 (+9.30) | 191.09 → 200.06 | 193.25 → 201.49 | +4.69% |
| `order/medium/shuffled` | 45249 | 211.33 → 220.18 (+8.85) | 211.84 → 220.84 (+9.00) | 212.43 → 221.48 | 214.18 → 222.95 | +4.26% |
| `duplicate/vector/first_wins` | 39841 | 215.23 → 227.10 (+11.87) | 216.98 → 227.42 (+10.44) | 218.32 → 229.26 | 221.15 → 231.20 | +5.01% |

## Validation and reproduction

Both debug compilers built the 38 focused JSON test executables warning-free
and passed 490 JSON checks each. Clang used ASan and UBSan. Existing coverage
includes unsafe raw-name prediction, escaped keys, limits, duplicate/unknown
policies, JSON5, native providers, and the external JSONTestSuite. Both release
benchmark targets also built warning-free. Tests and benchmark sources were
unchanged.

For each baseline/candidate revision, configure the existing release preset:

```sh
cmake --preset release-clang-libcxx -Wno-dev \
  -DCONFLUX_FEATURE_SET=dev-json -DCONFLUX_BUILD_TESTS=OFF \
  -DCONFLUX_BUILD_EXAMPLES=OFF -DCONFLUX_FETCH_TEST_DEPS=OFF \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -g1'
cmake --build /tmp/conflux/release-clang-libcxx \
  --target conflux_json_bench conflux_json_direct_struct_bench
PATH="$PWD/.venv/bin:$PATH" taskset -c 2 scripts/run-build-artifact.sh \
  /tmp/conflux/release-clang-libcxx/benchmarks/conflux_json_direct_struct_bench \
  --json --filter order/wide64/declaration \
  --iterations 683600 --samples 100 --batch 6836 --warmup 136720
```

Repeat with `release-gcc-stdcxx` and that compiler's table batches. Preserve the
baseline executables and alternate process order. Use `perf record -e cycles:u
-F 999 -g --call-graph dwarf,8192` for profiles and
`.venv/bin/python scripts/bench_perf_stat.py --events <events> -- <command>`
for counters. Every listed counter requested its `:u` variant.

Debug validation used the existing full `dev-all` presets with examples disabled,
`-g1`, JSONTestSuite enabled, and existing test dependency providers. Tests ran
through `scripts/run-ctest.sh` with an exact list of the 490 JSON checks.
