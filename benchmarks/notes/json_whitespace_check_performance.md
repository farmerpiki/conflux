# JSON whitespace check performance

On 10 October 2026, replacing the private DOM whitespace helper’s
`std::expected<void, JsonError>` result with a boolean reduced GCC real-file
parse times by 27.09–47.41% against commit `a04e0a1b51c5bcb8b5712b0a85b63ada04a2dee1`.
Clang catalog and Apache-build parse times fell 5.81% and 5.73%; its GitHub-events
row rose 0.85%, while the long-string and large-number controls stayed within 0.3%.

The baseline GCC catalog profile attributed 58.11% of sampled cycles to
`TreeBuilder<strict>::skip_ws_checked()`. Its successful return path cleared
368 bytes of error-sized result storage using `rep stosq`. The boolean removes
that result storage from successful scans. Block-comment validation compiles
only for JSON5; callers construct failures through the existing
`Tokenizer::whitespace_error()`, preserving the error fields and source coordinates.
Public parse result types remain unchanged.

These results measure strict JSON DOM parsing over loaded inputs, including DOM
construction and destruction. They describe these normal release builds on this
host, rather than HTTP or disk throughput.

## Measurement environment

- AMD Ryzen 7 5800X, 8 cores and 16 threads, microcode `0xa201211`, one NUMA node.
- Linux `7.2.5-gentoo`, glibc 2.43; performance governor, boost enabled.
- CPU affinity 2 on a shared host; no other owned builds or benchmarks during capture.
- Clang 22.1.8 with libc++ 22 and ThinLTO; GCC 15.3.0 p8 with libstdc++ and no LTO.
- CMake 4.3.4 and Ninja 1.13.2; `-O3 -DNDEBUG -g1` plus unchanged preset flags.
- Normal release profiles, without PGO. Compiler groups are separate comparisons.
- A clean baseline worktree and clean release trees for each implementation.
- Eight baseline calibration samples per row, followed by fixed iteration counts.
  Batch size targets approximately 12 ms per baseline sample.
- Five baseline and optimized pairs per row, alternating execution order; 100
  samples per process and warmup equal to 20% of measured iterations.
- Every reported statistic is the median of its five process values. Percentiles
  describe batch mean parse cost rather than individual request latency.
- Builds, profiles, and logs used an owned disk-cache directory through
  `/tmp/conflux`, keeping them off tmpfs. Temporary artifacts were removed.

## Timing results

All times and absolute deltas are ns per parse. Cells show baseline → optimized;
best and p10 also show their signed absolute delta. Negative deltas mean less
parse time. Measured iterations equal 100 × batch; warmup equals 20 × batch.

