#!/usr/bin/env python3
"""Cheap guard for proposal/TODO planning state."""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROPOSALS = ROOT / "proposals"
ARCHIVE = ROOT / "docs" / "archive"
STATE = ROOT / "todo" / "proposal_state.md"


def fail(message: str) -> None:
    print(f"check-planning-state: {message}", file=sys.stderr)
    raise SystemExit(1)


state_text = STATE.read_text(encoding="utf-8")

for path in sorted(PROPOSALS.glob("*.md")):
    rel = path.relative_to(ROOT).as_posix()
    text = path.read_text(encoding="utf-8")
    first = "\n".join(text.splitlines()[:20])
    if "Status:" not in first:
        fail(f"{rel} is active but has no Status: in the first 20 lines")
    if "Branch:" not in first:
        fail(f"{rel} is active but has no Branch: in the first 20 lines")
    if rel not in state_text:
        fail(f"todo/proposal_state.md does not mention active proposal {rel}")

    lowered = first.lower()
    if any(marker in lowered for marker in ("historical", "implemented", "completed", "superseded")):
        fail(f"{rel} is a completed or historical proposal and should be removed")

for path in sorted((ROOT / "todo").glob("*.md")):
    if path.name == "proposal_state.md":
        continue
    text = path.read_text(encoding="utf-8")
    first = "\n".join(text.splitlines()[:25]).lower()
    if not any(marker in first for marker in ("open", "deferred", "status:")):
        fail(f"{path.relative_to(ROOT).as_posix()} lacks explicit open/deferred status near top")

for path in sorted(ARCHIVE.rglob("*.md")):
    if path.name == "README.md":
        continue
    first = "\n".join(path.read_text(encoding="utf-8").splitlines()[:20]).lower()
    if "historical" not in first and "archived" not in first:
        fail(f"{path.relative_to(ROOT).as_posix()} archive file lacks a historical/archive note")

print("check-planning-state: ok")
