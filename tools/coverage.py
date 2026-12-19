#!/usr/bin/env python3
"""coverage — source-based coverage over the corpus and the gates, ratcheted.

Builds the engine with clang's source-based instrumentation, runs every
test/*.js corpus file and every gate from `test/gates.json`,
merges the profiles (continuous mode — the gates' servers
are kill -9'd by design, and plain profraws only flush at clean exit;
%p-%c live-maps the counters, verified on Apple clang 21 / xcrun), and
compares line/function/region coverage against test/coverage-floor.json.

Gate semantics — a red run means the floor regressed:
  - any of lines/functions/regions below the recorded floor -> exit 1
  - coverage improves -> reported, not failed; tighten with --update

Per-file tier — the aggregate lets a thin file hide (main.c sat at
~24% while the union read 77.9%); files listed under "per_file" in the
floor carry their own line-coverage ratchet against the same measured
run. Tracked files never go unnoticed:

  - a tracked file below its floor -> REGRESSION, exit 1
  - a tracked file missing from the report (rename/delete of the
    source) -> REGRESSION, exit 1
  - tools/coverage.py --track src/main.c  — register/refresh file(s)
    at the current measurement (comma-separated list ok); aggregate
    floor values are left untouched
  - --update refreshes the tracked set too (raising or lowering with
    the measurement — same deliberate-act semantics as the aggregate)

  python3 tools/coverage.py            # measure + gate (exit 0/1)
  python3 tools/coverage.py --update   # rewrite test/coverage-floor.json
  python3 tools/coverage.py --keep     # leave the instrumented build + report in place

The run ends by rebuilding build/mikro normally (the instrumented binary
must never masquerade as the artifact); --keep skips that and leaves
build/coverage/report.txt for inspection.

Requires clang and the llvm tools (xcrun llvm-profdata/llvm-cov on
macOS, or a path with llvm-profdata/llvm-cov). Continuous mode needs
Apple clang: upstream clang 18/19 (ubuntu:24.04) emits
0-byte profraws with %c — "LLVM Profile Error: __llvm_profile_counter_bias
undefined"; plain %p works but loses the gates' kill -9'd servers, so the
union cannot be measured there. Writes only under
build/coverage/. The corpus-only numbers are reported as a breakdown
alongside the union numbers — the union is the floor; the corpus-only
split keeps the gap visible (the corpus cannot see the I/O modules;
the gates drive them over live sockets).
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FLOOR = ROOT / "test" / "coverage-floor.json"
COV = ROOT / "build" / "coverage"
BIN = ROOT / "build" / "mikro"
UPDATE = "--update" in sys.argv
KEEP = "--keep" in sys.argv
# --track FILE[,FILE...] — register/refresh per-file floors at the
# current measurement (repeatable; see the docstring's per-file tier)
TRACK: list[str] = []
_argv = iter(sys.argv[1:])
for _a in _argv:
    if _a == "--track":
        _n = next(_argv, None)
        if not _n:
            sys.exit("coverage: --track needs a file argument "
                     "(e.g. --track src/main.c)")
        TRACK += [p.strip() for p in _n.split(",") if p.strip()]

# the instrumented build mirrors the Makefile's -I set (# ) — flat includes across the tier directories; keep in sync
# with the Makefile's CFLAGS
CFLAGS = "-std=c11 -O1 -g -Wall -Wextra -Wpedantic -Werror -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -fprofile-instr-generate -fcoverage-mapping -Isrc -Isrc/leaf -Isrc/engine -Isrc/runtime -Isrc/io -Isrc/crypto"


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd))
    subprocess.run(cmd, check=True, **kw)


def llvm_tool(name):
    for cand in (f"llvm-{name}", name):
        if shutil.which(cand):
            return [cand]
    xcrun = shutil.which("xcrun")
    if xcrun:
        return [xcrun, f"llvm-{name}"]
    sys.exit(f"coverage: cannot find llvm-{name} (xcrun nor PATH)")



def gate_prereqs():
    """Every gate in the manifest (test/gates.json)."""
    import json as _json
    return [g["name"] for g in _json.loads(
        (ROOT / "test" / "gates.json").read_text())["gates"]]


def per_file_prev(floor_path):
    """The per-file floor entries already recorded (empty dict if absent)."""
    if not floor_path.exists():
        return {}
    try:
        got = json.loads(floor_path.read_text()).get("per_file", {})
    except (json.JSONDecodeError, OSError):
        return {}
    return got if isinstance(got, dict) else {}


def main():
    subprocess.run(["make", "clean"], cwd=ROOT, check=True,
                   stdout=subprocess.DEVNULL)
    COV.mkdir(parents=True, exist_ok=True)
    for f in COV.glob("*.profraw"):
        f.unlink()
    env = dict(os.environ)
    # continuous mode (%c): the gates' twin servers are kill -9'd by
    # design — plain profraws flush only at clean exit; continuous
    # live-maps the counters so SIGKILL leaves a full profile (measured
    # 49 kb on Apple clang 21 / xcrun)
    env["LLVM_PROFILE_FILE"] = str(COV / "%p-%c.profraw")
    run(["make", f"CC=clang -fprofile-instr-generate -fcoverage-mapping",
         f"CFLAGS={CFLAGS}"], cwd=ROOT, env=env,
        stdout=subprocess.DEVNULL)
    failed = 0
    for js in sorted(ROOT.glob("test/*.js")):
        r = subprocess.run([BIN, js], cwd=ROOT, env=env,
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        if r.returncode != 0:
            failed += 1
    if failed:
        print(f"coverage: {failed} corpus file(s) exited non-zero (counted, not fatal)")
    corpus_raws = sorted(COV.glob("*.profraw"))
    print(f"coverage: corpus phase complete ({len(corpus_raws)} profraws)")
    # merge the corpus-only split first — the corpus-only breakdown (the corpus
    # cannot see the I/O modules; the gates below drive them)
    corpus_profdata = COV / "corpus.profdata"
    merge = llvm_tool("profdata")
    cov_args = llvm_tool("cov")
    subprocess.run(merge + ["merge", "-sparse", "-o", str(corpus_profdata),
                            *[str(r) for r in corpus_raws]], check=True)
    out = subprocess.run(cov_args + ["export", str(BIN),
                                     f"-instr-profile={corpus_profdata}",
                                     "--summary-only", "-format=text"],
                         check=True, capture_output=True,
                         text=True).stdout
    ctot = json.loads(out)["data"][0]["totals"]
    ccur = {"lines": round(100.0 * ctot["lines"]["covered"] / ctot["lines"]["count"], 2) if ctot["lines"]["count"] else 100.0,
            "functions": round(100.0 * ctot["functions"]["covered"] / ctot["functions"]["count"], 2) if ctot["functions"]["count"] else 100.0,
            "regions": round(100.0 * ctot["regions"]["covered"] / ctot["regions"]["count"], 2) if ctot["regions"]["count"] else 100.0}
    print(f"coverage (corpus-only): lines {ccur['lines']}%  functions {ccur['functions']}%  regions {ccur['regions']}%")

    # the gates phase — every *-gate from the Makefile's `test:`
    # prerequisites, under the instrumented binary, over live sockets
    gates = gate_prereqs()
    gate_failed = 0
    for gate in gates:
        r = subprocess.run(["make", gate], cwd=ROOT, env=env,
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        if r.returncode != 0:
            gate_failed += 1
            print(f"coverage: gate {gate} exited {r.returncode} (counted, not fatal)")
    print(f"coverage: gates phase complete ({len(gates)} gates, {gate_failed} exited non-zero)")
    profdata = COV / "mikro.profdata"
    merge = llvm_tool("profdata")
    cov_args = llvm_tool("cov")
    raws = sorted(COV.glob("*.profraw"))
    if not raws:
        sys.exit("coverage: no .profraw files produced")
    merge_cmd = merge + ["merge", "-sparse", "-o", str(profdata), *[str(r) for r in raws]]
    subprocess.run(merge_cmd, check=True)
    export_cmd = cov_args + \
        ["export", str(BIN), f"-instr-profile={profdata}", "--summary-only", "-format=text"]
    out = subprocess.run(export_cmd, check=True, capture_output=True,
                         text=True).stdout
    data = json.loads(out)
    report_cmd = cov_args + ["report", str(BIN),
                             f"-instr-profile={profdata}"]
    rep = subprocess.run(report_cmd, check=True, capture_output=True,
                         text=True).stdout
    (COV / "report.txt").write_text(rep)
    print(f"coverage: per-file report -> {COV / 'report.txt'}")
    tot = data["data"][0]["totals"]

    def pct(d):
        return round(100.0 * d["covered"] / d["count"], 2) if d["count"] else 100.0

    cur = {"lines": pct(tot["lines"]), "functions": pct(tot["functions"]),
           "regions": pct(tot["regions"])}
    print(f"coverage: lines {cur['lines']}%  functions {cur['functions']}%  regions {cur['regions']}% (corpus + gates union)")

    # the per-file tier: a second, full export (the summary-only one
    # above carries totals only) — every file's own line percentage,
    # normalized to repo-relative paths (llvm-cov records them as the
    # compiler saw them: src/main.c and friends)
    full = subprocess.run(cov_args + ["export", str(BIN),
                                      f"-instr-profile={profdata}",
                                      "-format=text"],
                          check=True, capture_output=True,
                          text=True).stdout
    per_cur = {}
    for f in json.loads(full)["data"][0]["files"]:
        name = f["filename"]
        try:
            name = Path(name).resolve().relative_to(ROOT).as_posix()
        except (ValueError, OSError):
            pass
        s = f.get("summary")
        if s and s.get("lines", {}).get("count"):
            per_cur[name] = round(
                100.0 * s["lines"]["covered"] / s["lines"]["count"], 2)

    def per_get(name):
        """resolve a canonical repo path against the export's keys — llvm-cov
        records the path as the compiler saw it, so the prefix may or may
        not include src/; suffix-match both ways when the exact key is
        absent"""
        if name in per_cur:
            return per_cur[name]
        for k, v in per_cur.items():
            if k.endswith("/" + name) or name.endswith("/" + k):
                return v
        return None

    if UPDATE or TRACK:
        from datetime import date
        if not per_cur:
            sys.exit("coverage: per-file export parsed to zero files")
        tracked_now = sorted(set(per_file_prev(FLOOR)) | set(TRACK))
        missing = [t for t in tracked_now if per_get(t) is None]
        if missing:
            sys.exit("coverage: will not pin per-file floors for files "
                     f"missing from the report: {', '.join(missing)} "
                     "(renamed or deleted? adjust per_file deliberately)")
        per = {t: per_get(t) for t in tracked_now}
        prev_per = per_file_prev(FLOOR)
        for t in per:
            prev = prev_per.get(t)
            if prev is not None and per[t] < prev:
                print(f"coverage: note — {t} fell {prev}% -> {per[t]}% "
                      "(floor lowered deliberately?)")
        if TRACK and not UPDATE:
            # --track alone touches only the per-file tier — the aggregate
            # floor keys are the release-time --update workflow's to move
            if not FLOOR.exists():
                sys.exit("coverage: test/coverage-floor.json missing "
                         "(run --update first, then --track)")
            old = json.loads(FLOOR.read_text())
            old["per_file"] = per
            old["measured"] = (f"{date.today().isoformat()} "
                               "(tools/coverage.py --track/update)")
            FLOOR.write_text(json.dumps(old, indent=1) + "\n")
            print(f"coverage: per-file floors written ({len(per)} files) "
                  f"-> {FLOOR.relative_to(ROOT)}")
        else:
            # --update rewrites the tool's own keys but must not eat
            # keys it doesn't own (noise_note and friends): carry them
            # over from the previous floor file
            try:
                prev_floor = json.loads(FLOOR.read_text())
                if not isinstance(prev_floor, dict):
                    prev_floor = {}
            except (OSError, json.JSONDecodeError):
                prev_floor = {}
            floor = {**prev_floor,
                     "measured": f"{date.today().isoformat()} (tools/coverage.py --update)",
                     "basis": "corpus (test/*.js) + all 28 gates from test/gates.json, clang source-based coverage, %p-%c continuous profraws (gates' servers are kill -9'd by design); per_file = per-file line floors for the thinnest files (tools/coverage.py --track)",
                     "corpus_only": ccur,
                     "per_file": per,
                     **cur}
            FLOOR.write_text(json.dumps(floor, indent=1) + "\n")
            print(f"coverage: floor rewritten -> {FLOOR.relative_to(ROOT)}")
        if not KEEP:
            subprocess.run(["make", "clean"], cwd=ROOT, check=True,
                           stdout=subprocess.DEVNULL)
            subprocess.run(["make"], cwd=ROOT, check=True,
                           stdout=subprocess.DEVNULL)
        return 0

    if not FLOOR.exists():
        print("coverage: test/coverage-floor.json missing (run --update)", file=sys.stderr)
        return 2
    floor = json.loads(FLOOR.read_text())
    problems = [f"{k} {cur[k]}% < floor {floor[k]}%"
                for k in ("lines", "functions", "regions")
                if cur[k] < floor[k]]
    # the per-file tier: below floor, or vanished from the report —
    # a rename that drops a tracked file cannot pass silently
    per_floor = floor.get("per_file", {})
    per_fixed = []
    for name, fl in sorted(per_floor.items()):
        got = per_get(name)
        if got is None:
            problems.append(f"{name} missing from the report "
                            "(source renamed or deleted?)")
        elif got < fl:
            problems.append(f"{name} lines {got}% < floor {fl}%")
        elif got > fl:
            per_fixed.append(f"coverage: note — {name} improved "
                             f"{fl}% -> {got}% (consider --update)")
    if problems:
        if not KEEP:
            subprocess.run(["make", "clean"], cwd=ROOT, check=True,
                           stdout=subprocess.DEVNULL)
            subprocess.run(["make"], cwd=ROOT, check=True,
                           stdout=subprocess.DEVNULL)
        for p in problems:
            print(f"REGRESSION {p}")
        return 1
    fixed = {k: (cur[k], floor[k]) for k in ("lines", "functions", "regions")
             if cur[k] > floor[k]}
    for k, (c, f) in fixed.items():
        print(f"coverage: note — {k} improved {f}% -> {c}% (consider --update)")
    for msg in per_fixed:
        print(msg)
    if per_floor:
        print(f"coverage: per-file tier held ({len(per_floor)} file(s) tracked)")
    print(f"coverage: ok — floor {floor['lines']}/{floor['functions']}/{floor['regions']} held")
    if not KEEP:
        subprocess.run(["make", "clean"], cwd=ROOT, check=True,
                       stdout=subprocess.DEVNULL)
        subprocess.run(["make"], cwd=ROOT, check=True,
                       stdout=subprocess.DEVNULL)
    return 0


if __name__ == "__main__":
    sys.exit(main())
