#!/usr/bin/env python3
"""Classify catch-all handlers and reject unaudited exception swallowing."""
from __future__ import annotations

import re
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"

CATCH_RE = re.compile(r"catch\s*\(\s*\.\.\.\s*\)\s*\{")
COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
RATIONALE_RE = re.compile(r"//\s*NOLINT\(bugprone-empty-catch\):\s*\S")
PROPAGATE_RE = re.compile(
    r"\b(?:throw|current_exception|try_set_exception|set_exception|terminate)\b"
)
TRANSLATE_RE = re.compile(
    r"\b(?:co_return|return|try_set_cancelled|try_set_error|make_error_code|"
    r"complete|internal_error|not_found|UploadError|HttpError|fail_reason|caught_error)\b"
)
REPORT_RE = re.compile(
    r"\b(?:emit_\w*diagnostic|log_\w*|eprintln|report_\w*|record_(?:dropped|error)_|"
    r"publish_startup_failure)\s*\("
)
EXPLICIT_IGNORE_RE = re.compile(r"\bignore_\w*\s*\(")
LOCAL_RECOVERY_RE = re.compile(
    r"(?:state->emitting\s*=\s*false|state->pending\.reset\s*\(|"
    r"total_\.fetch_sub\s*\()"
)


@dataclass(frozen=True)
class CatchAll:
    line: int
    body: str
    statement: str


def matching_brace(text: str, opening: int) -> int | None:
    depth = 0
    quote = ""
    escaped = False
    line_comment = False
    block_comment = False
    i = opening
    while i < len(text):
        ch = text[i]
        nxt = text[i + 1] if i + 1 < len(text) else ""
        if line_comment:
            if ch == "\n":
                line_comment = False
        elif block_comment:
            if ch == "*" and nxt == "/":
                block_comment = False
                i += 1
        elif quote:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == quote:
                quote = ""
        elif ch == "/" and nxt == "/":
            line_comment = True
            i += 1
        elif ch == "/" and nxt == "*":
            block_comment = True
            i += 1
        elif ch in {'"', "'"}:
            quote = ch
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return None


def catch_alls(text: str) -> list[CatchAll]:
    found: list[CatchAll] = []
    for match in CATCH_RE.finditer(text):
        opening = match.end() - 1
        closing = matching_brace(text, opening)
        if closing is None:
            continue
        line_end = text.find("\n", closing)
        if line_end < 0:
            line_end = len(text)
        found.append(
            CatchAll(
                line=text.count("\n", 0, match.start()) + 1,
                body=text[opening + 1 : closing],
                statement=text[match.start() : line_end],
            )
        )
    return found


def classify(handler: CatchAll) -> str | None:
    code = COMMENT_RE.sub("", handler.body).strip()
    if not code:
        return "ignored" if RATIONALE_RE.search(handler.statement) else None
    if PROPAGATE_RE.search(code):
        return "propagated"
    if TRANSLATE_RE.search(code):
        return "translated"
    if REPORT_RE.search(code):
        return "reported"
    if LOCAL_RECOVERY_RE.search(code):
        return "recovered"
    if EXPLICIT_IGNORE_RE.search(code) or RATIONALE_RE.search(handler.statement):
        return "ignored"
    return None


def inspect_text(text: str, label: str) -> tuple[list[str], Counter[str]]:
    failures: list[str] = []
    categories: Counter[str] = Counter()
    for handler in catch_alls(text):
        category = classify(handler)
        if category is None:
            snippet = " ".join(handler.body.split())[:120]
            failures.append(
                f"{label}:{handler.line}: catch-all must propagate, translate, report, "
                f"or carry an explicit NOLINT rationale: {snippet}"
            )
        else:
            categories[category] += 1
    return failures, categories


def self_test() -> int:
    accepted = """
void f() {
    try {} catch (...) { throw; }
    try {} catch (...) { return; }
    try {} catch (...) { report_failure(); }
    try {} catch (...) { ignore_cleanup_failure(); }
    try {} catch (...) {} // NOLINT(bugprone-empty-catch): best effort only.
}
"""
    rejected = "void f() { try {} catch (...) { cleanup(); } }\n"
    accepted_failures, categories = inspect_text(accepted, "accepted.cxx")
    rejected_failures, _ = inspect_text(rejected, "rejected.cxx")
    if accepted_failures or sum(categories.values()) != 5 or len(rejected_failures) != 1:
        print("catch-all classification self-test failed", file=sys.stderr)
        return 1
    print("catch-all classification self-test: ok")
    return 0


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if sys.argv[1:] not in ([], ["."]):
        print("usage: check-empty-catch-rationale.py [.] [--self-test]", file=sys.stderr)
        return 2

    failures: list[str] = []
    categories: Counter[str] = Counter()
    for path in sorted(SRC.rglob("*.cxx")):
        path_failures, path_categories = inspect_text(
            path.read_text(errors="ignore"),
            str(path.relative_to(ROOT)),
        )
        failures.extend(path_failures)
        categories.update(path_categories)
    if failures:
        print("catch-all classification guard failed:", file=sys.stderr)
        for item in failures:
            print(item, file=sys.stderr)
        return 1
    summary = ", ".join(f"{name}={categories[name]}" for name in sorted(categories))
    print(f"catch-all classification: {summary}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
