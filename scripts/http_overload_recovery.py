#!/usr/bin/env python3
import argparse
import asyncio
import datetime
import hashlib
import json
import math
import os
import platform
import signal
import socket
import statistics
import subprocess
import tempfile
import time
from collections import Counter
from pathlib import Path


class LatencyHistogram:
    def __init__(self):
        self.buckets = [0] * 2048
        self.count = 0
        self.minimum = None
        self.maximum = 0

    def add(self, nanoseconds):
        index = min(len(self.buckets) - 1, int(math.log1p(nanoseconds / 1000) / math.log(1.01)))
        self.buckets[index] += 1
        self.count += 1
        self.minimum = nanoseconds if self.minimum is None else min(self.minimum, nanoseconds)
        self.maximum = max(self.maximum, nanoseconds)

    def percentile(self, fraction):
        if not self.count:
            return None
        target = max(1, math.ceil(self.count * fraction))
        accumulated = 0
        for index, count in enumerate(self.buckets):
            accumulated += count
            if accumulated >= target:
                return min(self.maximum, round(1000 * math.expm1((index + 1) * math.log(1.01))))
        return self.maximum

    def summary(self):
        return {
            "samples": self.count,
            "best_ns": self.minimum,
            **{name: self.percentile(fraction) for name, fraction in
               (("p10_ns", .1), ("p50_ns", .5), ("p99_ns", .99), ("p999_ns", .999))},
            "max_ns": self.maximum,
            "histogram_relative_resolution": .01,
        }


def request(method, path, body=b"", close=False):
    connection = "close" if close else "keep-alive"
    headers = f"{method} {path} HTTP/1.1\r\nHost: localhost\r\nConnection: {connection}\r\n"
    if body:
        headers += f"Content-Type: application/json\r\nContent-Length: {len(body)}\r\n"
    return headers.encode() + b"\r\n" + body


SMALL_JSON = json.dumps({"id": 42, "title": "load", "items": list(range(32))}, separators=(",", ":")).encode()
LARGE_JSON = json.dumps({"id": 43, "payload": "j" * 65536}, separators=(",", ":")).encode()
WORKLOAD = (
    [("json", request("POST", "/api/json", SMALL_JSON), False, SMALL_JSON)] * 4
    + [("json_task", request("POST", "/api/task", SMALL_JSON), False, SMALL_JSON)] * 4
    + [("json_large", request("POST", "/api/json", LARGE_JSON), False, LARGE_JSON)] * 2
    + [("ping", request("GET", "/api/ping"), False, b'{"status":"ok"}')] * 5
    + [("echo", request("POST", "/api/echo-body", LARGE_JSON), False, LARGE_JSON)] * 2
    + [("static_64k", request("GET", "/64k.txt"), False, b"M" * 65536)]
    + [("static_1m", request("GET", "/1m.bin"), False, b"L" * 1048576)]
    + [("churn", request("GET", "/api/ping", close=True), True, b'{"status":"ok"}')]
)


class Clients:
    def __init__(self, port):
        self.port = port
        self.idle = []

    async def close_writer(self, writer):
        writer.close()
        try:
            await asyncio.wait_for(writer.wait_closed(), 1)
        except (OSError, asyncio.TimeoutError):
            pass

    async def acquire(self):
        now = asyncio.get_running_loop().time()
        while self.idle:
            reader, writer, used = self.idle.pop()
            if not reader.at_eof() and not writer.is_closing() and now - used < 1:
                return reader, writer
            await self.close_writer(writer)
        return await asyncio.open_connection("127.0.0.1", self.port)

    async def exchange(self, spec, abort):
        name, data, close, expected = spec
        reader, writer = await self.acquire()
        reusable = False
        try:
            writer.write(data)
            await writer.drain()
            if abort:
                return "intentional_abort", 0
            header = await reader.readuntil(b"\r\n\r\n")
            lines = header.split(b"\r\n")
            status = int(lines[0].split()[1])
            fields = {}
            for line in lines[1:]:
                if b":" in line:
                    key, value = line.split(b":", 1)
                    fields[key.lower()] = value.strip()
            if b"content-length" not in fields or b"transfer-encoding" in fields:
                raise ValueError("response requires bounded Content-Length framing")
            size = int(fields[b"content-length"])
            if size < 0 or size > 2 * 1024 * 1024:
                raise ValueError("invalid response size")
            body = await reader.readexactly(size)
            if status == 200:
                if name.startswith("json"):
                    if json.loads(body) != json.loads(expected):
                        raise ValueError("JSON response differs from request")
                elif body != expected:
                    raise ValueError("response body differs from workload")
                outcome = "success"
            elif name.startswith("json") and status == 500 and b"offload queue full" in body:
                outcome = "worker_rejection"
            elif name.startswith("static_") and status == 503 and body == b"Static send capacity exhausted":
                outcome = "static_rejection"
            else:
                outcome = "unexpected_status"
            reusable = not close and fields.get(b"connection", b"").lower() != b"close"
            return outcome, status
        finally:
            if reusable:
                self.idle.append((reader, writer, asyncio.get_running_loop().time()))
            else:
                await self.close_writer(writer)

    async def close(self):
        idle, self.idle = self.idle, []
        await asyncio.gather(*(self.close_writer(writer) for _, writer, _ in idle))


