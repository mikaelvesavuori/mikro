#!/usr/bin/env python3
"""t262-baseline — the conformance ratchet for the vendored test262 slice.

Runs the full in-slice language census against build/mikro and compares
the outcome against test/t262/baseline.json. The baseline records the
current ratcheted state (see its `measured` field; 8032 PASS at the
  baseline); each known failure is accounted for with a curated
reason; boundary-classed refusals are profile law, not failures, and are
not gated (they're enforced by the loud-refusal corpus rows elsewhere).

Gate semantics — a red build means a real regression:
  - any failure without a baseline entry (a new FAIL or a new UNEXPECT)
  - fewer PASSes than the baseline

Improvements (a known-fail that now passes) are reported, never failed;
tighten them with `--update` in the same change that fixes them. `--update`
rewrites the baseline; known reasons are preserved for paths that still
fail, and new failures are recorded with their raw message.

Usage:
  python3 tools/t262-baseline.py                       # the language gate (default)
  python3 tools/t262-baseline.py --window builtins     # the built-ins gate
  python3 tools/t262-baseline.py --window all          # both, language first
  python3 tools/t262-baseline.py --window all --update # regenerate both baselines

The built-ins ratchet lives in test/t262/baseline-builtins.json — a
separate file from test/t262/baseline.json so the language floor is
never loosened by the larger, younger window. --update rewrites the
window(s) it runs; known reasons are preserved for paths that still
fail, and new failures are recorded with their raw message.

Depends on tools/t262-run.py's build/t262-failures.txt dump (one failure
per line; boundary/both-reject carry bracket markers; UNEXPECT lines
lack "mikro:").
"""

import datetime
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASES = {
    "language": ROOT / "test" / "t262" / "baseline.json",
    "builtins": ROOT / "test" / "t262" / "baseline-builtins.json",
}
DUMP = ROOT / "build" / "t262-failures.txt"


def _arg(flag, default):
    if flag in sys.argv:
        i = sys.argv.index(flag)
        return sys.argv[i + 1]
    return default


WINDOW = _arg("--window", "language")
WINDOWS = ["language", "builtins"] if WINDOW == "all" else [WINDOW]
if any(w not in BASES for w in WINDOWS):
    print(f"t262-baseline: unknown --window {WINDOW!r} (language|builtins|all)",
          file=sys.stderr)
    sys.exit(2)

UPDATE = "--update" in sys.argv


def run_window(window):
    BASE = BASES[window]
    if not BASE.exists():
        if UPDATE and window == "builtins":
            man = ROOT / "test" / "t262" / "MANIFEST.json"
            sha = None
            if man.exists():
                try:
                    sha = json.loads(man.read_text()).get("upstream")
                except Exception:
                    sha = None
            print("t262-baseline: no baseline-builtins.json yet — --update will mint it")
            baseline = {"upstream": sha,
                        "measured": None,
                        "window": "built-ins in-slice window ",
                        "counts": {"PASS": 0}, "known_fail": {}}
        else:
            print(f"t262-baseline: {BASE.name} missing", file=sys.stderr)
            return 2
    else:
        baseline = json.loads(BASE.read_text())

    print(f"t262-baseline: running full in-slice {window} census "
          f"(upstream {str(baseline.get('upstream'))[:12]}…)")
    env = dict(os.environ)
    if window == "builtins":
        # the built-ins census runs the runner with a 3s per-test
        # wall clock (default is 10s) — runaway allocations die sooner
        # and lighter. A timeout is a genuine FAIL either way;
        # classification is unchanged. The language window stays
        # at the runner default.
        env["MIKRO_T262_TIMEOUT"] = "3"
    # stdout stays captured (the stats line); the runner's stderr —
    # the heartbeat — streams live so a long census reads as
    # progress, not as a hang
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "t262-run.py"),
                        "--category", window],
                       stdout=subprocess.PIPE, stderr=None,
                       text=True, timeout=7200, env=env)
    stats_line = next((l for l in r.stdout.splitlines() if l.startswith("{")), None)
    if stats_line is None:
        sys.stderr.write("t262-baseline: runner printed no stats:\n" + r.stdout[-2000:] + "\n")
        return 2
    stats = json.loads(stats_line)

    lines = [l.rstrip("\n") for l in DUMP.read_text().splitlines() if l.strip()]
    genuine = [l for l in lines if "[boundary]" not in l and "[both-reject]" not in l]
    # an async-marker line in the dump means mikro's async drive failed the
    # test ($DONE protocol: "Test262:AsyncTestFailure" / "never completed") —
    # a genuine failure, not an early-error verdict; only bare lines with no
    # "mikro:" prefix and no async marker are UNEXPECT (early-error accepted)
    def is_async_marker(l):
        return ("Test262:AsyncTestFailure" in l or
                "Test262:AsyncTestComplete" in l or
                "async test never completed" in l)
    unexpected = [l for l in genuine if "mikro:" not in l and not is_async_marker(l)]
    fails = [l for l in genuine if "mikro:" in l or is_async_marker(l)]
    fail_paths = {l.split(":", 1)[0] for l in fails}
    unexp_paths = {l.split(":", 1)[0] for l in unexpected}

    known = baseline["known_fail"]
    raw = {l.split(":", 1)[0]: l for l in genuine}

    if UPDATE:
        new_known = {}
        for path in sorted(fail_paths | unexp_paths):
            new_known[path] = known.get(path) or raw[path].split(": ", 1)[-1][:200]
        new = {
            "upstream": baseline["upstream"],
            "measured": f"{datetime.date.today().isoformat()} (regenerated by tools/t262-baseline.py --update)",
            "window": baseline["window"],
            "counts": stats,
            "known_fail": new_known,
        }
        BASE.write_text(json.dumps(new, indent=1, sort_keys=False) + "\n")
        print(f"t262-baseline: baseline rewritten — PASS {stats['PASS']} "
              f"FAIL {stats['FAIL']} UNEXPECT {stats['UNEXPECT']} known {len(new_known)}")
        return 0

    problems = []
    new_fail = sorted(fail_paths - set(known))
    new_unexp = sorted(unexp_paths - set(known))
    problems += [f"NEW unexplained failure: {p}" for p in new_fail]
    problems += [f"NEW unexplained UNEXPECT: {p}" for p in new_unexp]
    if stats["PASS"] < baseline["counts"]["PASS"]:
        problems.append(f"PASS regressed: {stats['PASS']} < baseline {baseline['counts']['PASS']}")

    fixed = sorted(set(known) - (fail_paths | unexp_paths))
    for p in fixed:
        print(f"t262-baseline: note — {p} no longer fails (candidate for --update)")

    if problems:
        for p in problems:
            print(f"MISMATCH {p}")
        print(f"t262-baseline: FAIL — new={len(new_fail)+len(new_unexp)}, "
              f"PASS {stats['PASS']}/{baseline['counts']['PASS']}")
        return 1
    print(f"t262-baseline: ok — PASS {stats['PASS']} (baseline {baseline['counts']['PASS']}), "
          f"known failures {len(fail_paths) + len(unexp_paths)} "
          f"(0 new), boundary-classed {stats['BOUNDARY']} as profile law")
    return 0


def main():
    rc = 0
    for window in WINDOWS:
        rc = max(rc, run_window(window))
    return rc


if __name__ == "__main__":
    sys.exit(main())
