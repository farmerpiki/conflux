# JSON object member performance

On 10 October 2026, returning a member index from the private DOM object-member
parser reduced GCC object-heavy real-file parse times by 7.93–15.25% against
commit `b228dda73b7bc022e3d9842f6123c0768d225f36`. Its small-config and analytics
cases improved 17.78% and 19.42%. Clang's real-file cases ranged from 1.55%
faster to 1.72% slower, and its small-config case improved 7.97%.

The baseline GCC catalog profile attributed 24.01% of sampled cycles to
`TreeBuilder<strict>::parse_object_member()`. Within that helper, 43.96% of
samples landed on a successful-return `rep stosq` clearing 368 bytes of result
storage. Returning the existing or newly inserted staging-member index through
`std::expected<std::size_t, JsonError>` removes that clearing. The caller still
checks success before parsing the separator. Error handling, duplicate policies,
and public result types retain their existing behavior.

The change affects four source lines. An optional-error experiment retained
GCC's clearing instructions and was discarded. Combining member and separator
results removed the clearing but disrupted Clang's inlining; paired catalog
and Apache cases regressed 6.11% and 10.06%, so that version was also discarded.
The retained version preserves Clang's member-helper inlining.

These benchmarks measure strict JSON DOM parsing over loaded inputs, including
DOM construction and destruction. They do not measure HTTP or disk throughput.
The mixed-number control remains variable, as detailed below; these results do
not establish a speedup across all inputs or toolchains.

## Measurement environment

- AMD Ryzen 7 5800X, 8 cores and 16 threads, microcode `0xa201211`, one NUMA node.
- Linux `7.2.5-gentoo`, glibc 2.43; performance governor, boost enabled.
- CPU affinity 2 on a shared host; no other owned builds or benchmarks during capture.
- Clang 22.1.8 with libc++ 22 and ThinLTO; GCC 15.3.0 p8 with libstdc++ and no LTO.
- CMake 4.3.4 and Ninja 1.13.2; `-O3 -DNDEBUG -g1` plus unchanged preset flags.
- Normal release profiles without PGO, comparing each compiler separately.
- Clean baseline and candidate release trees; unchanged benchmark sources.
- Eight baseline calibration samples per row, fixing the batch to target about
  12 ms per baseline sample. Each measured process has 100 samples and warmup
  equal to 20% of its measured iterations.
- Five baseline/candidate pairs per row, alternating order. The mixed-number
  control has 25 pairs per compiler, including the initial five.
- Statistics are medians of the process statistics: five values per cell,
  or 25 for mixed numbers. Percentiles describe batch mean parse costs.
- Owned build trees, worktree, and logs used a disk-cache directory through
  `/tmp/conflux`; temporary artifacts were removed after validation.

## Timing results

All times and absolute deltas are ns per parse. Cells show baseline → optimized;
best and p10 include signed absolute deltas. Negative deltas mean less parse
time. Measured iterations equal 100 × batch; warmup equals 20 × batch.