async def run_phase(clients, name, seconds, rate, concurrency, timeout):
    loop = asyncio.get_running_loop()
    start = loop.time()
    active = set()
    counts = Counter()
    statuses = Counter()
    kinds = Counter()
    latency = LatencyHistogram()
    scheduling_lag = LatencyHistogram()
    error_samples = []
    scheduled = math.ceil(seconds * rate)

    async def perform(sequence, intended):
        spec = WORKLOAD[sequence % len(WORKLOAD)]
        kinds[spec[0]] += 1
        abort = spec[0].startswith("json") and sequence % 101 == 0
        try:
            outcome, status = await asyncio.wait_for(clients.exchange(spec, abort), timeout)
            counts[outcome] += 1
            if outcome == "unexpected_status" and len(error_samples) < 5:
                error_samples.append({"sequence": sequence, "workload": spec[0], "status": status})
            if status:
                statuses[str(status)] += 1
                latency.add(round((loop.time() - intended) * 1e9))
        except asyncio.TimeoutError:
            counts["timeouts"] += 1
            if len(error_samples) < 5:
                error_samples.append({"sequence": sequence, "workload": spec[0], "error": "request timeout"})
        except (OSError, ValueError, asyncio.IncompleteReadError, asyncio.LimitOverrunError) as error:
            counts["errors"] += 1
            if len(error_samples) < 5:
                error_samples.append({"sequence": sequence, "workload": spec[0], "error": f"{type(error).__name__}: {error}"})

    for sequence in range(scheduled):
        intended = start + sequence / rate
        if loop.time() < intended:
            await asyncio.sleep(intended - loop.time())
        scheduling_lag.add(max(0, round((loop.time() - intended) * 1e9)))
        if len(active) >= concurrency:
            counts["driver_capacity_drops"] += 1
            continue
        task = asyncio.create_task(perform(sequence, intended))
        active.add(task)
        task.add_done_callback(active.discard)
        if sequence % 32 == 31:
            await asyncio.sleep(0)
    if active:
        await asyncio.gather(*tuple(active))
    await clients.close()
    return {
        "phase": name, "offered_rate": rate, "scheduled": scheduled, "planned_seconds": seconds,
        "elapsed_seconds": loop.time() - start, "counts": dict(counts), "statuses": dict(statuses),
        "workload_counts": dict(kinds), "latency": latency.summary(), "scheduling_lag": scheduling_lag.summary(),
        "error_samples": error_samples,
        "latency_origin": "planned arrival, including driver delay",
        "latency_buckets": latency.buckets, "scheduling_lag_buckets": scheduling_lag.buckets,
    }


async def slow_reader(port, stop, counters):
    while not stop.is_set():
        writer = None
        try:
            reader, writer = await asyncio.open_connection("127.0.0.1", port)
            sock = writer.get_extra_info("socket")
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            writer.write(request("GET", "/1m.bin") * 8)
            await writer.drain()
            counters["connections"] += 1
            while not stop.is_set():
                data = await asyncio.wait_for(reader.read(256), .5)
                if not data:
                    break
                counters["bytes"] += len(data)
                await asyncio.sleep(.1)
        except (OSError, asyncio.TimeoutError):
            counters["disconnects"] += 1
        finally:
            if writer:
                writer.close()
                try:
                    await asyncio.wait_for(writer.wait_closed(), 1)
                except (OSError, asyncio.TimeoutError):
                    pass


