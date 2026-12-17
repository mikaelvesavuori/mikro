#!/usr/bin/env python3
"""piko-bench — node vs mikro over the real bundled PikoDB (the
production bundle), one measurement per tier PikoDB exercises.

Assembles the vendored pikodb with test/piko-bench/{driver,boot}.js the
same way the gates do (export block stripped, driver appended), runs
both runtimes and half-diffs nothing: the functional transcripts on
stdout must be byte-identical (that is the gate — it fails loud),
while the timing lines on stderr are data, compared as medians and
never adjudicated. Plus the boot axis: process spawn to a live
database with one durable record round-trip.

Fails on: a crashed runtime, a transcript mismatch, node missing.
Never fails on a ratio. rounds via PIKO_BENCH_ROUNDS (default 3).
"""
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
DB = BUILD / "piko-bench-db"
ROUNDS = int(os.environ.get("PIKO_BENCH_ROUNDS", "3"))
BENCH = "build/piko-bench.mjs"
BOOT = "build/piko-bench-boot.mjs"

TIMING_RE = re.compile(r"TIMING (\S+) ops=(\d+) ms=([\d.]+) perop_us=([\d.]+)")


def assemble(out_name, driver):
    vendor = (ROOT / "test/vendor/pikodb.mjs").read_text()
    head = vendor.split("\nexport {", 1)[0]
    (ROOT / out_name).write_text(head + "\n" + (ROOT / driver).read_text())


def run(cmd):
    try:
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                           timeout=600)
    except subprocess.TimeoutExpired:
        sys.exit("piko-bench: %s timed out" % " ".join(cmd))
    if p.returncode != 0 or "FATAL:" in p.stdout:
        print(p.stdout, end="")
        print(p.stderr, end="", file=sys.stderr)
        sys.exit("piko-bench: %s crashed (exit %d)" % (" ".join(cmd), p.returncode))
    return p.stdout, p.stderr


def med_runs(cmd):
    """Rounds of the full battery; returns (reference stdout, per-section
    median per-op µs, all transcripts)."""
    outs, timed = [], []
    for _ in range(ROUNDS):
        shutil.rmtree(DB, ignore_errors=True)
        out, errput = run(cmd)
        outs.append(out)
        timed.append({m[0]: float(m[3]) for m in TIMING_RE.findall(errput)})
    ref = outs[0]
    med = {}
    for sec in timed[0]:
        med[sec] = statistics.median(t[sec] for t in timed)
    return ref, med, outs


def boot_ms(cmd, n=7):
    ts = []
    for _ in range(n):
        shutil.rmtree(DB, ignore_errors=True)
        t0 = time.perf_counter()
        run(cmd)
        ts.append((time.perf_counter() - t0) * 1000.0)
    return statistics.median(ts)


def main():
    if not shutil.which("node"):
        sys.exit("piko-bench: node is required on PATH")
    BUILD.mkdir(exist_ok=True)
    assemble(BENCH, "test/piko-bench/driver.js")
    assemble(BOOT, "test/piko-bench/boot.js")

    node_ref, node_med, node_outs = med_runs(["node", BENCH])
    mik_ref, mik_med, mik_outs = med_runs(["./build/mikro", BENCH])

    mismatch = None
    for i, o in enumerate(node_outs + mik_outs):
        if o != node_ref:
            mismatch = i
            break
    if node_ref != mik_ref or mismatch is not None:
        print("piko-bench: transcript mismatch — the runtimes disagree on "
              "functional output; this is a CORRECTNESS failure, not a "
              "measurement", file=sys.stderr)
        import difflib
        a = node_ref.splitlines()
        b = mik_ref.splitlines()
        for line in difflib.unified_diff(a, b, "node", "mikro", lineterm=""):
            print(line, file=sys.stderr)
        sys.exit(1)

    print("piko-bench: transcripts byte-identical across %d rounds x 2 "
          "runtimes (correctness green)" % ROUNDS)
    print()
    print("  %-26s %12s %12s %8s" % ("section", "node us/op", "mikro us/op", "ratio"))
    for sec in node_med:
        n, m = node_med[sec], mik_med[sec]
        print("  %-26s %12.2f %12.2f %7.2fx" % (sec, n, m, m / n))
    nb = boot_ms(["node", BOOT])
    mb = boot_ms(["./build/mikro", BOOT])
    print("  %-26s %12.1f %12.1f %7.2fx"
          % ("boot-to-record (ms)", nb, mb, mb / nb))
    print()
    print("piko-bench: measurement recorded; ratios are data, not gates")
    shutil.rmtree(DB, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
