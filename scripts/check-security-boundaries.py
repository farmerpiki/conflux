#!/usr/bin/env python3
"""Keep authentication randomness cryptographic and TLS verification exceptions out of production call sites."""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
TLS_IMPLEMENTATION = Path("src/net/tls.cxx")
AUTH_RANDOM_FILES = {
    Path("src/net/auth.cxx"),
    Path("src/net/config.cxx"),
    Path("src/net/cookie_signing.cxx"),
    Path("src/net/csrf.cxx"),
    Path("src/net/jwt.cxx"),
    Path("src/net/password_hash.cxx"),
}
INSECURE_TLS_PATTERNS = {
    "disable_verify": re.compile(r"\bdisable_verify\s*\("),
    "set_verify_false": re.compile(r"\bset_verify\s*\(\s*false\s*\)"),
    "verify_peer_false": re.compile(r"\bverify_peer\s*(?:=|\{)\s*false\b"),
    "ssl_verify_none": re.compile(r"\bSSL_VERIFY_NONE\b"),
}
FAST_RANDOM_RE = re.compile(r"\bfast_random_bytes\b")


def scan_text(rel: Path, text: str) -> list[str]:
    failures: list[str] = []
    for line_no, line in enumerate(text.splitlines(), 1):
        if rel in AUTH_RANDOM_FILES and FAST_RANDOM_RE.search(line):
            failures.append(f"{rel}:{line_no}: authentication code must use cryptographic randomness")
        if rel != TLS_IMPLEMENTATION:
            for name, pattern in INSECURE_TLS_PATTERNS.items():
                if pattern.search(line):
                    failures.append(f"{rel}:{line_no}: insecure TLS verification call ({name})")
    return failures


def self_test() -> int:
    failures = scan_text(Path("src/net/jwt.cxx"), "fast_random_bytes(output);")
    failures += scan_text(Path("src/net/client.cxx"), "options.verify_peer = false;")
    failures += scan_text(TLS_IMPLEMENTATION, "SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);")
    if len(failures) != 2:
        print("security-boundary guard self-test failed", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if sys.argv[1:]:
        print("usage: check-security-boundaries.py [--self-test]", file=sys.stderr)
        return 2
    failures: list[str] = []
    for path in sorted(SRC.rglob("*.cxx")):
        failures.extend(scan_text(path.relative_to(ROOT), path.read_text(errors="ignore")))
    if failures:
        print("security-boundary guard failed:", file=sys.stderr)
        for item in failures:
            print(item, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
