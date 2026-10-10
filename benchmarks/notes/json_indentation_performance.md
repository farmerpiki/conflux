# JSON indentation performance — 2026-10-10

JSON DOM parsing spent 32.31% of sampled Clang catalog cycles in
`TreeBuilder<strict>::skip_ws_checked()`. The tokenizer now scans spaces, tabs,
and carriage returns immediately following a newline with a local cursor, then
updates position and column once. Newlines still increment the line count once;
spaces between tokens retain their original handling.

Against `5d57b9fdce83538dbdaa2c9c8a6907bf71375399`, catalog median parse time
decreased 10.11% with Clang and 5.67% with GCC. Clang real-file rows decreased
5.28–14.77%. These are local DOM parse measurements over loaded inputs, including
DOM construction and destruction; they do not measure HTTP or disk throughput.

GCC real-file results other than the catalog range from −1.22% to +0.60%.
The GCC large-number edge case increased 60.76 ns (+2.64%), duplicate keys
increased 13.74 ns (+1.50%), and the two-space-indentation case increased 1.03%.
This change favors the primary Clang lane and deep indentation; it is not a
universal improvement across inputs and toolchains. Earlier number-lexer and
general whitespace-run candidates were discarded after measurements exposed
regressions. The number lexer is unchanged.

## Environment and method

- AMD Ryzen 7 5800X, 8 cores / 16 threads, microcode `0xa201211`.
- Linux `7.2.5-gentoo`, glibc 2.43; performance governor, boost enabled.
- CPU affinity 2; shared host, no independent builds during measurement.
- Clang 22.1.8 / libc++ 22, normal release preset with ThinLTO.
- GCC 15.3.0 p8 / libstdc++, normal release preset with LTO disabled.
- CMake 4.3.4, Ninja 1.13.2; `-O3 -DNDEBUG -g1`, preset-provided flags unchanged.
- No PGO. O2/PGO profiles and public release comparisons were not measured.
- Clean release trees for each candidate; original executables preserved for comparison.
- Five baseline/candidate pairs per row, alternating execution order.
- 100 samples per process, fixed iteration counts within each compiler/row pair;
  warmup equals 20% of measured iterations. The tables give batch sizes; measured
  iterations equal 100 × batch, warmup iterations equal 20 × batch.
- Every table value is the median of the five corresponding process statistics.
  Percentiles describe batch mean parse cost, not individual request latency.
- Compiler groups are separate comparisons. Do not compare absolute times across them.
- Builds and evidence lived in an owned disk-cache directory, reached through
  `/tmp/conflux`, to avoid consuming tmpfs RAM; temporary artifacts were removed.

## Timing results

All costs and absolute deltas are ns/parse. Each cost cell shows baseline → changed.
Best and p10 cells also show the signed absolute delta. Negative deltas are improvements.

