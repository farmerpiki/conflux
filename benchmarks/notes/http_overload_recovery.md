# Mixed HTTP/JSON/Work overload and recovery

The 2026-10-11 development gate passed a real 30-minute sustained run, overload
with slow readers, recovery, and bounded shutdown. This is same-host loopback
correctness evidence. The measured rates are offered workload settings;
they do not establish production capacity or a performance improvement.

## Source and reproduction

- Tested source: `bfb17da1e1fbed4c1c6ff390ee6b452767b34c39`, clean tree.
- Server SHA-256: `5c01c0184ac57f895f2539d00963d109ab979ab52583d4b20714b115d46d0ee3`.
- Raw evidence: `benchmark-results/http-overload-a2177e37-20261011T093029Z/`.
  `soak-final/` holds the passing run; `soak/` preserves the earlier failing run.
  The directory name identifies the earlier investigation commit. These local
  artifacts are intentionally ignored by Git. `checksums.txt` covers the
  retained metadata, telemetry, histograms, summaries, and verification logs.
- Clang 22.1.8 / libc++, CMake 4.3.4, Release with ThinLTO and Work queue/allocation
  statistics enabled. Compiler versions are observations, not version pins.
- AMD Ryzen 7 5800X, microcode `0xa201211`, Linux `7.2.5-gentoo`, glibc 2.43,
  performance governor, boost enabled, inherited affinity and NUMA policy.
  No repository builds or other task benchmarks ran concurrently. Background
  activity on the shared host was uncontrolled.

Build using the [gate instructions](../README.md), then run:

```sh
PATH="$PWD/.venv/bin:$PATH" .venv/bin/python scripts/http_overload_recovery.py \
  --server /tmp/conflux/release-clang-libcxx/benchmarks/conflux_http11_representative_bench \
  --output-dir /path/to/retained-evidence
```

Defaults use one ring, two worker threads, 32 waiting worker slots, and 2 ms
simulated worker jobs. The traffic mix exercises direct and coroutine offload,
JSON parsing/serialization, 64 KiB request bodies, 64 KiB and 1 MiB streamed
files, connection churn, and intentional disconnects. After five seconds of
warmup, baseline and recovery each run ten seconds at 1,000 requests/s. The
soak runs 1,800 seconds at that rate. Overload runs ten seconds at 5,000/s with
eight slow readers. Idle intervals surround resource measurements.

## Request and latency results

Every phase had zero request errors, timeouts, unexpected statuses, or driver
capacity drops. Intentional disconnects are accounted for separately.

| Phase | Scheduled | Successful | Worker rejection | Static rejection | Intentional disconnect |
|---|---:|---:|---:|---:|---:|
| Baseline | 10,000 | 9,950 | 0 | 0 | 50 |
| Soak | 1,800,000 | 1,791,088 | 0 | 0 | 8,912 |
| Overload | 50,000 | 32,619 | 15,113 | 2,018 | 250 |
| Recovery | 10,000 | 9,950 | 0 | 0 | 50 |

Latency is milliseconds from planned arrival, including driver scheduling
delay. Histograms have approximately 1% relative resolution. Overload latency
includes successful responses and the expected rejection responses.

| Phase | Best | p10 | p50 | p99 | p999 | Maximum |
|---|---:|---:|---:|---:|---:|---:|
| Baseline | 0.081464 | 0.316743 | 1.923173 | 4.017146 | 42.059066 | 42.104532 |
| Soak | 0.074955 | 0.326370 | 1.848092 | 3.860360 | 41.230316 | 43.411966 |
| Overload | 0.073170 | 0.202055 | 0.754153 | 36.227416 | 38.075429 | 2,001.278914 |
| Recovery | 0.075876 | 0.326370 | 1.514413 | 3.822128 | 40.822085 | 42.796681 |

Recovery versus baseline: p50 -21.25%, p99 -4.85%, best -5,588 ns, and p10
+9,627 ns. This compares phases of one run, rather than two implementations.
Soak driver scheduling lag p99 was 1.058 ms and maximum was 2.281 ms.

## Resource and lifecycle results

- Soak RSS ranged from 40,904 to 40,972 KiB. Whole-run peak RSS was 44,484 KiB;
  idle RSS drift was +3,712 KiB against the unchanged 32 MiB budget.
- Idle descriptor drift was -2 against the unchanged +2 budget; peak count 108.
- Worker waiting-queue estimate reached 32. Pending response sends reached 14;
  deferred ring operations reached 7. SQ drops and CQ overflow remained zero.
- All 922,235 accepted worker jobs completed. Final pending queues were zero.
- All 1,496,012 task control-block allocations and 935,506 coroutine-frame
  allocations were deallocated.
- Drain completed without reaching its deadline or forcing connections closed.
  The entire driver run took 1,844.25 seconds.

## Findings and retained fixes

Early checks exposed a root static-mount routing error and streamed-send failure
paths that retained a pending-send flag after I/O had ended. The latter stranded
connections during drain. Completed error paths now clear the flag, preserve
in-flight file-read ownership through cancellation, handle premature EOF, and
finish empty files without borrowing splice resources.

The first full soak failed on one static 503 at the nominal rate. Streamed-file
admission now absorbs short bursts with at most one waiting response per pipe,
before committing headers. Further admission or an expired wait returns a
retryable 503. Retry attempts preserve the original send deadline and cannot
submit a stale response after rejection. The passing repeat used identical
traffic and acceptance limits.

Observability now exposes current pending sends and deferred ring operations,
with separate high-water gauges. Pressure-event counters remain counters.
Across rings, high-water gauges sum each ring's peak, which need not occur
simultaneously. Work telemetry distinguishes jobs started from jobs completed.
The representative client validates status, framing, and complete response
bodies before counting success.

## Validation and scope

Both Debug compiler lanes passed 533 selected HTTP, Work, observability, and
backpressure cases. Clang used ASan and UBSan; GCC used its Debug preset. The
final strengthened static-admission deadline fixture additionally passed 303
assertions under Clang sanitizers. Builds were warning-free and all 38 repository
guards passed. Initial bulk test attempts had transient CORS/upload failures;
isolated replays and the selected CTest runs passed, with details retained in
`verification/initial-test-retries.json`.

A deliberate low-load run on the final source returned failure solely because
worker overload was not demonstrated, while still draining cleanly. A short
positive overload/recovery run and the existing representative API workload
also passed. Evidence here covers HTTP/1.1 over plain loopback TCP, the specified
pool configuration, and this host; TLS, HTTP/2, HTTP/3, database traffic, remote
clients, and maximum-capacity claims require their own measurements.
