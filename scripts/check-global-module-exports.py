#!/usr/bin/env python3
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
EXTRA_MODULE_INPUTS = (ROOT / "cmake" / "conflux_features.cxx.in",)
EXPORTED_DETAIL_EXCEPTIONS = {
    "src/net/app_extractor_helpers.cxx": ["conflux::http::detail"],
    "src/net/app_json_helpers.cxx": ["conflux::http::detail"],
    "src/net/app_metadata_helpers.cxx": ["conflux::http::detail"],
    "src/net/app_openapi.cxx": ["conflux::http::detail", "conflux::http::detail"],
    "src/net/app_policies.cxx": ["conflux::http::detail"],
    "src/net/app_route_helpers.cxx": ["conflux::http::detail"],
    "src/net/app_traits.cxx": ["conflux::http::detail"],
    "src/net/cancel.cxx": ["conflux::net::detail"],
    "src/net/direct_slot_pool.cxx": ["conflux::net::detail"],
    "src/net/http2.cxx": ["conflux::http::detail"],
    "src/net/http3.cxx": ["conflux::http::detail", "conflux::http::detail"],
    "src/net/http_json_string.cxx": ["conflux::http::detail"],
    "src/net/http_server_config.cxx": ["conflux::http::detail"],
    "src/net/path.cxx": ["conflux::http::detail"],
    "src/net/static_core.cxx": ["conflux::http::detail"],
    "src/small_function.cxx": ["conflux::detail"],
}

EXPORT_RE = re.compile(r"^\s*export\b")
EXPORT_DECL_RE = re.compile(
    r"^\s*export\s+(class|struct|enum|template|using|typedef|concept|constexpr|consteval|constinit|inline|"
    r"auto|void|bool|char|short|int|long|float|double|std::|[A-Za-z_][\w:<>,\s*&]+)\b"
)
NAMESPACE_RE = re.compile(r"\b(?:export\s+)?namespace\s+([A-Za-z_][\w:]*)?\s*(?=[{=])")


def scrub(line: str, in_block_comment: bool) -> tuple[str, bool]:
    out: list[str] = []
    i = 0
    quote = ""
    while i < len(line):
        ch = line[i]
        nxt = line[i + 1] if i + 1 < len(line) else ""
        if in_block_comment:
            if ch == "*" and nxt == "/":
                in_block_comment = False
                i += 2
            else:
                i += 1
            out.append(" ")
            continue
        if quote:
            if ch == "\\":
                out.extend("  ")
                i += 2
                continue
            if ch == quote:
                quote = ""
            out.append(" ")
            i += 1
            continue
        if ch == "/" and nxt == "*":
            in_block_comment = True
            out.extend("  ")
            i += 2
            continue
        if ch == "/" and nxt == "/":
            out.extend(" " * (len(line) - i))
            break
        if ch in {'"', "'"}:
            quote = ch
            out.append(" ")
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out), in_block_comment


def namespace_events(line: str) -> list[tuple[int, str]]:
    return [(match.start(), match.group(1) or "") for match in NAMESPACE_RE.finditer(line)]


def check_file(path: Path) -> list[str]:
    failures: list[str] = []
    depth = 0
    ns_stack: list[tuple[str, int]] = []
    pending = namespace_events("")
    in_block_comment = False

    for line_no, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line, in_block_comment = scrub(raw, in_block_comment)
        pending = namespace_events(line)
        pending_idx = 0

        stripped = line.strip()
        if EXPORT_RE.match(stripped):
            if stripped.startswith("export module ") or stripped.startswith("export import "):
                pass
            elif stripped.startswith("export namespace "):
                name = stripped.removeprefix("export namespace ").split("{", 1)[0].strip()
                in_conflux = any(stack_name == "conflux" or stack_name.startswith("conflux::") for stack_name, _ in ns_stack)
                if not in_conflux and not name.startswith("conflux"):
                    failures.append(f"{path.relative_to(ROOT)}:{line_no}: exported namespace `{name}` is not under conflux")
            elif EXPORT_DECL_RE.match(line):
                in_conflux = any(name == "conflux" or name.startswith("conflux::") for name, _ in ns_stack)
                if not in_conflux:
                    failures.append(f"{path.relative_to(ROOT)}:{line_no}: global exported declaration: {raw.strip()}")

        for pos, ch in enumerate(line):
            if ch == "{":
                depth += 1
                while pending_idx < len(pending) and pending[pending_idx][0] < pos:
                    name = pending[pending_idx][1]
                    if name:
                        ns_stack.append((name, depth))
                    pending_idx += 1
                    break
            elif ch == "}":
                depth -= 1
                while ns_stack and ns_stack[-1][1] > depth:
                    ns_stack.pop()
                if depth < 0:
                    depth = 0

    return failures


def exported_detail_names(path: Path) -> list[str]:
    names: list[str] = []
    in_block_comment = False
    for raw in path.read_text(encoding="utf-8").splitlines():
        line, in_block_comment = scrub(raw, in_block_comment)
        stripped = line.strip()
        if stripped.startswith("export namespace ") and re.search(r"\bdetail\b", stripped):
            match = re.match(r"export namespace\s+([A-Za-z_][\w:]*)", stripped)
            if match is not None:
                name = match.group(1)
                if not name.endswith("::detail") and re.search(r"\bnamespace\s+detail\b", stripped):
                    name += "::detail"
                names.append(name)
    return names


def main() -> int:
    failures: list[str] = []
    source_paths = sorted(SRC.rglob("*.cxx")) + sorted(SRC.rglob("*.cppm"))
    for path in source_paths:
        failures.extend(check_file(path))
        relative = str(path.relative_to(ROOT))
        names = exported_detail_names(path)
        expected = EXPORTED_DETAIL_EXCEPTIONS.get(relative, [])
        if names != expected:
            failures.append(
                f"{relative}: exported detail namespaces {names!r} do not match explicit exceptions {expected!r}"
            )
    for path in EXTRA_MODULE_INPUTS:
        if path.exists():
            failures.extend(check_file(path))
    if failures:
        print("global module export guard failed:", file=sys.stderr)
        for failure in failures:
            print(failure, file=sys.stderr)
        return 1
    print("global module exports: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