### Clang / libc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 3 | 2,335,970.67 → 1,915,585.67 (-420,385.00) | 2,338,782.67 → 2,100,001.33 (-238,781.34) | 2,341,471.00 → 2,104,693.67 | 2,357,751.67 → 2,129,366.67 | -10.11% |
| `parse/mixed_numbers (1MB)` | 1 | 6,098,015.00 → 5,695,220.00 (-402,795.00) | 6,119,256.00 → 5,700,290.00 (-418,966.00) | 6,133,292.00 → 5,709,978.00 | 6,203,323.00 → 5,737,029.00 | -6.90% |
| `parse/file/canada geo` | 1 | 10,024,519.00 → 9,390,139.00 (-634,380.00) | 10,073,491.00 → 9,422,060.00 (-651,431.00) | 10,092,567.00 → 9,453,468.00 | 10,254,761.00 → 9,593,009.00 | -6.33% |
| `parse/file/apache_builds CI` | 5 | 1,127,049.60 → 959,647.60 (-167,402.00) | 1,128,368.20 → 960,813.80 (-167,554.40) | 1,129,995.00 → 963,068.20 | 1,143,043.60 → 975,689.80 | -14.77% |
| `parse/file/twitter social` | 4 | 1,425,220.25 → 1,286,410.00 (-138,810.25) | 1,427,978.00 → 1,290,943.50 (-137,034.50) | 1,430,314.75 → 1,292,323.50 | 1,444,746.75 → 1,316,546.25 | -9.65% |
| `parse/file/github_events events` | 7 | 905,440.86 → 859,162.71 (-46,278.15) | 906,749.00 → 859,519.00 (-47,230.00) | 908,531.00 → 860,593.86 | 919,902.29 → 868,043.57 | -5.28% |
| `parse/large (~1MB nested)` | 5 | 1,252,344.40 → 1,109,530.60 (-142,813.80) | 1,255,676.80 → 1,112,047.40 (-143,629.40) | 1,258,081.20 → 1,114,135.40 | 1,275,135.40 → 1,121,535.20 | -11.44% |
| `parse/small (~4KB config)` | 390 | 15,467.93 → 13,147.14 (-2,320.79) | 15,494.49 → 13,174.35 (-2,320.14) | 15,523.21 → 13,236.75 | 15,675.96 → 13,346.28 | -14.73% |
| `parse/long_strings (1MB / 32x32KiB)` | 161 | 37,298.02 → 37,283.27 (-14.75) | 37,352.22 → 37,305.74 (-46.48) | 37,402.57 → 37,360.37 | 38,119.00 → 37,952.11 | -0.11% |
| `parse/pretty_ws (1MB indented)` | 3 | 2,198,636.67 → 2,015,690.00 (-182,946.67) | 2,203,562.33 → 2,019,083.00 (-184,479.33) | 2,279,618.33 → 2,092,474.00 | 2,314,654.00 → 2,123,569.00 | -8.21% |
| `parse/edge/large_numbers` | 73 | 81,541.41 → 81,535.10 (-6.31) | 81,569.96 → 81,559.79 (-10.17) | 81,625.53 → 81,624.59 | 81,993.22 → 82,375.16 | -0.00% |
| `parse/edge/duplicate_keys last_wins` | 14822 | 398.19 → 337.85 (-60.34) | 401.02 → 339.71 (-61.31) | 405.36 → 341.25 | 413.00 → 345.17 | -15.82% |
| `parse/edge/escaped_unicode` | 7560 | 724.97 → 690.37 (-34.60) | 729.44 → 695.10 (-34.34) | 737.11 → 700.10 | 754.09 → 709.45 | -5.02% |
| `parse/route/analytics_timeseries` | 3052 | 1,900.09 → 1,630.07 (-270.02) | 1,907.34 → 1,633.06 (-274.28) | 1,918.06 → 1,637.57 | 1,942.62 → 1,662.63 | -14.62% |

