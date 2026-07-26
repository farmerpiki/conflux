#!/usr/bin/env python3
"""Guard coverage and scheduled verification lane contracts."""
from __future__ import annotations

import copy
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def named(entries: list[dict[str, object]], name: str) -> dict[str, object] | None:
    return next((entry for entry in entries if entry.get("name") == name), None)


def validate(
    presets: dict[str, object],
    coverage_runner: str,
    scheduled_runner: str,
    workflow: str,
    docs: str,
) -> list[str]:
    failures: list[str] = []
    configure = named(presets.get("configurePresets", []), "coverage-clang-libcxx")  # type: ignore[arg-type]
    build = named(presets.get("buildPresets", []), "coverage-clang-libcxx")  # type: ignore[arg-type]
    test = named(presets.get("testPresets", []), "coverage-clang-libcxx")  # type: ignore[arg-type]

    if configure is None:
        failures.append("coverage configure preset is missing")
    else:
        cache = configure.get("cacheVariables", {})
        expected = {
            "CMAKE_BUILD_TYPE": "Debug",
            "CONFLUX_ENABLE_COVERAGE": "ON",
            "CONFLUX_ENABLE_ASAN": "OFF",
            "CONFLUX_ENABLE_UBSAN": "OFF",
            "CONFLUX_ENABLE_TSAN": "OFF",
            "CONFLUX_ENABLE_LTO": "OFF",
            "CONFLUX_BUILD_TESTS": "ON",
            "CONFLUX_BUILD_EXAMPLES": "OFF",
            "CONFLUX_BUILD_BENCHMARKS": "OFF",
        }
        if not isinstance(cache, dict):
            failures.append("coverage preset cacheVariables must be an object")
        else:
            for key, value in expected.items():
                if cache.get(key) != value:
                    failures.append(f"coverage preset must set {key}={value}")
        if configure.get("inherits") != "clang-libcxx":
            failures.append("coverage preset must inherit clang-libcxx")

    if build is None or build.get("configurePreset") != "coverage-clang-libcxx":
        failures.append("coverage build preset is missing or miswired")
    if test is None or test.get("configurePreset") != "coverage-clang-libcxx":
        failures.append("coverage test preset is missing or miswired")

    coverage_markers = (
        "LLVM_PROFILE_FILE",
        "llvm-profdata",
        "llvm-cov",
        "%m-%p.profraw",
        "-ignore-filename-regex",
    )
    for marker in coverage_markers:
        if marker not in coverage_runner:
            failures.append(f"coverage runner is missing {marker!r}")

    scheduled_markers = (
        "run-sanitizer-matrix.sh",
        "tsan-clang-libcxx",
        "run-fuzz-smoke.sh",
        "release-clang-libcxx",
        "capability-report.txt",
        "toolchain-versions.txt",
    )
    for marker in scheduled_markers:
        if marker not in scheduled_runner:
            failures.append(f"scheduled runner is missing {marker!r}")

    workflow_markers = (
        "schedule:",
        "scripts/run-scheduled-verification.sh",
        "actions/upload-artifact@v6",
        "seccomp=unconfined",
    )
    for marker in workflow_markers:
        if marker not in workflow:
            failures.append(f"scheduled workflow is missing {marker!r}")

    for marker in ("coverage-clang-libcxx", "Scheduled Verification", "capability report"):
        if marker not in docs:
            failures.append(f"build-lane docs are missing {marker!r}")
    return failures


def self_test(
    presets: dict[str, object],
    coverage_runner: str,
    scheduled_runner: str,
    workflow: str,
    docs: str,
) -> int:
    broken = copy.deepcopy(presets)
    configure = named(broken["configurePresets"], "coverage-clang-libcxx")  # type: ignore[arg-type]
    assert configure is not None
    cache = configure["cacheVariables"]
    assert isinstance(cache, dict)
    cache["CONFLUX_ENABLE_COVERAGE"] = "OFF"
    failures = validate(broken, coverage_runner, scheduled_runner, workflow, docs)
    if not any("CONFLUX_ENABLE_COVERAGE=ON" in failure for failure in failures):
        print("verification-lanes self-test failed to reject disabled coverage", file=sys.stderr)
        return 1

    failures = validate(presets, coverage_runner, scheduled_runner, workflow.replace("schedule:", ""), docs)
    if not any("schedule:" in failure for failure in failures):
        print("verification-lanes self-test failed to reject missing schedule", file=sys.stderr)
        return 1
    print("verification-lanes self-test: ok")
    return 0


def main() -> int:
    presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
    coverage_runner = (ROOT / "scripts/run-coverage.sh").read_text(encoding="utf-8")
    scheduled_runner = (ROOT / "scripts/run-scheduled-verification.sh").read_text(encoding="utf-8")
    workflow = (ROOT / ".github/workflows/scheduled-verification.yml").read_text(encoding="utf-8")
    docs = (ROOT / "docs/build-ci-lanes.md").read_text(encoding="utf-8")
    if sys.argv[1:] == ["--self-test"]:
        return self_test(presets, coverage_runner, scheduled_runner, workflow, docs)
    if sys.argv[1:]:
        print("usage: check-verification-lanes.py [--self-test]", file=sys.stderr)
        return 2
    failures = validate(presets, coverage_runner, scheduled_runner, workflow, docs)
    if failures:
        print("verification-lanes guard failed:", file=sys.stderr)
        for failure in failures:
            print(f"- {failure}", file=sys.stderr)
        return 1
    print("verification-lanes: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