### Clang with libc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 7 | 1,927,115.43 → 2,019,673.29 (+92,557.86) | 1,930,116.71 → 2,022,965.14 (+92,848.43) | 2,030,947.14 → 2,026,788.00 | 2,053,231.86 → 2,039,303.00 | -0.20% |
| `parse/mixed_numbers (1MB)` | 2 | 5,648,668.00 → 6,030,448.50 (+381,780.50) | 5,651,778.50 → 6,039,450.50 (+387,672.00) | 5,657,605.00 → 6,045,352.00 | 5,716,004.50 → 6,076,826.00 | +6.85% |
| `parse/file/canada geo` | 2 | 9,125,428.00 → 9,226,342.50 (+100,914.50) | 9,136,238.50 → 9,236,221.00 (+99,982.50) | 9,148,867.00 → 9,245,833.50 | 9,238,394.50 → 9,268,291.00 | +1.06% |
| `parse/file/apache_builds CI` | 13 | 955,573.54 → 941,175.77 (-14,397.77) | 956,689.46 → 941,783.85 (-14,905.61) | 958,356.46 → 943,485.46 | 964,543.38 → 953,172.08 | -1.55% |
| `parse/file/twitter social` | 10 | 1,276,007.90 → 1,265,386.00 (-10,621.90) | 1,279,844.10 → 1,267,860.70 (-11,983.40) | 1,284,409.70 → 1,273,054.40 | 1,294,090.80 → 1,282,712.50 | -0.88% |
| `parse/file/github_events events` | 15 | 840,872.27 → 855,448.27 (+14,576.00) | 841,448.60 → 855,806.93 (+14,358.33) | 842,096.53 → 856,603.73 | 847,271.60 → 867,301.13 | +1.72% |
| `parse/large (~1MB nested)` | 12 | 1,081,693.50 → 1,083,613.75 (+1,920.25) | 1,082,155.25 → 1,084,589.83 (+2,434.58) | 1,083,367.50 → 1,085,710.25 | 1,087,240.58 → 1,102,363.08 | +0.22% |
| `parse/small (~4KB config)` | 908 | 13,759.07 → 12,635.50 (-1,123.57) | 13,771.69 → 12,644.57 (-1,127.12) | 13,793.58 → 12,694.85 | 14,023.03 → 12,792.35 | -7.97% |
| `parse/long_strings (1MB / 32x32KiB)` | 324 | 37,428.18 → 37,374.94 (-53.24) | 37,449.77 → 37,410.68 (-39.09) | 37,486.90 → 37,453.29 | 37,974.39 → 37,633.17 | -0.09% |
| `parse/pretty_ws (1MB indented)` | 7 | 2,045,085.14 → 2,044,997.86 (-87.28) | 2,047,263.57 → 2,047,524.00 (+260.43) | 2,078,920.00 → 2,080,235.29 | 2,118,308.29 → 2,107,041.29 | +0.06% |
| `parse/edge/large_numbers` | 146 | 81,500.30 → 81,502.02 (+1.72) | 81,536.68 → 81,563.50 (+26.82) | 81,589.10 → 81,621.01 | 81,827.15 → 82,494.08 | +0.04% |
| `parse/edge/duplicate_keys last_wins` | 33241 | 335.42 → 337.07 (+1.65) | 338.08 → 338.67 (+0.59) | 339.78 → 340.14 | 343.32 → 344.83 | +0.11% |
| `parse/edge/escaped_unicode` | 16621 | 674.43 → 685.06 (+10.63) | 676.67 → 686.37 (+9.70) | 680.06 → 688.91 | 687.22 → 696.16 | +1.30% |
| `parse/route/analytics_timeseries` | 7349 | 1,612.33 → 1,631.17 (+18.84) | 1,619.89 → 1,634.38 (+14.49) | 1,630.17 → 1,638.56 | 1,637.80 → 1,649.47 | +0.51% |

### GCC with libstdc++