### GCC / libstdc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 1 | 4,875,763.00 → 4,616,027.00 (-259,736.00) | 4,888,348.00 → 4,621,747.00 (-266,601.00) | 4,905,639.00 → 4,627,729.00 | 4,950,584.00 → 4,679,786.00 | -5.67% |
| `parse/mixed_numbers (1MB)` | 5 | 7,252,600.80 → 7,315,348.60 (+62,747.80) | 7,261,692.00 → 7,324,044.80 (+62,352.80) | 7,270,396.20 → 7,331,098.00 | 7,335,580.40 → 7,447,183.80 | +0.83% |
| `parse/file/canada geo` | 5 | 13,328,495.00 → 13,210,339.40 (-118,155.60) | 13,369,057.20 → 13,216,186.40 (-152,870.80) | 13,390,188.80 → 13,227,083.00 | 13,765,534.60 → 13,525,452.40 | -1.22% |
| `parse/file/apache_builds CI` | 2 | 2,594,681.00 → 2,611,783.00 (+17,102.00) | 2,600,697.50 → 2,614,002.00 (+13,304.50) | 2,609,609.00 → 2,617,939.50 | 2,623,485.00 → 2,650,626.00 | +0.32% |
| `parse/file/twitter social` | 2 | 2,795,843.00 → 2,783,425.00 (-12,418.00) | 2,799,024.00 → 2,786,836.50 (-12,187.50) | 2,803,162.00 → 2,791,335.00 | 2,826,660.50 → 2,807,705.50 | -0.42% |
| `parse/file/github_events events` | 5 | 1,242,768.60 → 1,251,641.20 (+8,872.60) | 1,244,716.20 → 1,253,747.20 (+9,031.00) | 1,247,595.60 → 1,255,079.60 | 1,254,735.00 → 1,260,325.60 | +0.60% |
| `parse/large (~1MB nested)` | 3 | 2,321,771.00 → 2,325,504.33 (+3,733.33) | 2,325,788.33 → 2,327,832.00 (+2,043.67) | 2,328,613.67 → 2,330,306.67 | 2,341,477.67 → 2,345,475.33 | +0.07% |
| `parse/small (~4KB config)` | 163 | 36,557.51 → 36,859.18 (+301.67) | 36,600.48 → 36,904.61 (+304.13) | 36,656.23 → 36,945.17 | 36,919.91 → 37,320.85 | +0.79% |
| `parse/long_strings (1MB / 32x32KiB)` | 345 | 17,432.63 → 17,405.10 (-27.53) | 17,445.30 → 17,415.79 (-29.51) | 17,473.23 → 17,436.03 | 17,853.51 → 17,687.52 | -0.21% |
| `parse/pretty_ws (1MB indented)` | 2 | 3,729,985.00 → 3,769,223.50 (+39,238.50) | 3,740,039.00 → 3,778,811.50 (+38,772.50) | 3,784,021.50 → 3,822,824.00 | 3,819,057.00 → 3,867,257.50 | +1.03% |
| `parse/edge/large_numbers` | 2555 | 2,292.63 → 2,352.52 (+59.89) | 2,295.09 → 2,355.90 (+60.81) | 2,299.44 → 2,360.20 | 2,315.24 → 2,395.56 | +2.64% |
| `parse/edge/duplicate_keys last_wins` | 6398 | 914.72 → 928.75 (+14.03) | 916.65 → 930.46 (+13.81) | 918.71 → 932.45 | 923.03 → 944.56 | +1.50% |
| `parse/edge/escaped_unicode` | 4671 | 1,307.35 → 1,281.01 (-26.34) | 1,310.08 → 1,283.55 (-26.53) | 1,314.49 → 1,287.88 | 1,324.90 → 1,307.80 | -2.02% |
| `parse/route/analytics_timeseries` | 1369 | 4,260.84 → 4,289.04 (+28.20) | 4,266.41 → 4,296.62 (+30.21) | 4,274.47 → 4,304.07 | 4,299.38 → 4,336.98 | +0.69% |

## Hardware counters

One separate `perf stat` run per binary and selected filter, pinned to CPU 2.
Counters include process startup, corpus setup, warmup, and measured parsing.
They are divided by measured plus warmup iterations (1,200 for catalog/Canada;
3,066,000 for the GCC large-number row), so these are amortized whole-process
costs rather than isolated parser counters. Events use `:u`; multiplexed counters
are estimates. CPI is cycles/instruction.

Cells show baseline → changed (percentage delta).

