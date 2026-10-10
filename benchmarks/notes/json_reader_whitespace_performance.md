# JSON checked reader whitespace performance

On 10 October 2026, the retained iteration series reduced GCC JSON5 duplicate
case medians by 24.78–29.32%, strict wide-object decode by 6.74–12.30%, and the
borrowed array-of-objects case by 7.66%, against commit
`556e397df17c95dc37dafd7ce398857739cc87c1`. Clang's array and numeric controls
changed +0.19% and -0.19%. Its small ordered case rose 1.37% after extending the
comparison to 20 pairs; other measured Clang rows ranged from -1.46% to +2.62%.
These results do not establish a speedup for every toolchain or object shape.

The series retains the compile-time name safety check from
`bbb01a9c`, documented in [member prediction performance](json_member_prediction_performance.md),
and changes the four private checked-whitespace helpers to return the reader's
position through `std::expected<std::size_t, JsonError>`. Current callers still
check success and propagate errors exactly as before. Successful GCC results
previously cleared 368 bytes with `rep stosq`; the new result stores the position
and success flag. Public result types, error storage, limits, and class data
members retain their existing behavior.

An isolated position-only comparison against the preserved `bbb01a9c` source
baseline improved GCC JSON5 reject/last-wins medians by 24.25% and 29.98%.
The full table below compares all retained changes with the original baseline,
not the sum of percentages from separate runs.

## Empty member-name correction

The audit of the matcher found that a valid default empty `std::string_view`
can pass a null data pointer to `memcmp`, including when its length is zero.
A new typed-decoding regression test reproduced an abort under Clang UBSan:
`null pointer passed as argument 2, which is declared to never be null`.
The existing compile-time caller now normalizes an empty name to a non-null
empty literal before calling the matcher. The name's contents and length stay
unchanged. This fixes decoding `{"":123}` with null-backed empty name metadata.

All four final benchmark executables have byte-for-byte identical `.text`
sections to the position-only intermediate. The correction adds no generated
code to these existing nonempty-name benchmarks. The new regression test covers
the corrected behavior; benchmark sources stayed unchanged.

## Method

The environment and release configuration match the
[member prediction report](json_member_prediction_performance.md): Ryzen 7 5800X,
CPU 2 affinity, performance governor with boost enabled, shared Gentoo host,
Clang 22.1.8/libc++ 22/ThinLTO, and GCC 15.3.0 p8/libstdc++/no LTO.
CMake 4.3.4 and Ninja 1.13.2 used unchanged release presets and
`-O3 -DNDEBUG -g1`, without PGO. Baseline binaries were saved before editing;
candidates reused the same configured build trees.

Eight calibration samples fixed each row's batch at about 10 ms of baseline
work. Each measured process used 100 samples and 20% warmup, with five
alternating baseline/candidate pairs per row. The small ordered Clang case used
20 pairs, including the initial five, all with batch 62,500. Cells are medians
of process statistics. Percentiles describe batch mean costs, not individual
operation latency. Measured iterations = 100 × batch; warmup = 20 × batch.

Owned builds, binaries, snapshots, and raw evidence stayed in disk-cache storage
through `/tmp/conflux` until all iterations finished; cleanup occurred afterward.

## Combined timing results

All times and absolute deltas are ns per decode or parse. Negative deltas mean
less time. The `reader/direct/array_objects` row dispatches eligible strict
objects to the fast decoder, rather than isolating JsonReader.

