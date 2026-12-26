#!/usr/bin/env python3
"""
syscall-census — the pinned syscall surface, made diffable.

A "safe" isolation claim must be diffable, not narrated: this tool runs
the deployment artifact under strace across a battery — the corpus, the
fetch-gate socket pair (micro fetching mikro's own HTTP server: listen/
accept and connect/poll/read/write from the same binary), and a
mikroserve boot — and aggregates the distinct syscall surface into a
sorted, counted, pinneable artifact. A seccomp/landlock whitelist is
generated from the pin; the pin changes only when the battery or the
runtime legitimately changes, and any diff is a code review.

Usage (inside the target Linux environment; strace required):
  python3 tools/syscall-census.py --emit  file   write the raw union
  python3 tools/syscall-census.py --pin   file   write the pin header+union
  python3 tools/syscall-census.py --diff  file   loud, both-way diff vs pin

Scratch I/O: the battery writes its strace logs and the assembled
mikroserve smoke bundle into a mkdtemp scratch dir outside the repo
($TMPDIR; override with MIKRO_CENSUS_SCRATCH), never into the repo's
build/ — a static release build traced on Alpine must not dirty the
checkout it runs from. The repo is read-only to this tool.

Notes on fidelity:
- execve is reported but flagged: it appears once per straced launch
  (the tracer shows the tracee's exec); a whitelist must allow the
  runtime's own spawn. ptrace is strace's machinery, never mikro's.
- the mikroserve server is SIGKILLed after serving (a listener never
  quiesces); raw-log aggregation survives kills — a `-c` summary
  would not, which is why logs are parsed, not summarized.
"""
import glob
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = Path(os.environ.get("MIKRO_BIN", ROOT / "build" / "mikro"))
CSR = re.compile(r"^(?:\d+\s+)?([a-zA-Z_][a-zA-Z_0-9]*)\(")
TRACER = {"ptrace"}  # strace's own machinery, never the runtime's
LAUNCH = {"execve"}  # the spawn vector itself; reported, flagged in the pin


def parse(log, counts):
    try:
        with open(log, errors="replace") as fh:
            for line in fh:
                m = CSR.match(line)
                if m:
                    counts[m.group(1)] += 1
    except OSError:
        pass


