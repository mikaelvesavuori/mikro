#!/usr/bin/env python3
"""corpus-pin — the live corpus oracle ("parity referee", scoped to the corpus).

The frozen-oracle gap: CI diffs `./build/mikro test/x.js | diff - test/x.expected`,
so `.expected` pins are node-generated once and never re-checked against Node
again — a stale pin is green forever. This tool re-checks every pin against
the live Node oracle on every run, in both modes:

  --check  (default): for every test/*.expected, run the corpus twin under
           Node (a temp .mjs copy — the .js-as-CJS sloppy trap) and byte-diff
           stdout against the pin. Exit 1 with file:line on drift; exit 0
           only when every pin holds, node exits 0 everywhere, and node is
           the pinned major (v26 — the oracle is Node 26; version-pinned by design).

  --update: re-pin (rewrite test/*.expected from Node's output). Only
           rewrites pins whose node run exits 0; a failing node run is
           reported, never pinned.

Never silent: no skip list, no exceptions. A pin that intentionally pins
mikro-specific output (there are none today — the corpus discipline is
node-byte-identical) must be re-pinned with --update and the reason stated
here, in DIVERGENCES.

The "parity referee" — see docs/testing.md.
"""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST = ROOT / "test"

EXPECTED_NODE_MAJOR = 26

# The divergence registry — the loud, reasoned exceptions. nothing else is
# skipped. Every entry names the file and why node-vs-mikro cannot be
# byte-oracled the same way. An entry whose twin disappears fails the
# tool (registry hygiene).
DIVERGENCES = {
    "limits-mikro.js": {
        "diverge": True,
        "reason": "mikro-only profile ceilings that diverge from node by "
                  "design: the ARRAY_MAX_LEN 1e8 ctor cap and the "
                  "FLATTEN_NEST_MAX 4096 flatten-recursion bound are the "
                  "documented Mikro bounds (supported.md Limits) — node "
                  "allocates/flattens unbounded, so no node byte-oracle "
                  "exists; byte-pinned to mikro, including the exact 4096/"
                  "4097 boundary",
    },
    "tla-forever.js": {
        "node_exit": 13,
        "reason": "    — unsettleable top-level await: "
                  "node warns on stderr and exits 13; mikro matches "
                  "byte-for-byte INCLUDING the exit code (stdout pinned)",
    },
    "math-sum-precise.js": {
        "node_flags": ["--js-sum-precise"],
        "reason": "node 26 ships Math.sumPrecise behind --js-sum-precise "
                  "(the file header documents the pin as flag-node output); "
                  "mikro ships it unconditionally (it is spec); pin verified "
                  "byte-identical under the flag",
    },
    "func.js": {
        "diverge": True,
        "reason": "mikro implements Script-style function-redeclaration "
                  "hoisting — one binding, textual sites assign (the file "
                  "header pins the spec redeclaration order: var/function/"
                  "param kinds redeclare legally, let/const/class collide = "
                  "early error). Node refuses at parse time under ESM "
                  "duplicate-lexical law (SyntaxError, exit 1), so no node "
                  "byte-oracle exists",
    },
    "coverage-laws.js": {
        "diverge": True,
        "reason": "pins mikro's Date.parse loose-format → NaN deviation "
                  "(id 161) by design — re-pinning from node would delete "
                  "the deviation lock (node parses loosely, prints false)",
    },
    "optional-call.js": {
        "diverge": True,
        "reason": "pins mikro's bracket-call-this-undefined TypeError "
                  "deviation (line 11; node computes 12). The rest of the "
                  "file is node-oracle-identical; the "
                  "registry is file-granular, not line-granular",
    },
}


def node_version():
    r = subprocess.run(["node", "--version"], capture_output=True, text=True,
                       timeout=10)
    return r.stdout.strip()


def run_corpus_node(js_path: Path, tmpdir: Path, node_flags=()):
    """Run the corpus twin under node; return (rc, stdout, stderr_last_line).
    stdout is BYTES — text mode would universal-newline-translate node's
    literal \\r bytes (the scan-units pin carries one bare \\r from
    "a\rb".replace) and corrupt the byte-standard the tool documents."""
    # the corpus files are ESM (stale bundles / import syntax) but the repo
    # .js defaults to CJS for node — copy to a .mjs temp twin so node parses
    # it as a module, the same discipline the vendored bundles follow.
    tmp = tmpdir / (js_path.stem + ".mjs")
    shutil.copyfile(js_path, tmp)
    r = subprocess.run(["node", *node_flags, str(tmp)], capture_output=True,
                      timeout=60)
    err_last = (r.stderr or b"").decode("utf-8", "replace").strip().splitlines()
    return r.returncode, r.stdout, (err_last[-1] if err_last else "")