### Clang with libc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/reject` | 18149 | 496.89 → 500.53 (+3.64) | 500.07 → 504.03 (+3.96) | 501.79 → 505.46 | 506.59 → 508.77 | +0.73% |
| `duplicate/json5/name/last_wins` | 11877 | 778.84 → 770.11 (-8.73) | 780.76 → 773.66 (-7.10) | 783.02 → 776.99 | 789.73 → 786.21 | -0.77% |
| `order/medium/declaration` | 62500 | 132.40 → 134.70 (+2.30) | 132.89 → 135.14 (+2.25) | 133.84 → 135.68 | 135.19 → 136.71 | +1.37% |
| `order/medium/shuffled` | 39841 | 149.43 → 150.61 (+1.18) | 151.15 → 151.43 (+0.28) | 152.37 → 152.45 | 154.69 → 155.84 | +0.05% |
| `order/wide64/declaration` | 6698 | 1,435.46 → 1,448.24 (+12.78) | 1,465.98 → 1,481.10 (+15.12) | 1,491.41 → 1,523.97 | 1,511.51 → 1,538.51 | +2.18% |
| `order/wide64/shuffled` | 6654 | 1,399.24 → 1,395.00 (-4.24) | 1,433.17 → 1,398.61 (-34.56) | 1,448.80 → 1,427.70 | 1,467.39 → 1,487.96 | -1.46% |
| `unknown/wide64/interleaved_ignore` | 5702 | 1,806.95 → 1,800.68 (-6.27) | 1,833.61 → 1,814.51 (-19.10) | 1,863.36 → 1,851.82 | 1,879.48 → 1,871.37 | -0.62% |
| `duplicate/name/last_wins` | 58824 | 141.49 → 145.17 (+3.68) | 141.80 → 145.66 (+3.86) | 142.34 → 146.07 | 143.83 → 148.16 | +2.62% |
| `duplicate/vector/first_wins` | 45455 | 152.18 → 153.79 (+1.61) | 153.09 → 154.27 (+1.18) | 154.16 → 154.57 | 155.90 → 156.97 | +0.27% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1437 | 6,980.19 → 6,970.56 (-9.63) | 6,983.26 → 6,973.47 (-9.79) | 6,991.22 → 6,977.66 | 7,067.78 → 7,041.78 | -0.19% |
| `decode/manual/reader/direct/array_objects` | 10396 | 955.92 → 959.69 (+3.77) | 963.16 → 963.34 (+0.18) | 971.20 → 973.08 | 988.92 → 995.06 | +0.19% |
| `parse/file/citm_catalog catalog` | 6 | 2,015,392.83 → 2,020,063.17 (+4,670.34) | 2,018,381.83 → 2,021,021.83 (+2,640.00) | 2,027,779.33 → 2,023,207.50 | 2,033,072.67 → 2,037,295.50 | -0.23% |

### GCC with libstdc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/reject` | 7924 | 1,220.58 → 919.74 (-300.84) | 1,223.97 → 921.43 (-302.54) | 1,227.55 → 923.38 | 1,239.20 → 929.17 | -24.78% |
| `duplicate/json5/name/last_wins` | 3839 | 2,542.83 → 1,802.48 (-740.35) | 2,548.70 → 1,806.23 (-742.47) | 2,559.59 → 1,809.07 | 2,591.91 → 1,818.00 | -29.32% |
| `order/medium/declaration` | 47620 | 190.28 → 189.67 (-0.61) | 190.77 → 191.62 (+0.85) | 191.49 → 193.39 | 194.05 → 197.80 | +0.99% |
| `order/medium/shuffled` | 45249 | 210.93 → 211.72 (+0.79) | 211.53 → 214.11 (+2.58) | 212.10 → 215.59 | 214.51 → 219.17 | +1.65% |
| `order/wide64/declaration` | 6979 | 1,285.42 → 1,127.60 (-157.82) | 1,296.03 → 1,130.30 (-165.73) | 1,310.28 → 1,149.07 | 1,332.20 → 1,160.76 | -12.30% |
| `order/wide64/shuffled` | 8757 | 1,118.58 → 1,054.97 (-63.61) | 1,122.39 → 1,056.79 (-65.60) | 1,151.46 → 1,073.80 | 1,159.04 → 1,101.58 | -6.74% |
| `unknown/wide64/interleaved_ignore` | 6566 | 1,481.34 → 1,398.06 (-83.28) | 1,489.45 → 1,404.45 (-85.00) | 1,495.53 → 1,418.64 | 1,519.25 → 1,457.68 | -5.14% |
| `duplicate/name/last_wins` | 41494 | 210.84 → 205.15 (-5.69) | 211.69 → 206.91 (-4.78) | 212.87 → 209.09 | 215.36 → 212.75 | -1.78% |
| `duplicate/vector/first_wins` | 43291 | 215.05 → 215.07 (+0.02) | 215.64 → 216.65 (+1.01) | 217.43 → 218.48 | 221.59 → 222.44 | +0.48% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1391 | 7,088.30 → 7,079.29 (-9.01) | 7,093.17 → 7,083.51 (-9.66) | 7,099.39 → 7,090.13 | 7,157.66 → 7,145.77 | -0.13% |
| `decode/manual/reader/direct/array_objects` | 6789 | 1,467.92 → 1,351.41 (-116.51) | 1,468.47 → 1,353.73 (-114.74) | 1,469.53 → 1,356.98 | 1,476.66 → 1,388.32 | -7.66% |
| `parse/file/citm_catalog catalog` | 5 | 2,130,719.60 → 2,134,539.00 (+3,819.40) | 2,141,115.40 → 2,137,139.80 (-3,975.60) | 2,145,998.40 → 2,140,722.60 | 2,156,991.20 → 2,159,539.80 | -0.25% |

