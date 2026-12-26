#!/usr/bin/env python3
"""vendor-check — the vendored bundles are the oracle for every census
gate; this tool proves they are byte-identical to what the gates expect.

The vendored files under test/vendor/ are "kept byte-for-byte as
produced" by convention (see test/vendor/README.md) — this tool turns
that convention into a check. Any hand edit, accidental touch, or
corrupted copy fails loudly.

Usage:
  python3 tools/vendor-check.py           # verify manifest vs working tree
  python3 tools/vendor-check.py --pin     # rewrite test/vendor/MANIFEST.sha256

MANIFEST.sha256 format (compatible with `shasum -a 256 -c`):
  <sha256>  <filename>
"""
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VENDOR = ROOT / "test" / "vendor"
MANIFEST = VENDOR / "MANIFEST.sha256"


def sha256(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main():
    pin = "--pin" in sys.argv
    files = sorted(VENDOR.glob("*.mjs"))
    if pin:
        lines = [f"{sha256(f)}  {f.name}" for f in files]
        MANIFEST.write_text("\n".join(lines) + "\n")
        print(f"vendor-check: manifest pinned ({len(lines)} bundles) -> {MANIFEST.relative_to(ROOT)}")
        return 0
    if not MANIFEST.exists():
        print("vendor-check: test/vendor/MANIFEST.sha256 missing (run --pin after a reviewed rebundle)", file=sys.stderr)
        return 2
    expected = {}
    for line in MANIFEST.read_text().splitlines():
        if not line.strip():
            continue
        h, name = line.split(None, 1)
        expected[name.strip()] = h
    problems = []
    for f in files:
        want = expected.get(f.name)
        if want is None:
            problems.append(f"new bundle not in manifest: {f.name}")
            continue
        got = sha256(f)
        if got != want:
            problems.append(f"{f.name}: sha256 {got[:16]}… != pinned {want[:16]}…")
    for name in expected:
        if not (VENDOR / name).exists():
            problems.append(f"manifest entry missing on disk: {name}")
    if problems:
        for p in problems:
            print(f"MISMATCH {p}")
        print(f"vendor-check: FAIL — {len(problems)} problem(s). "
              "If the rebundle was intentional, review the diff and re-pin with --pin in the same change.")
        return 1
    print(f"vendor-check: ok — {len(files)} bundles match their pins")
    return 0


if __name__ == "__main__":
    sys.exit(main())
