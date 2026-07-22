#!/usr/bin/env python3

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
OWNER = ROOT / "src/openssl_raii.cxx"
SOURCE_ROOTS = (ROOT / "src", ROOT / "tests", ROOT / "benchmarks", ROOT / "examples", ROOT / "fuzz")
FREE_CALL = re.compile(
    r"\b(?:SSL_CTX_free|SSL_free|BIO_free|EVP_PKEY_free|EVP_PKEY_CTX_free|"
    r"EVP_CIPHER_CTX_free|X509_free|OPENSSL_thread_stop)\s*\("
)


def main() -> int:
    violations: list[str] = []
    for source_root in SOURCE_ROOTS:
        for path in source_root.rglob("*"):
            if path == OWNER or path.suffix not in {".cxx", ".hxx"}:
                continue
            for line_number, line in enumerate(path.read_text().splitlines(), 1):
                if FREE_CALL.search(line):
                    violations.append(f"{path.relative_to(ROOT)}:{line_number}: {line.strip()}")
    if violations:
        print("OpenSSL resources must import conflux.openssl_raii", file=sys.stderr)
        print("\n".join(violations), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