## Small ordered Clang comparison

The initial five pairs reported a 4.67% median increase, with candidate process
medians from 134.37 to 146.02 ns. Extending to 20 pairs yielded 133.84 → 135.68 ns
(+1.37%). Baseline process medians ranged from 132.22 to 145.88 ns; candidate
medians ranged from 134.37 to 146.02 ns.

The ratio of arithmetic means rose 1.52%. A paired bootstrap with 20,000
resamples and seed `20261010` produced a 95% percentile interval of +0.02% to
+3.03% for that ratio-of-means change. The observed small cost is retained in the
report; the variation does not establish equivalence or a Clang speedup.

## Hardware counters

Each selected case ran once per binary under `perf stat`, separately from the
timing comparisons. User-mode counts include process startup, corpus setup,
measured operations, and warmup, and are divided by measured iterations plus
warmup. Multiplexed counters are estimates; cache counts can depend on placement.
IPC is instructions/cycle and CPI is cycles/instruction.

Cells show baseline → final (percentage delta), with ratios shown directly.

| Counter per decode | Clang array | GCC array | Clang JSON5 last-wins | GCC JSON5 last-wins |
|---|---:|---:|---:|---:|
| Cycles | 4,646.91 → 4,643.01 (-0.08%) | 7,021.55 → 6,559.23 (-6.58%) | 3,720.65 → 3,681.70 (-1.05%) | 12,276.62 → 8,716.98 (-29.00%) |
| Instructions | 23,882.81 → 23,872.57 (-0.04%) | 34,815.65 → 30,860.23 (-11.36%) | 13,313.78 → 13,312.59 (-0.01%) | 17,433.13 → 17,173.05 (-1.49%) |
| Branches | 5,523.06 → 5,515.55 (-0.14%) | 8,593.84 → 7,521.79 (-12.47%) | 2,469.80 → 2,471.78 (+0.08%) | 3,763.88 → 3,763.11 (-0.02%) |
| Branch misses | 4.48 → 4.47 (-0.24%) | 9.58 → 8.22 (-14.26%) | 1.41 → 1.43 (+1.14%) | 4.43 → 4.38 (-1.17%) |
| L1I load misses | 0.21 → 0.22 (+1.65%) | 0.35 → 0.35 (+0.43%) | 10.51 → 4.94 (-52.94%) | 9.65 → 8.42 (-12.80%) |
| L1D loads | 5,492.07 → 5,482.40 (-0.18%) | 8,015.95 → 7,762.98 (-3.16%) | 5,253.94 → 5,288.75 (+0.66%) | 11,892.20 → 8,924.36 (-24.96%) |
| L1D load misses | 3.72 → 3.82 (+2.68%) | 6.38 → 5.86 (-8.24%) | 3.14 → 3.13 (-0.43%) | 10.36 → 9.70 (-6.31%) |
| IPC | 5.140 → 5.142 | 4.958 → 4.705 | 3.578 → 3.616 | 1.420 → 1.970 |
| CPI | 0.195 → 0.194 | 0.202 → 0.213 | 0.279 → 0.277 | 0.704 → 0.508 |