def metadata(server, command, args, output):
    repo = Path(__file__).resolve().parents[1]
    diff = subprocess.check_output(["git", "diff", "HEAD", "--binary"], cwd=repo)
    (output / "source.diff").write_bytes(diff)
    cache_path = server.parent.parent / "CMakeCache.txt"
    cache = {}
    for line in cache_path.read_text().splitlines():
        if line.startswith(("CMAKE_CXX_COMPILER:", "CMAKE_C_COMPILER:", "CMAKE_BUILD_TYPE:", "CMAKE_CXX_FLAGS", "CONFLUX_FEATURE_SET:", "CONFLUX_WORK_QUEUE_STATS:", "CONFLUX_WORK_ALLOC_STATS:", "CONFLUX_ENABLE_", "CONFLUX_USE_")) and "=" in line:
            key, value = line.split("=", 1)
            cache[key.split(":", 1)[0]] = value
    compiler = cache.get("CMAKE_CXX_COMPILER")
    cpu = {}
    for line in Path("/proc/cpuinfo").read_text().splitlines():
        if ":" in line:
            key, value = (part.strip() for part in line.split(":", 1))
            if key in ("model name", "microcode") and key not in cpu:
                cpu[key] = value
    host_settings = {}
    for path in (Path("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"),
                 Path("/sys/devices/system/cpu/intel_pstate/no_turbo"),
                 Path("/sys/devices/system/cpu/cpufreq/boost")):
        if path.exists():
            host_settings[str(path)] = path.read_text().strip()
    return {
        "captured_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "settings": {key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()},
        "compiler": subprocess.check_output([compiler, "--version"], text=True).strip() if compiler else None,
        "cmake": subprocess.check_output(["cmake", "--version"], text=True).strip(),
        "cmake_cache": cache, "cpu": cpu, "host_settings": host_settings,
        "host_load_at_start": Path("/proc/loadavg").read_text().strip(),
        "libc": platform.libc_ver(), "numa_policy": "inherited; no explicit binding",
        "source_commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, text=True).strip(),
        "source_diff_sha256": hashlib.sha256(diff).hexdigest(),
        "source_dirty": bool(diff), "server_sha256": hashlib.sha256(server.read_bytes()).hexdigest(),
        "command": command, "kernel": platform.release(), "cpu_affinity": sorted(os.sched_getaffinity(0)),
        "driver_python": platform.python_version(), "driver_pid": os.getpid(),
        "scope": "same-host loopback overload/recovery correctness; no external-framework performance claim",
    }