### Clang with libc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 6 | 2,137,865.83 → 2,016,187.67 (-121,678.16) | 2,142,108.83 → 2,017,049.33 (-125,059.50) | 2,145,607.00 → 2,020,960.00 | 2,157,544.33 → 2,037,000.00 | -5.81% |
| `parse/mixed_numbers (1MB)` | 2 | 5,665,088.50 → 5,624,282.00 (-40,806.50) | 5,672,668.00 → 5,630,103.50 (-42,564.50) | 5,679,525.50 → 5,635,343.00 | 5,698,030.50 → 5,692,114.50 | -0.78% |
| `parse/file/canada geo` | 2 | 9,269,333.00 → 9,266,322.50 (-3,010.50) | 9,281,961.50 → 9,276,271.00 (-5,690.50) | 9,294,369.50 → 9,286,680.50 | 9,350,054.00 → 9,368,774.50 | -0.08% |
| `parse/file/apache_builds CI` | 13 | 998,962.54 → 943,242.77 (-55,719.77) | 1,000,760.62 → 943,922.38 (-56,838.24) | 1,002,469.15 → 945,057.69 | 1,005,972.69 → 955,242.85 | -5.73% |
| `parse/file/twitter social` | 10 | 1,293,710.10 → 1,275,025.10 (-18,685.00) | 1,294,616.80 → 1,277,589.90 (-17,026.90) | 1,302,248.10 → 1,281,188.60 | 1,309,825.30 → 1,284,661.10 | -1.62% |
| `parse/file/github_events events` | 15 | 848,996.13 → 856,897.60 (+7,901.47) | 849,540.53 → 857,285.67 (+7,745.14) | 850,452.80 → 857,698.47 | 854,303.40 → 865,390.20 | +0.85% |
| `parse/large (~1MB nested)` | 11 | 1,153,730.00 → 1,088,802.73 (-64,927.27) | 1,154,778.27 → 1,089,974.91 (-64,803.36) | 1,156,221.00 → 1,091,261.91 | 1,162,721.36 → 1,096,243.09 | -5.62% |
| `parse/small (~4KB config)` | 836 | 13,445.93 → 12,597.91 (-848.02) | 13,511.83 → 12,636.46 (-875.37) | 13,586.52 → 12,658.83 | 13,726.03 → 12,774.64 | -6.83% |
| `parse/long_strings (1MB / 32x32KiB)` | 325 | 37,338.14 → 37,231.08 (-107.06) | 37,364.13 → 37,255.93 (-108.20) | 37,397.39 → 37,287.96 | 37,611.98 → 37,664.26 | -0.29% |
| `parse/pretty_ws (1MB indented)` | 7 | 2,035,955.29 → 2,023,008.00 (-12,947.29) | 2,040,510.86 → 2,027,057.14 (-13,453.72) | 2,069,578.29 → 2,057,784.71 | 2,090,438.71 → 2,079,416.71 | -0.57% |
| `parse/edge/large_numbers` | 145 | 81,506.03 → 81,525.50 (+19.47) | 81,539.46 → 81,558.88 (+19.42) | 81,594.53 → 81,616.09 | 81,803.20 → 82,305.93 | +0.03% |
| `parse/edge/duplicate_keys last_wins` | 29198 | 357.85 → 338.36 (-19.49) | 363.04 → 339.13 (-23.91) | 367.88 → 341.13 | 377.88 → 345.83 | -7.27% |
| `parse/edge/escaped_unicode` | 16394 | 684.18 → 666.53 (-17.65) | 688.09 → 668.76 (-19.33) | 692.75 → 673.06 | 699.91 → 692.93 | -2.84% |
| `parse/route/analytics_timeseries` | 6173 | 1,694.02 → 1,626.74 (-67.28) | 1,710.66 → 1,638.13 (-72.53) | 1,725.69 → 1,648.85 | 1,755.58 → 1,670.73 | -4.45% |