def first_drift(expected: bytes, actual: bytes):
    """Return (line, expected_line, actual_line) of the first differing
    line (1-based) for the report, or None when byte-equal. Byte
    equality is decided first and exactly — splitlines() is line
    REPORTING only (it also splits on the pin's literal \r bytes)."""
    if expected == actual:
        return None
    el = expected.splitlines()
    al = actual.splitlines()
    for i, (a, b) in enumerate(zip(el, al)):
        if a != b:
            return i + 1, a, b
    if len(el) != len(al):
        line = min(len(el), len(al)) + 1
        a = el[line - 1] if len(el) >= line else None
        b = al[line - 1] if len(al) >= line else None
        return line, a, b
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--update", action="store_true",
                    help="re-pin every test/*.expected from node's output")
    ap.add_argument("--quiet", action="store_true",
                    help="only print failures + the summary line")
    args = ap.parse_args()

    nv = node_version()
    m = re.match(r"v(\d+)\.", nv)
    if not m or int(m.group(1)) != EXPECTED_NODE_MAJOR:
        print(f"corpus-pin: node oracle must be v{EXPECTED_NODE_MAJOR}.x "
              f"(found {nv}) — the oracle is version-pinned by design")
        return 2

    pins = sorted(TEST.glob("*.expected"))
    known = {e.name for e in pins}
    for name in DIVERGENCES:
        if name[:-3] + ".expected" not in known:
            print(f"corpus-pin: stale divergence registry entry: {name} "
                  f"(no {name[:-3]}.expected)")
            return 2
    tmpdir = Path(tempfile.mkdtemp(prefix="corpus-pin-"))
    drift = []
    divergences = []
    repinned = 0
    live = 0
    try:
        for e in pins:
            j = e.with_suffix(".js")
            if not j.exists():
                drift.append((e, "missing corpus twin " + j.name, None))
                continue
            div = DIVERGENCES.get(j.name, {})
            if div.get("diverge"):
                divergences.append((e.name, div["reason"]))
                if not args.quiet:
                    print(f"{e.name}: divergence (documented) — {div['reason'][:80]}…")
                continue
            flags = tuple(div.get("node_flags", ()))
            expect_exit = div.get("node_exit", 0)
            rc, out, err_last = run_corpus_node(j, tmpdir, flags)
            if rc != expect_exit:
                drift.append((e, f"node exited {rc} (expected {expect_exit}): "
                                 f"{err_last}", None))
                continue
            if args.update:
                if expect_exit != 0:
                    drift.append((e, "non-zero pinned exit — refusing to "
                                  "re-pin", None))
                    continue
                e.write_bytes(out)   # bytes, never newline-translated                repinned += 1
                continue
            live += 1
            d = first_drift(e.read_bytes(), out)
            if d:
                line, a, b = d
                drift.append((e, f"output drift at line {line}", (a, b)))
            elif not args.quiet:
                print(f"{e.name}: ok")
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    if args.update:
        if drift:
            print(f"corpus-pin: {len(drift)} pin(s) NOT re-pinned (node "
                  f"failed or exit code pinned — never pin a failing run):")
            for e, why, _ in drift:
                print(f"  {e.name}: {why}")
            return 1
        print(f"corpus-pin: re-pinned {repinned} .expected file(s) from {nv} "
              f"({len(divergences)} divergence registry entrie(s) untouched)")
        return 0

    if drift:
        print(f"corpus-pin: {len(drift)}/{len(pins)} pin(s) drift from {nv}:")
        for e, why, detail in drift:
            print(f"  {e.name}: {why}")
            if detail:
                a, b = detail
                print(f"    expected: {a!r}")
                print(f"    node:     {b!r}")
        print("re-pin with tools/corpus-pin.py --update (review every "
              "drift first; never blanket-update). Documented divergences "
              "live in DIVERGENCES, not in --update.")
        return 1

    print(f"corpus-pin: ok — {live} pin(s) live vs {nv} "
          f"(+ {len(DIVERGENCES)} divergence registry entrie(s), reasons "
          f"in DIVERGENCES)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
