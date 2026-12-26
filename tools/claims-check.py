#!/usr/bin/env python3
"""claims-check — mikro's public-claim numbers, derived, not remembered.

The docs' aggregate numbers are hand-maintained today and keep rotting
(17-vs-20 gates, 60-vs-58 corpus claims, stale syscall counts). This
tool derives every number it checks from the repo itself and fails
loudly when any public document disagrees:

  gates          = *-gate prereqs on the Makefile's `test:` line
  corpus js      = test/*.js (top level)
  corpus expected= test/*.expected
  syscall pin    = non-comment, non-blank lines in
                   test/syscall-census/pinned-x86_64.txt
  make trust     = the "gates N" in its @echo line
  t262 slice     = test/t262/language + test/t262/built-ins *.js
                   (the vendored in-slice test262 windows)

Out of scope on purpose (documented, not forgotten):
  - file-size claims ("~1.5 MB static binary") — platform-dependent;
  - perf claims (cold-start ms, rps, ratios) — host-dependent, CI-canary
    territory;
  - fuzzer seeds (200/2000) — a run-parameter, not a repo invariant;
  - release receipts — historical numbers, not current-state claims.

Exit 0 = every checked claim matches its derivation; 1 = mismatches
(each printed with file:line, expected and found); 2 = the tool cannot
derive a baseline (a structurally broken repo state — loud, never
silent).

Never edits anything. The fix for a red finding is to make the doc
state the derived truth, in a human-reviewed commit.
"""

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

SCAN_FILES = (
    [ROOT / "README.md", ROOT / "docs/deviations.md", ROOT / "docs/modules.md"]
    # the public pages live in the Starlight site's content collection
    # (docs/src/content/docs, recursive) — same files, same claims
    + sorted((ROOT / "docs/src/content/docs").glob("**/*.md"))
)


def _read(path):
    try:
        return path.read_text(encoding="utf-8")
    except OSError as e:
        die(f"cannot read {path}: {e}")


def die(msg):
    print(f"claims-check: {msg}", file=sys.stderr)
    sys.exit(2)


def gate_count():
    """Number of gates in the manifest (test/gates.json)."""
    data = json.loads(_read(ROOT / "test" / "gates.json"))
    return len(data["gates"])


def corpus_js():
    return len(list(ROOT.glob("test/*.js")))


def corpus_expected():
    return len(list(ROOT.glob("test/*.expected")))


def syscall_pin_x86_64():
    src = _read(ROOT / "test" / "syscall-census" / "pinned-x86_64.txt")
    n = sum(1 for line in src.splitlines()
            if line.strip() and not line.lstrip().startswith("#"))
    if n == 0:
        die("syscall census pin parsed to zero entries")
    return n


def t262_slice():
    n = (len(list(ROOT.glob("test/t262/language/**/*.js")))
         + len(list(ROOT.glob("test/t262/built-ins/**/*.js"))))
    if n == 0:
        die("test262 slice globbed to zero files")
    return n


def trust_echo_gate():
    mk = _read(ROOT / "Makefile")
    m = re.search(r'trust:.*?echo\s+"trust:\s*gates\s*(\d+)', mk, re.S)
    return int(m.group(1)) if m else None


# pattern -> (expected-value-fn, human label)
RULES = [
    (re.compile(r"(\d+)\s+(?:parity\s+|node-twin\s+)?gates?\b"), gate_count,
     "gates (Makefile test: line)"),
    (re.compile(r"(\d+)-file\s+(?:check\s+)?corpus\b"), corpus_js,
     "corpus .js files (test/*.js)"),
    (re.compile(r"(\d+)\s+corpus\s+files\b"), corpus_js,
     "corpus .js files (test/*.js)"),
    (re.compile(r"check-pins\s+all\s+(\d+)\b"), corpus_js,
     "corpus .js files (test/*.js)"),
    (re.compile(r"(\d+)\s+corpus\s+transcripts\b"), corpus_expected,
     "byte-pinned transcripts (test/*.expected)"),
    (re.compile(r"(\d+)\s+byte-pinned\b"), corpus_expected,
     "byte-pinned transcripts (test/*.expected)"),
    (re.compile(r"(\d{1,3}(?:,\d{3})+)\s+vendored\s+test262\s+tests\b"), t262_slice,
     "vendored test262 slice (language + built-ins windows)"),
    (re.compile(r"(\d+)-syscall\b"), syscall_pin_x86_64,
     "x86_64 syscall census pin"),
    (re.compile(r"(\d+)\s+syscalls,\b"), syscall_pin_x86_64,
     "x86_64 syscall census pin"),
    (re.compile(r"(\d+)\s+syscalls\s+total\b"), syscall_pin_x86_64,
     "x86_64 syscall census pin"),
]


EXCLUSIONS_RE = re.compile(
    r"<!-- profile-exclusions:start -->(.*?)<!-- profile-exclusions:end -->", re.S)


def profile_exclusions():
    """The exclusion list, pinned in the README between sentinel markers.

    README.md is the list of record; the block between the sentinels is the
    front door, so the markers and a sane token count are required — delete
    the block and the gate fails.
    """
    text = _read(ROOT / "README.md")
    m = EXCLUSIONS_RE.search(text)
    if not m:
        print("MISMATCH README.md: profile-exclusions markers missing "
              "(expected <!-- profile-exclusions:start --> ... :end -->)")
        return None
    tokens = set(re.findall(r"`([^`]+)`", m.group(1)))
    if len(tokens) < 10:
        print(f"MISMATCH README.md: exclusion block parses to {len(tokens)} "
              f"token(s) — expected the full names-only list")
        return None
    return len(tokens)


def main():
    files = [f for f in SCAN_FILES if f.exists()]
    missing = [str(f.relative_to(ROOT)) for f in SCAN_FILES if not f.exists()]
    if missing:
        print(f"claims-check: note — scanned files absent, skipped: {', '.join(missing)}")

    failures = []
    checks = 0
    for f in files:
        rel = f.relative_to(ROOT)
        for i, line in enumerate(_read(f).splitlines(), 1):
            for pat, expected_fn, label in RULES:
                for m in pat.finditer(line):
                    checks += 1
                    found = int(m.group(1).replace(",", ""))
                    expected = expected_fn()
                    if found != expected:
                        failures.append(
                            f"{rel}:{i}: claims {found}, repo derives {expected}  [{label}]\n"
                            f"    {line.strip()[:160]}")

    # the profile-exclusion block must be intact in the README
    excl_n = profile_exclusions()
    checks += 1
    if excl_n is None:
        failures.append("profile-exclusions: the README's exclusion block is missing or broken (see MISMATCH lines above)")

    # the Makefile's own trust echo must agree with the derived gate count
    echo_n = trust_echo_gate()
    checks += 1
    if echo_n is not None and echo_n != gate_count():
        failures.append(
            f"Makefile: trust echo says gates {echo_n}, Makefile test: line derives {gate_count()}\n"
            f'    @echo "trust: gates {echo_n} + ..."')

    for fline in failures:
        print(f"MISMATCH {fline}")
    status = "ok" if not failures else "FAIL"
    print(f"claims-check: {status} — {checks} claim(s) checked across {len(files)} file(s), "
          f"gates={gate_count()} corpus-js={corpus_js()} expected={corpus_expected()} "
          f"syscall-pin={syscall_pin_x86_64()} t262-slice={t262_slice()}")
    sys.exit(0 if not failures else 1)


if __name__ == "__main__":
    main()