async def run(args, output):
    repo = Path(__file__).resolve().parents[1]
    total = args.soak_seconds + 3 * args.phase_seconds + args.warmup_seconds + 30
    command = [str(repo / "scripts/run-build-artifact.sh"), str(args.server), "--serve", "--duration", str(total),
               "--rings", str(args.rings), "--worker-capacity", str(args.worker_capacity),
               "--worker-threads", str(args.worker_threads), "--worker-delay-us", str(args.worker_delay_us)]
    (output / "metadata.json").write_text(json.dumps(metadata(args.server, command, args, output), indent=2) + "\n")
    env = {**os.environ, "PATH": str(repo / ".venv/bin") + ":" + os.environ["PATH"]}
    with tempfile.TemporaryDirectory(prefix="conflux-load-server-") as scratch:
        env["TMPDIR"] = scratch
        process = await asyncio.create_subprocess_exec(*command, cwd=repo, env=env,
                                                       stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
        samples = []
        phase = "startup"
        ready = asyncio.get_running_loop().create_future()
        drain = None
        began = time.monotonic()

        async def stdout_reader():
            nonlocal drain
            with (output / "server.ndjson").open("w") as log:
                async for line in process.stdout:
                    item = json.loads(line)
                    item.update({"phase": phase, "elapsed_seconds": time.monotonic() - began})
                    log.write(json.dumps(item, separators=(",", ":")) + "\n")
                    if item["event"] == "ready" and not ready.done():
                        ready.set_result(item)
                    elif item["event"] == "sample":
                        samples.append(item)
                    elif item["event"] == "drain":
                        drain = item
            if not ready.done():
                ready.set_exception(RuntimeError("server exited before readiness"))

        async def stderr_reader():
            with (output / "server.stderr").open("wb") as log:
                async for line in process.stderr:
                    log.write(line)

        readers = [asyncio.create_task(stdout_reader()), asyncio.create_task(stderr_reader())]
        clients = None
        slow_tasks = []
        slow_stop = asyncio.Event()
        results = []
        try:
            info = await asyncio.wait_for(ready, 20)
            if not info["queue_stats_enabled"] or not info["allocation_stats_enabled"]:
                raise RuntimeError("configure with CONFLUX_WORK_QUEUE_STATS=ON and CONFLUX_WORK_ALLOC_STATS=ON")
            clients = Clients(info["port"])
            phase = "warmup"
            warmup = await run_phase(clients, phase, args.warmup_seconds, args.baseline_rate, args.concurrency, args.timeout)
            phase = "idle_before"
            await asyncio.sleep(3)
            initial = samples[-1]
            for name, seconds, rate in (("baseline", args.phase_seconds, args.baseline_rate),
                                        ("soak", args.soak_seconds, args.baseline_rate),
                                        ("overload", args.phase_seconds, args.overload_rate),
                                        ("recovery", args.phase_seconds, args.baseline_rate)):
                if seconds == 0:
                    continue
                phase = name
                slow_counts = Counter()
                if name == "overload":
                    slow_tasks = [asyncio.create_task(slow_reader(info["port"], slow_stop, slow_counts))
                                  for _ in range(args.slow_readers)]
                result = await run_phase(clients, name, seconds, rate, args.concurrency, args.timeout)
                if name == "overload":
                    slow_stop.set()
                    await asyncio.gather(*slow_tasks)
                    result["slow_readers"] = dict(slow_counts)
                    phase = "settling"
                    await asyncio.sleep(3)
                results.append(result)
                print(json.dumps({k: v for k, v in result.items() if not k.endswith("_buckets")}), flush=True)
            phase = "idle_after"
            await asyncio.sleep(3)
            final = samples[-1]
            phase = "drain"
            process.send_signal(signal.SIGTERM)
            drain_timed_out = False
            try:
                returncode = await asyncio.wait_for(process.wait(), 8)
            except asyncio.TimeoutError:
                drain_timed_out = True
                process.kill()
                returncode = await process.wait()
            await asyncio.gather(*readers)
            violations = ["server drain exceeded eight-second limit"] if drain_timed_out else []
            for result in [warmup, *results]:
                counts = result["counts"]
                if counts.get("errors", 0) or counts.get("timeouts", 0) or counts.get("unexpected_status", 0):
                    violations.append(f"{result['phase']}: request errors, timeouts, or unexpected statuses")
                if result["phase"] != "overload" and (counts.get("worker_rejection", 0) or counts.get("static_rejection", 0) or counts.get("driver_capacity_drops", 0)):
                    violations.append(f"{result['phase']}: rejection below overload rate")
                if sum(counts.values()) != result["scheduled"]:
                    violations.append(f"{result['phase']}: request outcome accounting mismatch")
                if not counts.get("success", 0):
                    violations.append(f"{result['phase']}: no successful requests")
            overload = next(r for r in results if r["phase"] == "overload")
            if not overload["counts"].get("worker_rejection", 0):
                violations.append("worker overload was not demonstrated; increase offered rate or worker delay")
            if any(s["sq_dropped"] or s["cq_overflow"] for s in samples):
                violations.append("ring SQ drops or CQ overflow")
            queue = [max(0, s["worker_attempts"] - s["worker_rejections"] - s["worker_started"]) for s in samples]
            if max(queue, default=0) > args.worker_capacity + args.rings:
                violations.append("worker queue estimate exceeded admission capacity")
            if final["response_sends_pending"] or final["ring_operations_pending"] or queue[-1]:
                violations.append("pending work remained after recovery")
            if final["worker_attempts"] - final["worker_rejections"] != final["worker_completed"]:
                violations.append("accepted worker jobs did not complete after recovery")
            if final["control_block_allocations"] != final["control_block_deallocations"] or final["frame_allocations"] != final["frame_deallocations"]:
                violations.append("task allocations remained live after recovery")
            rss_drift = final["rss_kb"] - initial["rss_kb"]
            fd_drift = final["fd_count"] - initial["fd_count"]
            rss_high_water = max(s["rss_kb"] for s in samples)
            if rss_high_water - initial["rss_kb"] > args.max_rss_growth_kb:
                violations.append("peak RSS growth exceeded configured budget")
            baseline_p99 = results[0]["latency"]["p99_ns"]
            recovery_p99 = results[-1]["latency"]["p99_ns"]
            if baseline_p99 and recovery_p99 and recovery_p99 > baseline_p99 * args.max_recovery_p99_ratio:
                violations.append("recovery p99 exceeded configured baseline ratio")
            if rss_drift > args.max_rss_drift_kb or fd_drift > args.max_fd_drift:
                violations.append("idle resource drift exceeded configured budget")
            if returncode or not drain or drain["deadline_hit"] or drain["response_sends_pending"] or drain["ring_operations_pending"]:
                violations.append("server did not drain cleanly")
            summary = {
                "passed": not violations, "violations": violations, "warmup": warmup, "phases": results, "ready": info,
                "rss_drift_kb": rss_drift, "fd_drift": fd_drift, "rss_high_water_kb": rss_high_water,
                "fd_high_water": max(s["fd_count"] for s in samples),
                "worker_queue_estimate_high_water": max(queue, default=0),
                "response_sends_pending_high_water": max(s["response_sends_pending_high_water"] for s in samples),
                "ring_operations_pending_high_water": max(s["ring_operations_pending_high_water"] for s in samples),
                "drain": drain, "returncode": returncode,
                "task_allocations": {key: final[key] for key in
                                     ("control_block_allocations", "control_block_deallocations", "frame_allocations", "frame_deallocations")},
                "recovery_p99_change_pct": (100 * (results[-1]["latency"]["p99_ns"] / results[0]["latency"]["p99_ns"] - 1)
                                            if results[0]["latency"]["p99_ns"] and results[-1]["latency"]["p99_ns"] else None),
                "worker_rejection_contract": "500 with offload queue full; other 500 responses fail",
            }
            (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
            print(json.dumps({k: v for k, v in summary.items() if k not in ("phases", "warmup")}), flush=True)
            return 0 if summary["passed"] else 1
        except Exception as error:
            failure = {"passed": False, "violations": [f"{phase}: {type(error).__name__}: {error}"], "phases": results}
            (output / "summary.json").write_text(json.dumps(failure, indent=2) + "\n")
            raise
        finally:
            slow_stop.set()
            for task in slow_tasks:
                task.cancel()
            await asyncio.gather(*slow_tasks, return_exceptions=True)
            if clients:
                await clients.close()
            if process.returncode is None:
                process.terminate()
                try:
                    await asyncio.wait_for(process.wait(), 8)
                except asyncio.TimeoutError:
                    process.kill()
                    await process.wait()
            await asyncio.gather(*readers, return_exceptions=True)


def main():
    parser = argparse.ArgumentParser(description="Fixed-rate mixed HTTP load, overload, recovery, and drain gate")
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--soak-seconds", type=int, default=1800)
    parser.add_argument("--phase-seconds", type=int, default=10)
    parser.add_argument("--warmup-seconds", type=int, default=5)
    parser.add_argument("--baseline-rate", type=int, default=1000)
    parser.add_argument("--overload-rate", type=int, default=5000)
    parser.add_argument("--concurrency", type=int, default=128)
    parser.add_argument("--slow-readers", type=int, default=8)
    parser.add_argument("--worker-threads", type=int, default=2)
    parser.add_argument("--worker-capacity", type=int, default=32)
    parser.add_argument("--worker-delay-us", type=int, default=2000)
    parser.add_argument("--rings", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=3)
    parser.add_argument("--max-rss-drift-kb", type=int, default=32768)
    parser.add_argument("--max-rss-growth-kb", type=int, default=65536)
    parser.add_argument("--max-recovery-p99-ratio", type=float, default=2)
    parser.add_argument("--max-fd-drift", type=int, default=2)
    args = parser.parse_args()
    for name in ("phase_seconds", "warmup_seconds", "baseline_rate", "overload_rate", "concurrency", "worker_threads", "worker_capacity", "rings"):
        if getattr(args, name) <= 0:
            parser.error(f"{name.replace('_', '-')} must be positive")
    for name in ("soak_seconds", "slow_readers", "worker_delay_us", "max_rss_drift_kb", "max_rss_growth_kb", "max_fd_drift"):
        if getattr(args, name) < 0:
            parser.error(f"{name.replace('_', '-')} must be nonnegative")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("timeout must be finite and positive")
    if not math.isfinite(args.max_recovery_p99_ratio) or args.max_recovery_p99_ratio <= 0:
        parser.error("max-recovery-p99-ratio must be finite and positive")
    args.server = args.server.absolute()
    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=False)
        return asyncio.run(run(args, args.output_dir))
    with tempfile.TemporaryDirectory(prefix="conflux-http-overload-") as scratch:
        return asyncio.run(run(args, Path(scratch)))


if __name__ == "__main__":
    raise SystemExit(main())