The final GCC array used 6.58% fewer cycles and 11.36% fewer instructions; its
JSON5 case used 29.00% fewer cycles and 24.96% fewer L1 data loads. In separate
small ordered-object counter captures, Clang cycles rose 1.05% and instructions
rose 0.05%; GCC cycles rose 1.75% while instructions fell 4.14%.

Sampling used `cycles:u` at 999 Hz with DWARF call graphs and no-children
reports. The original GCC JSON5 profile attributed 30.66% of samples to
`skip_ws_checked_impl<json5>`; the position-only profile attributed 4.54% to it,
with the other largest symbols each below 8%. These are relative sample shares.
Disassembly independently confirms that successful checked whitespace no longer
contains the 46-word clearing loop. Error copy/move propagation is unchanged.

## Allocations and binary sizes

All reported allocation counts and bytes per operation matched exactly in every
final process pair. Medium rows used 1/64; wide and ignored-unknown rows 0/0;
array objects 2/1,536; numeric reuse 5/15,624. Duplicate scalar and JSON5 last-wins
rows used 1/32, and duplicate-vector first-wins 1/64. JSON5 reject used 0/0.
The DOM catalog row does not report allocation counters. Counts are local to the
benchmark process and allocator.

| Compiler / executable | Text bytes, baseline → final | ELF bytes, baseline → final |
|---|---:|---:|
| clang / `conflux_json_bench` | 2,685,373 → 2,684,781 (-592) | 10,066,160 → 10,063,664 |
| clang / `conflux_json_direct_struct_bench` | 1,245,524 → 1,244,896 (-628) | 4,436,040 → 4,433,440 |
| gcc / `conflux_json_bench` | 3,690,180 → 3,764,764 (+74,584) | 18,418,432 → 18,634,280 |
| gcc / `conflux_json_direct_struct_bench` | 2,275,012 → 2,294,624 (+19,612) | 11,028,832 → 11,091,304 |

## Rejected fixed-length variants

After the name-safety change, the GCC array profile still showed 21.29% of
sampled cycles in the generic key matcher and 15.53% in libc `memcmp`. A fixed
length template removed variable-length comparisons. GCC's array median fell
28.89% against the position-only intermediate; however, Clang's JSON5 and numeric
controls rose 5.77% and 3.89%. A static-extent span refinement retained the GCC
benefit, but a three-pair check again showed Clang increases of 6.84% and 3.77%.
The two variants generated identical Clang `.text` sections. Both were discarded.
The measurements do not establish why Clang's control costs changed.

The following representative rows use the same sampling method, against the
position-only intermediate. The string-view template has five pairs; the span
refinement has three. They are experimental results, not retained speedups.

### Clang, rejected string-view length template

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 12181 | 766.65 → 807.11 (+40.46) | 768.41 → 811.77 (+43.36) | 771.69 → 816.23 | 777.88 → 823.38 | +5.77% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1424 | 6,998.29 → 7,223.98 (+225.69) | 7,001.23 → 7,248.51 (+247.28) | 7,005.56 → 7,278.21 | 7,016.42 → 7,345.14 | +3.89% |
| `decode/manual/reader/direct/array_objects` | 10396 | 959.75 → 962.15 (+2.40) | 963.98 → 966.20 (+2.22) | 972.37 → 975.18 | 994.53 → 993.72 | +0.29% |