| Filter | Batch | Best (Δ ns) | p10 (Δ ns) | p50 | p99 | Δ p50 |
|---|---:|---:|---:|---:|---:|---:|
| `parse/file/citm_catalog catalog` | 5 | 2,457,564.60 → 2,135,384.60 (-322,180.00) | 2,459,855.00 → 2,139,674.40 (-320,180.60) | 2,462,073.20 → 2,145,860.20 | 2,493,021.20 → 2,163,176.60 | -12.84% |
| `parse/mixed_numbers (1MB)` | 3 | 4,387,337.67 → 4,497,283.67 (+109,946.00) | 4,392,985.00 → 4,499,150.67 (+106,165.67) | 4,398,608.67 → 4,504,687.67 | 4,472,724.33 → 4,523,302.67 | +2.41% |
| `parse/file/canada geo` | 2 | 7,591,206.00 → 7,613,257.00 (+22,051.00) | 7,609,745.50 → 7,633,044.50 (+23,299.00) | 7,619,629.50 → 7,651,994.50 | 7,645,818.00 → 7,712,979.50 | +0.42% |
| `parse/file/apache_builds CI` | 9 | 1,489,425.44 → 1,260,031.78 (-229,393.66) | 1,491,057.22 → 1,263,082.00 (-227,975.22) | 1,493,001.00 → 1,265,317.33 | 1,497,451.56 → 1,276,943.56 | -15.25% |
| `parse/file/twitter social` | 7 | 1,983,126.14 → 1,783,099.57 (-200,026.57) | 1,984,212.43 → 1,784,080.00 (-200,132.43) | 1,985,795.43 → 1,788,040.29 | 2,006,979.43 → 1,814,253.71 | -9.96% |
| `parse/file/github_events events` | 14 | 916,603.93 → 843,279.29 (-73,324.64) | 917,950.00 → 844,377.07 (-73,572.93) | 919,247.43 → 846,373.64 | 931,466.79 → 853,239.36 | -7.93% |
| `parse/large (~1MB nested)` | 9 | 1,299,053.89 → 1,136,636.00 (-162,417.89) | 1,300,619.00 → 1,138,007.44 (-162,611.56) | 1,301,874.78 → 1,140,659.11 | 1,315,458.00 → 1,147,193.56 | -12.38% |
| `parse/small (~4KB config)` | 541 | 21,337.39 → 17,518.82 (-3,818.57) | 21,357.96 → 17,549.01 (-3,808.95) | 21,380.78 → 17,580.33 | 21,474.91 → 17,724.57 | -17.78% |
| `parse/long_strings (1MB / 32x32KiB)` | 732 | 16,493.33 → 16,459.86 (-33.47) | 16,512.33 → 16,478.10 (-34.23) | 16,552.48 → 16,516.52 | 18,056.46 → 18,037.34 | -0.22% |
| `parse/pretty_ws (1MB indented)` | 5 | 2,927,992.80 → 2,686,696.20 (-241,296.60) | 2,931,760.00 → 2,692,469.20 (-239,290.80) | 2,953,430.60 → 2,708,940.20 | 2,975,365.60 → 2,750,913.00 | -8.28% |
| `parse/edge/large_numbers` | 7216 | 1,611.15 → 1,502.73 (-108.42) | 1,617.01 → 1,507.33 (-109.68) | 1,623.67 → 1,511.41 | 1,639.48 → 1,520.55 | -6.91% |
| `parse/edge/duplicate_keys last_wins` | 20655 | 513.40 → 424.95 (-88.45) | 514.64 → 426.20 (-88.44) | 516.97 → 428.77 | 520.56 → 437.48 | -17.06% |
| `parse/edge/escaped_unicode` | 13778 | 820.71 → 766.62 (-54.09) | 827.33 → 767.46 (-59.87) | 829.40 → 771.22 | 852.44 → 778.32 | -7.01% |
| `parse/route/analytics_timeseries` | 5162 | 2,248.98 → 1,810.83 (-438.15) | 2,256.21 → 1,821.31 (-434.90) | 2,269.22 → 1,828.62 | 2,299.42 → 1,854.71 | -19.42% |

## Mixed-number control variability

The mixed-number array does not execute object-member parsing. Its reported
median rose 6.85% under Clang and 2.41% under GCC after extending the comparison
to 25 pairs per compiler. Both binaries showed substantial process-to-process
variation. Clang process medians ranged from 5.364–6.153 ms in the baseline and
5.396–6.137 ms in the candidate, with two timing groups in each distribution.
The number and value parser instruction sequences matched after normalizing
relocated code and data addresses; their placement in the binary changed.

Across those process medians, the arithmetic mean rose 1.56% under Clang and
2.22% under GCC. A paired bootstrap of 25 process pairs, with 20,000 resamples
and seed `20261010`, gave 95% percentile intervals of -1.13% to +4.23% and
-0.54% to +5.05%, respectively, for the ratio-of-means change. These intervals
leave the control comparison inconclusive; they do not prove equivalence or
rule out a slowdown. The table retains the observed median increases.

## Hardware counters

Each selected case ran once per binary under `perf stat`, separately from the
timing comparisons. Events use `:u`. Counts include startup, corpus setup,
1,000 measured parses, and 200 warmup parses, and are divided by 1,200.
They are amortized whole-process costs; multiplexed counters are estimates.
Cache and TLB counts can vary with process and allocator placement.

Cells show baseline → optimized (percentage delta). CPI is cycles per instruction.