def wait_for(path, needle, timeout=10.0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if needle in Path(path).read_text(errors="replace"):
                return True
        except OSError:
            pass
        time.sleep(0.05)
    return False


def battery(tmp):
    """Run the battery under strace; returns syscall Counter."""
    counts = Counter()
    # 1. the corpus — scripts that fail in a given census environment
    # (mac-specific bits) still exercise the surface they reach; their
    # syscalls still count.
    for f in sorted(glob.glob(str(ROOT / "test" / "*.js"))):
        log = tmp / ("corpus-" + Path(f).stem + ".log")
        try:
            subprocess.run(
                ["strace", "-f", "-qq", "-o", str(log),
                 str(BIN), f],
                capture_output=True, timeout=90)
        except subprocess.TimeoutExpired:
            pass
        parse(log, counts)
        log.unlink(missing_ok=True)

    # 2. the fetch pair: mikro's blocking client against mikro's own
    # server — the full socket surface from the runtime alone. Wait for
    # the server's readiness marker (the make gate greps it), then drive
    # the client — without an accepted connection the census measures nothing
    srm = tmp / "fetch-server.log"
    servo = tmp / "fetch-server.out"
    with open(servo, "w") as so:
        sproc = subprocess.Popen(
            ["strace", "-f", "-qq", "-o", str(srm), str(BIN),
             str(ROOT / "test" / "fetch-gate" / "server.mjs")],
            stdout=so, stderr=subprocess.STDOUT,
            start_new_session=True)  # own process group: SIGKILLing the
            # tracer detaches the tracee and orphans it — a group kill
            # takes strace and tracee out together
    ready = wait_for(servo, "server ready", timeout=15.0)
    if not ready:
        print("census: fetch server never reported ready", file=sys.stderr)
    clog = tmp / "fetch-client.log"
    try:
        subprocess.run(
            ["strace", "-f", "-qq", "-o", str(clog), str(BIN),
             str(ROOT / "test" / "fetch-gate" / "client.mjs")],
            capture_output=True, timeout=30)
        parse(clog, counts)
        clog.unlink(missing_ok=True)
    except subprocess.TimeoutExpired:
        pass
    try:
        os.killpg(os.getpgid(sproc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    sproc.wait()
    parse(srm, counts)
    srm.unlink(missing_ok=True)
    servo.unlink(missing_ok=True)

    # 3. mikroserve boot: the vendored service bundle behind the same
    # binary — the most socket-shape-rich server surface. Assemble the
    # smoke bundle the same way the make gate does (export block
    # stripped, gate driver appended). Assembled in the scratch dir —
    # the repo's build/ is never written.
    smoke = tmp / "mikroserve-gate-smoke.mjs"
    vend = (ROOT / "test" / "vendor" / "mikroserve.mjs").read_text(
        encoding="utf-8", errors="replace")
    driver = (ROOT / "test" / "mikroserve-gate" / "driver.js").read_text(
        encoding="utf-8", errors="replace")
    smoke.write_text(
        vend.split("\nexport {")[0] + "\n" + driver)
    mlog = tmp / "serve.log"
    mproc = subprocess.Popen(
        ["strace", "-f", "-qq", "-o", str(mlog), str(BIN), str(smoke)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        start_new_session=True)
    # let it boot and settle on the listener, then kill the whole group;
    # raw logs survive, the tracee does not outlive the tracer
    time.sleep(2.5)
    try:
        os.killpg(os.getpgid(mproc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    mproc.wait()
    parse(mlog, counts)
    mlog.unlink(missing_ok=True)

    # 4. the reexec battery: mikro re-execs itself under limits (the
    # MIKRO_ALLOW_REEXEC opt-in) — the fork/rlimit/wait4/kill surface.
    # -f follows the child into its own boot; both processes' syscalls
    # count toward the union.
    rlog = tmp / "reexec.log"
    try:
        subprocess.run(
            ["strace", "-f", "-qq", "-o", str(rlog), str(BIN),
             str(ROOT / "test" / "reexec-gate" / "census.mjs")],
            capture_output=True, timeout=30,
            env={**os.environ, "MIKRO_ALLOW_REEXEC": "1"})
    except subprocess.TimeoutExpired:
        pass
    parse(rlog, counts)
    rlog.unlink(missing_ok=True)
    return counts


def main():
    args = sys.argv[1:]
    if not (set(args) & {"--emit", "--pin", "--diff"}):
        print(__doc__)
        return 1
    mode = [a for a in ("--emit", "--pin", "--diff") if a in args][0]
    target = Path(args[args.index(mode) + 1]) if len(args) > args.index(mode) + 1 else None
    tmp = Path(tempfile.mkdtemp(
        prefix="mikro-census-",
        dir=os.environ.get("MIKRO_CENSUS_SCRATCH") or None))
    try:
        counts = battery(tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    for s in TRACER:
        counts.pop(s, None)
    union = sorted(counts)
    total = sum(counts.values())
    arch = subprocess.run(["uname", "-m"], capture_output=True, text=True)
    arch = arch.stdout.strip()
    print(f"syscall census ({arch}, {BIN}): "
          f"{len(union)} distinct syscalls, {total} calls")
    if mode == "--emit":
        for s in union:
            print(f"  {counts[s]:9d}  {s}", file=sys.stderr)
        return 0
    if mode == "--pin":
        if not target:
            print("pin: no path")
            return 1
        with open(target, "w") as fh:
            fh.write(
                f"# syscall census — {arch}, static musl artifact.\n"
                f"# The seccomp/landlock whitelist generates FROM this "
                f"pin. execve\n"
                f"# is the spawn vector itself: allow it for the runtime "
                f"launch and\n# transmit nothing else. Any addition to "
                f"this file is a code review.\n")
            for s in union:
                fh.write(f"{s}  {counts[s]}\n")
        print(f"pinned: {len(union)} syscalls -> {target}")
        return 0
    if mode == "--diff":
        pin = [l.split()[0] for l in target.read_text().splitlines()
               if l and not l.startswith("#")]
        extra = [s for s in union if s not in pin]
        gone = [s for s in pin if s not in union]
        if extra:
            print("census: NEW SYSCALLS (code review required):")
            for s in extra:
                print(f"  + {s} ({counts[s]} calls)")
        if gone:
            print("census: pinned-but-absent (pin rotted, prune it):")
            for s in gone:
                print(f"  - {s}")
        if extra or gone:
            print("syscall census: DIFF")
            return 1
        print(f"syscall census: ok ({len(union)} syscalls, pinned)")
        return 0


if __name__ == "__main__":
    sys.exit(main())