### GCC, rejected string-view length template

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 5483 | 1,798.31 → 1,792.68 (-5.63) | 1,800.22 → 1,794.08 (-6.14) | 1,804.04 → 1,797.42 | 1,811.65 → 1,806.88 | -0.37% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1393 | 7,076.65 → 7,078.43 (+1.78) | 7,079.10 → 7,086.31 (+7.21) | 7,085.53 → 7,096.14 | 7,152.95 → 7,176.75 | +0.15% |
| `decode/manual/reader/direct/array_objects` | 7179 | 1,367.32 → 972.94 (-394.38) | 1,369.31 → 974.01 (-395.30) | 1,373.20 → 976.45 | 1,396.85 → 992.86 | -28.89% |

### Clang, rejected span refinement

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 12316 | 754.16 → 802.99 (+48.83) | 757.62 → 808.59 (+50.97) | 761.46 → 813.51 | 769.89 → 841.35 | +6.84% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1435 | 6,991.22 → 7,220.53 (+229.31) | 6,995.34 → 7,238.54 (+243.20) | 7,002.11 → 7,266.07 | 7,024.97 → 7,310.83 | +3.77% |
| `decode/manual/reader/direct/array_objects` | 10396 | 951.64 → 958.27 (+6.63) | 963.31 → 962.90 (-0.41) | 974.13 → 972.74 | 989.13 → 992.90 | -0.14% |

### GCC, rejected span refinement

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `duplicate/json5/name/last_wins` | 5456 | 1,797.46 → 1,789.06 (-8.40) | 1,798.56 → 1,790.47 (-8.09) | 1,801.93 → 1,794.74 | 1,811.48 → 1,815.69 | -0.40% |
| `numeric/point_cloud/mixed_pretty_ws_reuse` | 1404 | 7,072.47 → 7,078.20 (+5.73) | 7,076.32 → 7,082.98 (+6.66) | 7,083.07 → 7,092.64 | 7,126.20 → 7,156.22 | +0.14% |
| `decode/manual/reader/direct/array_objects` | 7179 | 1,350.91 → 979.55 (-371.36) | 1,351.98 → 981.30 (-370.68) | 1,355.04 → 982.70 | 1,377.89 → 993.58 | -27.48% |

The earlier boolean whitespace variants were also discarded, as recorded in
the [member prediction report](json_member_prediction_performance.md).

## Validation and reproduction

The final source built the 38 focused JSON test executables warning-free with
both debug compilers and passed 491 checks each, including the new regression.
Clang used ASan and UBSan. Coverage also includes JSON5, error persistence,
duplicates, unknown fields, limits, streams, native providers, and the external
JSONTestSuite. Both release benchmark targets built warning-free. The only test
source change covers the confirmed empty-name correctness fix.

Use the release configuration from the member-prediction report, preserving
baseline executables before rebuilding the final source. Select each exact
filter and its compiler-specific table batch, alternate order, and run through
the existing artifact wrapper:

```sh
PATH="$PWD/.venv/bin:$PATH" taskset -c 2 scripts/run-build-artifact.sh \
  /tmp/conflux/release-gcc-stdcxx/benchmarks/conflux_json_direct_struct_bench \
  --json --filter duplicate/json5/name/last_wins \
  --iterations 383900 --samples 100 --batch 3839 --warmup 76780
```

Original source baseline: `556e397df17c95dc37dafd7ce398857739cc87c1`.
Name-safety intermediate: `bbb01a9c` (its binaries were saved before that commit,
so their configured embedded Git ID remained the original baseline ID).
The position-only intermediate is the final revision with
`src/json_codec_fastpath.cxx` restored from `bbb01a9c`; it is useful for isolating
the whitespace change in a separate clean checkout. The empty-name correction
has no generated-code difference in the existing benchmark corpus.

Counters ran through `.venv/bin/python scripts/bench_perf_stat.py`, requesting
user-mode cycles, instructions, branches, branch misses, L1I misses, and L1D
loads/misses. The array capture also included cache and dTLB events. Profiles
used `perf record -e cycles:u -F 999 -g --call-graph dwarf,8192` around the same
wrapped command. Debug tests ran through `scripts/run-ctest.sh` using an exact
list of the 491 JSON checks, with examples disabled, `-g1`, JSONTestSuite enabled,
and the existing dependency providers.