| Counter per parse | Clang catalog | GCC catalog | GCC Canada |
|---|---:|---:|---:|
| Instructions | 36,817,631.58 → 36,902,536.47 (+0.23%) | 40,002,234.19 → 40,027,931.97 (+0.06%) | 106,523,931.61 → 106,618,759.26 (+0.09%) |
| Cycles | 9,209,649.34 → 9,478,070.86 (+2.91%) | 11,517,814.35 → 10,090,323.62 (-12.39%) | 24,558,820.56 → 25,330,930.96 (+3.14%) |
| CPI | 0.250 → 0.257 (+2.68%) | 0.288 → 0.252 (-12.45%) | 0.231 → 0.238 (+3.05%) |
| Branches | 8,563,470.05 → 8,554,947.28 (-0.10%) | 9,317,160.02 → 9,326,233.94 (+0.10%) | 21,856,517.14 → 21,846,446.10 (-0.05%) |
| Branch misses | 10,394.78 → 12,287.88 (+18.21%) | 9,352.00 → 9,986.25 (+6.78%) | 21,264.85 → 19,847.83 (-6.66%) |
| Cache references | 305,450.78 → 305,173.52 (-0.09%) | 304,521.36 → 301,564.55 (-0.97%) | 932,009.07 → 904,851.13 (-2.91%) |
| Cache misses | 16,450.74 → 15,491.47 (-5.83%) | 16,698.04 → 15,670.04 (-6.16%) | 52,786.46 → 44,664.58 (-15.39%) |
| L1 data loads | 10,862,233.12 → 10,916,857.09 (+0.50%) | 11,926,080.21 → 10,672,770.09 (-10.51%) | 33,053,960.26 → 33,066,529.66 (+0.04%) |
| L1 data load misses | 146,824.25 → 147,425.79 (+0.41%) | 145,880.70 → 145,791.14 (-0.06%) | 462,237.97 → 448,279.42 (-3.02%) |
| dTLB loads | 3,326.79 → 2,799.40 (-15.85%) | 3,436.36 → 3,402.97 (-0.97%) | 8,489.92 → 6,875.33 (-19.02%) |
| dTLB load misses | 63.69 → 57.92 (-9.05%) | 53.92 → 50.12 (-7.05%) | 4,375.76 → 3,027.64 (-30.81%) |

GCC catalog cycles fell 12.39% and L1 data loads fell 10.51%, supporting the
object-heavy timing improvement. Retired instructions stayed within 0.1%:
removing a repeated string instruction can reduce its work without a comparable
change in the retired instruction count. The single Clang catalog and GCC
Canada captures showed cycle increases of 2.91% and 3.14%; no counter-based
speedup is claimed for those cases.

## Reproduction

Build the baseline commit and the source accompanying this note in separate
worktrees and clean release trees. Preserve the baseline executable as
`conflux_json_bench_base` beside the optimized one in an allowed release profile.
Use identical configuration and flags for both:

```sh
preset=release-clang-libcxx
cmake --preset "$preset" -Wno-dev \
  -DCONFLUX_FEATURE_SET=dev-json \
  -DCONFLUX_BUILD_TESTS=OFF -DCONFLUX_BUILD_EXAMPLES=OFF \
  -DCONFLUX_FETCH_TEST_DEPS=OFF \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -g1'
cmake --build "/tmp/conflux/$preset" --target conflux_json_bench

# Catalog: batch 7 for Clang; batch 5 for release-gcc-stdcxx.
PATH="$PWD/.venv/bin:$PATH" taskset -c 2 scripts/run-build-artifact.sh \
  "/tmp/conflux/$preset/benchmarks/conflux_json_bench" \
  --json --filter 'parse/file/citm_catalog catalog' \
  --iterations 700 --samples 100 --batch 7 --warmup 140
```

For every table row, run each binary five times, alternating order, using the
listed batch and iteration/warmup formulas. Use 25 pairs for mixed numbers.
Repeat with `release-gcc-stdcxx` for GCC. Aggregate best, p10, p50, and p99
separately as medians of their process values.

The hardware-counter capture uses the existing helper:

```sh
PATH="$PWD/.venv/bin:$PATH" .venv/bin/python scripts/bench_perf_stat.py \
  --events 'cycles:u,instructions:u,branches:u,branch-misses:u,cache-references:u,cache-misses:u,L1-dcache-loads:u,L1-dcache-load-misses:u,dTLB-loads:u,dTLB-load-misses:u' \
  --perf-json catalog.perf.json --output catalog.jsonl -- \
  taskset -c 2 scripts/run-build-artifact.sh \
  "/tmp/conflux/$preset/benchmarks/conflux_json_bench" \
  --json --filter 'parse/file/citm_catalog catalog' \
  --iterations 1000 --samples 100 --batch 10 --warmup 200
```

Repeat for the baseline binary and GCC Canada filter. Divide counter counts by
1,200; compute CPI directly from total cycles divided by total instructions.

## Validation

Both warning-free debug builds passed all 490 existing JSON checks, including
JSON5, duplicate-key policies, limits, errors, and JSONTestSuite acceptance and
rejection cases. Clang ran with ASan and UBSan enabled. Both release builds were
warning-free. Implementation tests and benchmark sources were unchanged.