| Counter per parse | Clang catalog | GCC catalog | GCC Canada | GCC large numbers |
|---|---:|---:|---:|---:|
| Instructions | 47,251,392.58 → 37,580,338.46 (-20.47%) | 50,507,794.63 → 44,557,034.66 (-11.78%) | 115,428,790.30 → 116,184,842.68 (+0.65%) | 26,782.24 → 26,880.03 (+0.37%) |
| Cycles | 12,039,985.94 → 9,910,964.38 (-17.68%) | 22,965,438.06 → 21,805,934.07 (-5.05%) | 51,399,833.82 → 51,268,688.44 (-0.26%) | 10,828.35 → 11,465.47 (+5.88%) |
| CPI | 0.255 → 0.264 (+3.50%) | 0.455 → 0.489 (+7.63%) | 0.445 → 0.441 (-0.90%) | 0.404 → 0.427 (+5.50%) |
| Branches | 8,933,761.16 → 8,957,763.71 (+0.27%) | 10,860,461.80 → 9,915,298.58 (-8.70%) | 23,015,993.09 → 23,028,684.32 (+0.06%) | 5,430.64 → 5,454.08 (+0.43%) |
| Branch misses | 9,771.17 → 12,583.66 (+28.78%) | 9,662.15 → 9,629.81 (-0.33%) | 19,178.55 → 21,845.88 (+13.91%) | 0.69 → 0.70 (+1.42%) |
| Cache references | 305,638.29 → 303,781.84 (-0.61%) | 348,698.96 → 347,967.97 (-0.21%) | 918,778.92 → 1,099,981.60 (+19.72%) | 106.30 → 278.54 (+162.04%) |
| Cache misses | 14,687.17 → 15,565.19 (+5.98%) | 26,933.50 → 30,917.43 (+14.79%) | 41,511.91 → 62,596.01 (+50.79%) | 1.02 → 1.02 (-0.35%) |
| L1 data loads | 16,634,804.29 → 11,482,163.59 (-30.98%) | 23,171,207.23 → 21,190,063.06 (-8.55%) | 55,851,136.60 → 56,693,834.67 (+1.51%) | 10,638.82 → 10,805.60 (+1.57%) |
| L1 data load misses | 148,021.77 → 147,811.34 (-0.14%) | 171,441.97 → 167,453.84 (-2.33%) | 459,752.16 → 606,667.38 (+31.96%) | 4.62 → 133.92 (+2800.99%) |
| dTLB loads | 3,307.87 → 2,829.48 (-14.46%) | 3,482.98 → 3,478.02 (-0.14%) | 6,165.66 → 8,510.03 (+38.02%) | 0.37 → 0.37 (-0.30%) |
| dTLB load misses | 62.62 → 60.12 (-3.99%) | 50.17 → 51.40 (+2.44%) | 2,817.03 → 4,552.03 (+61.59%) | 0.01 → 0.01 (+1.93%) |

Catalog instructions decreased 20.47% with Clang and 11.78% with GCC, with cycles
down 17.68% and 5.05%, respectively. Clang branch misses increased, but total
cycles still decreased. The GCC edge-row regression also appears in cycles
(+5.88%) and L1 data misses; its instruction count increased only 0.37%.
Cache/TLB counts vary with process and allocator placement on this shared host.

## Reproduction

Build the baseline commit and the source accompanying this note in separate
worktrees and clean release directories. Preserve each baseline executable
as `conflux_json_bench_base` beside the candidate in its allowed release profile.
For each compiler, configure and build using the same options:

```sh
preset=release-clang-libcxx
cmake --preset "$preset" -Wno-dev \
  -DCONFLUX_FEATURE_SET=dev-json \
  -DCONFLUX_BUILD_TESTS=OFF -DCONFLUX_BUILD_EXAMPLES=OFF \
  -DCONFLUX_FETCH_TEST_DEPS=OFF \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG -g1"
cmake --build "/tmp/conflux/$preset" --target conflux_json_bench

filter="parse/file/citm_catalog catalog"
batch=3
taskset -c 2 scripts/run-build-artifact.sh \
  "/tmp/conflux/$preset/benchmarks/conflux_json_bench" \
  --json --filter "$filter" --samples 100 --batch "$batch" \
  --iterations "$((100 * batch))" --warmup "$((20 * batch))"
```

Repeat with `release-gcc-stdcxx`, using its batch sizes above. Run each baseline
and candidate five times, alternating which goes first, without rebuilding or
other benchmark processes running concurrently. Keep compiler, flags, input
files, affinity, iterations, batch, and warmup identical within a comparison.

For the counter rows use `scripts/bench_perf_stat.py` with events
`cycles:u,instructions:u,branches:u,branch-misses:u,cache-references:u,cache-misses:u,`
`L1-dcache-loads:u,L1-dcache-load-misses:u,dTLB-loads:u,dTLB-load-misses:u`.
Use 100 samples, batch 10, 1,000 measured iterations, and 200 warmup iterations
for catalog/Canada; batch 25,550, 2,555,000 measured iterations, and 511,000
warmup iterations for the GCC large-number row. Retain the command and raw
counter output when reproducing; normalize by measured plus warmup iterations.

## Correctness

All 490 selected JSON runtime and conformance checks passed under both
`debug-clang-libcxx` (ASan/UBSan) and `debug-gcc-stdcxx`. Selection included
JSONTestSuite acceptance/rejection, differential corpora, JSON5 comments,
whitespace, and source locations. Both debug and release builds were warning-free.
No public API, test expectation, benchmark implementation, or numeric lexer changed.