### GCC with libstdc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 3 | 4,619,205.67 → 2,429,061.67 (-2,190,144.00) | 4,621,480.00 → 2,430,534.67 (-2,190,945.33) | 4,624,352.00 → 2,432,027.33 | 4,636,274.33 → 2,455,658.33 | -47.41% |
| `parse/mixed_numbers (1MB)` | 2 | 7,347,544.00 → 4,390,864.00 (-2,956,680.00) | 7,360,002.50 → 4,396,214.50 (-2,963,788.00) | 7,369,760.50 → 4,402,892.00 | 7,420,120.00 → 4,421,226.00 | -40.26% |
| `parse/file/canada geo` | 1 | 13,531,225.00 → 7,703,226.00 (-5,827,999.00) | 13,550,461.00 → 7,716,871.00 (-5,833,590.00) | 13,572,683.00 → 7,732,120.00 | 13,674,664.00 → 7,768,508.00 | -43.03% |
| `parse/file/apache_builds CI` | 5 | 2,608,317.40 → 1,478,424.40 (-1,129,893.00) | 2,610,657.80 → 1,479,464.60 (-1,131,193.20) | 2,613,326.80 → 1,480,636.60 | 2,636,730.80 → 1,486,872.40 | -43.34% |
| `parse/file/twitter social` | 5 | 2,800,403.60 → 1,964,868.80 (-835,534.80) | 2,804,761.80 → 1,967,523.80 (-837,238.00) | 2,817,058.80 → 1,969,301.00 | 2,838,066.20 → 1,981,974.80 | -30.09% |
| `parse/file/github_events events` | 10 | 1,252,125.10 → 913,800.60 (-338,324.50) | 1,255,887.10 → 915,483.80 (-340,403.30) | 1,257,701.50 → 916,993.70 | 1,261,797.30 → 922,474.90 | -27.09% |
| `parse/large (~1MB nested)` | 6 | 2,328,052.50 → 1,294,758.17 (-1,033,294.33) | 2,329,166.17 → 1,295,957.00 (-1,033,209.17) | 2,331,093.17 → 1,297,703.50 | 2,364,844.83 → 1,313,529.83 | -44.33% |
| `parse/small (~4KB config)` | 318 | 36,743.87 → 20,923.08 (-15,820.79) | 36,770.12 → 20,951.02 (-15,819.10) | 36,809.50 → 20,973.17 | 37,402.94 → 21,224.87 | -43.02% |
| `parse/long_strings (1MB / 32x32KiB)` | 684 | 17,412.26 → 16,582.31 (-829.95) | 17,419.74 → 16,591.55 (-828.19) | 17,435.55 → 16,608.66 | 17,729.18 → 16,833.45 | -4.74% |
| `parse/pretty_ws (1MB indented)` | 4 | 3,804,882.75 → 2,941,428.75 (-863,454.00) | 3,812,885.25 → 2,944,754.75 (-868,130.50) | 3,826,603.75 → 2,957,701.50 | 3,862,353.25 → 2,991,364.75 | -22.71% |
| `parse/edge/large_numbers` | 4890 | 2,339.18 → 1,591.00 (-748.18) | 2,340.97 → 1,596.27 (-744.70) | 2,344.41 → 1,600.66 | 2,361.69 → 1,611.89 | -31.72% |
| `parse/edge/duplicate_keys last_wins` | 12346 | 941.38 → 507.18 (-434.20) | 942.89 → 508.62 (-434.27) | 944.43 → 513.62 | 948.02 → 527.41 | -45.62% |
| `parse/edge/escaped_unicode` | 8615 | 1,295.45 → 812.41 (-483.04) | 1,296.94 → 816.06 (-480.88) | 1,299.19 → 820.14 | 1,310.74 → 835.28 | -36.87% |
| `parse/route/analytics_timeseries` | 2741 | 4,299.23 → 2,220.60 (-2,078.63) | 4,303.33 → 2,226.92 (-2,076.41) | 4,307.87 → 2,237.38 | 4,326.44 → 2,276.34 | -48.06% |

## Hardware counters

Each selected filter ran once per binary under `perf stat`, separately from
the timing comparison. Events use `:u`. Counts include startup, corpus setup,
1,000 measured parses, and 200 warmup parses, and are divided by 1,200.
These are amortized whole-process costs; multiplexed counters are estimates.
Cache and TLB counts can vary with process and allocator placement.

Cells show baseline → optimized (percentage delta). CPI is cycles per instruction.

| Counter per parse | Clang catalog | GCC catalog | GCC Canada |
|---|---:|---:|---:|
| Instructions | 37,573,804.59 → 36,818,770.49 (-2.01%) | 44,565,697.83 → 40,003,794.78 (-10.24%) | 116,209,262.34 → 106,614,282.79 (-8.26%) |
| Cycles | 10,491,077.09 → 9,558,428.54 (-8.89%) | 21,741,416.26 → 11,440,193.57 (-47.38%) | 51,927,574.70 → 24,603,127.76 (-52.62%) |
| CPI | 0.279 → 0.260 (-7.02%) | 0.488 → 0.286 (-41.38%) | 0.447 → 0.231 (-48.36%) |
| Branches | 8,955,007.76 → 8,561,457.19 (-4.39%) | 9,912,035.11 → 9,317,031.18 (-6.00%) | 23,023,159.58 → 21,862,576.45 (-5.04%) |
| Branch misses | 11,470.84 → 12,962.16 (+13.00%) | 9,760.94 → 9,590.71 (-1.74%) | 19,253.30 → 19,441.61 (+0.98%) |
| Cache references | 304,726.17 → 304,002.76 (-0.24%) | 343,272.87 → 305,593.60 (-10.98%) | 910,910.13 → 891,364.39 (-2.15%) |
| Cache misses | 17,358.01 → 16,178.09 (-6.80%) | 28,355.18 → 17,091.39 (-39.72%) | 33,324.10 → 44,781.86 (+34.38%) |
| L1 data loads | 11,440,830.99 → 10,880,505.14 (-4.90%) | 21,143,607.06 → 11,835,549.95 (-44.02%) | 56,653,805.85 → 33,104,783.84 (-41.57%) |
| L1 data load misses | 147,577.34 → 146,495.95 (-0.73%) | 166,422.59 → 146,740.15 (-11.83%) | 461,315.06 → 443,929.47 (-3.77%) |
| dTLB loads | 3,339.52 → 3,301.15 (-1.15%) | 3,503.30 → 3,420.08 (-2.38%) | 6,221.87 → 7,723.58 (+24.14%) |
| dTLB load misses | 61.25 → 60.59 (-1.08%) | 52.15 → 51.30 (-1.63%) | 2,820.12 → 3,827.03 (+35.70%) |

GCC catalog cycles decreased 47.38%, instructions 10.24%, and L1 data loads
44.02%. Clang catalog cycles decreased 8.89%, with instructions down 2.01%.
The reduced GCC instruction count and memory traffic support the timing result.

## Reproduction

Build the baseline commit and the source accompanying this note in separate
worktrees and clean release trees. Preserve the baseline executable as
`conflux_json_bench_base` beside the optimized one in the allowed release profile.
Use the same flags and feature options for both:

```sh
preset=release-clang-libcxx
cmake --preset "$preset" -Wno-dev \
  -DCONFLUX_FEATURE_SET=dev-json \
  -DCONFLUX_BUILD_TESTS=OFF -DCONFLUX_BUILD_EXAMPLES=OFF \
  -DCONFLUX_FETCH_TEST_DEPS=OFF \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG -g1"
cmake --build "/tmp/conflux/$preset" --target conflux_json_bench

filter="parse/file/citm_catalog catalog"
batch=6
taskset -c 2 scripts/run-build-artifact.sh \
  "/tmp/conflux/$preset/benchmarks/conflux_json_bench" \
  --json --filter "$filter" --samples 100 --batch "$batch" \
  --iterations "$((100 * batch))" --warmup "$((20 * batch))"
```

Repeat with `release-gcc-stdcxx` and its batch sizes above. Run each baseline
and optimized binary five times per row, alternating which goes first.
Keep compiler, flags, inputs, CPU affinity, batch, iterations, and warmup
identical within each comparison. Build before measuring.

For hardware counters, run `scripts/bench_perf_stat.py` with events
`cycles:u,instructions:u,branches:u,branch-misses:u,cache-references:u,cache-misses:u,`
`L1-dcache-loads:u,L1-dcache-load-misses:u,dTLB-loads:u,dTLB-load-misses:u`.
Use 100 samples, batch 10, 1,000 measured iterations, and 200 warmup iterations.
Retain raw commands and counter output when reproducing; normalize by
measured plus warmup iterations.

## Correctness checks

All 490 selected JSON runtime and conformance checks passed on
`debug-clang-libcxx` with ASan and UBSan and on `debug-gcc-stdcxx`.
Coverage included JSONTestSuite positive and negative inputs, differential
corpora, strict whitespace, JSON5 block comments, and error locations.
Debug and release builds were warning-free. Test expectations, benchmark
implementations, numeric lexing, and public APIs were unchanged.
