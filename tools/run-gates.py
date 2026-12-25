#!/usr/bin/env python3
"""run-gates — execute a gate from test/gates.json (the single manifest).

The gate recipes live in this runner, not in the Makefile's inline shell. The Makefile keeps one-line wrappers
(`make x-gate` == `python3 tools/run-gates.py x-gate ./build/mikro`);
`make test` semantics are unchanged.

Usage: python3 tools/run-gates.py <gate-name> [path-to-mikro]
       (cwd = repo root; the binary defaults to ./build/mikro)
"""

import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GATES = json.loads((ROOT / "test" / "gates.json").read_text())["gates"]
BY_NAME = {g["name"]: g for g in GATES}

MIKRO = sys.argv[2] if len(sys.argv) > 2 else "./build/mikro"

def die(msg):
    print(f"run-gates: {msg}", file=sys.stderr)
    sys.exit(1)

def kill_and_reap(pid):
    try:
        os.kill(pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    for _ in range(60):  # ~3s budget: a zombie is reaped instantly
        try:
            rpid, _ = os.waitpid(pid, os.WNOHANG)
        except (ChildProcessError, OSError):
            return  # not our child (or already reaped) — kill alone stands
        if rpid == pid:
            return
        time.sleep(0.05)


def cleanup(pidfile, pattern):
    pid = None
    p = Path(pidfile) if pidfile else None
    if p and p.exists():
        try:
            pid = int(p.read_text().strip())
        except ValueError:
            pid = None
    for target in filter(None, [pid]):
        kill_and_reap(target)
    if pattern:
        subprocess.run(["pkill", "-9", "-f", pattern],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def start_bg(cmd, log, pidfile, env=None):
    with open(log, "wb") as f:
        proc = subprocess.Popen(cmd, cwd=ROOT, env={**os.environ, **(env or {})},
                                stdout=f, stderr=subprocess.STDOUT)
    Path(pidfile).write_text(str(proc.pid))
    return proc

def clear_port(port):
    """sigkill any listener on the port and wait until lsof agrees
    it's quiet — belt-and-braces right before a server starts.
    Fails loudly if the port never quiets (a lingering
    socket must never silently race a fresh boot, and a foreign
    listener must never ride along unnoticed)."""
    for _ in range(600):  # ~30s budget
        r = subprocess.run(["lsof", "-nP", f"-tiTCP:{port}", "-sTCP:LISTEN"],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        pids = r.stdout.decode().split()
        if not pids:
            return
        for pid in pids:
            try:
                kill_and_reap(int(pid))
            except ValueError:
                pass
        time.sleep(0.05)
    die(f"port {port} still busy after 30s — refusing to boot over a stray listener")


def wait_ready(log, needle, tries, gone_msg):
    for _ in range(tries):
        if Path(log).exists() and needle in Path(log).read_text(errors="ignore"):
            return True
        time.sleep(0.05)
    tail = Path(log).read_text(errors="ignore").strip().splitlines()[-8:] if Path(log).exists() else []
    raise SystemExit(f"{gone_msg}\n---- {log} (tail) ----\n" + "\n".join(tail))

def run(cmd, env=None, out=None, err_log=None):
    r = subprocess.run(cmd, cwd=ROOT, env={**os.environ, **(env or {})},
                       stdout=out, stderr=err_log)
    return r.returncode

def diff_files(a, b, msg):
    r = subprocess.run(["diff", a, b], cwd=ROOT)
    if r.returncode != 0:
        die(msg)

def cat_to(files, dest):
    with open(dest, "wb") as out:
        for f in files:
            out.write(Path(f).read_bytes())

def curl_args(args, url):
    """curl argv from a manifest-style [method, path, ...opts]:
    the method becomes -X and the path is folded into the URL — a bare
    positional would be a bogus URL and silently turns the request into
    a plain get."""
    method, rest = args[0], args[2:]
    return ["curl", "-si", "--max-time", "3", "-X", method] + rest + [url]


def rm(paths):
    for p in paths:
        subprocess.run(["rm", "-rf", p], cwd=ROOT,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def build_bundle(g, smoke_name):
    """sed/cat the vendored bundle into build/<gate>-smoke.mjs.

    Gates that run a plain fixture directly (no bundling) omit the
    "bundle" key — the runner uses g["server"] verbatim."""
    src = g.get("bundle")
    if not src:
        return None
    src = Path(src)
    smoke = Path(g["smoke"] if "smoke" in g else smoke_name)
    strip = g.get("strip", "exports-to-eol")
    body = src.read_text()
    if strip == "exports-to-eol":
        idx = body.find("export {")
        if idx != -1:
            body = body[:idx]
    elif strip == "default-to-var":
        body = re.sub(r"(?m)^export default (.+);$", r"var LIB_default = \1;", body)
    pre = g.get("pre", "")
    smoke.write_text(pre + body + Path(g["driver"]).read_text())
    return smoke

def bundle_twin(g):
    smoke_name = g.get("smoke", f"build/{g['name']}-smoke.mjs")
    rm([smoke_name, f"build/{g['name']}-node.txt", f"build/{g['name']}-mikro.txt"])
    smoke = build_bundle(g, None)
    for d in g.get("pre_clean", []):
        rm([d])
    node_out = f"build/{g['name']}-node.txt"
    mikro_out = f"build/{g['name']}-mikro.txt"
    if run(["node", str(smoke)], out=open(node_out, "wb")) != 0:
        die(f"{g['name']}: node run failed")
    for d in g.get("pre_clean", []):
        rm([d])
    if run([MIKRO, str(smoke)], out=open(mikro_out, "wb")) != 0:
        die(f"{g['name']}: mikro run failed")
    for d in g.get("pre_clean", []):
        rm([d])
    diff_files(mikro_out, node_out, f"{g['name']}: twin diverged")
    print(g["ok"])

def fixture_twin(g):
    smoke = build_bundle(g, None)
    rm([f"build/{g['name']}-node.txt", f"build/{g['name']}-mikro.txt",
        f"build/{g['name']}-node-sink.log", f"build/{g['name']}-mikro-sink.log",
        f"build/{g['name']}.pid"])
    node_sink = f"build/{g['name']}-node-sink.log"
    mikro_sink = f"build/{g['name']}-mikro-sink.log"
    node_txt = f"build/{g['name']}-node.txt"
    mikro_txt = f"build/{g['name']}-mikro.txt"
    try:
        start_bg(["node", g["fixture"]], node_sink, f"build/{g['name']}.pid")
        wait_ready(node_sink, g["ready"], 100,
                   f"{g['name']}: sink never became ready (port {g['port']} busy?)")
        if run(["node", str(smoke)], out=open(node_txt, "wb")) != 0:
            die(f"{g['name']}: node client failed")
        cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
        time.sleep(0.2)
        start_bg(["node", g["fixture"]], mikro_sink, f"build/{g['name']}.pid")
        wait_ready(mikro_sink, g["ready"], 100,
                   f"{g['name']}: sink never became ready for the mikro run")
        if run([MIKRO, str(smoke)], out=open(mikro_txt, "wb")) != 0:
            cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
            die(f"{g['name']}: mikro client failed")
    finally:
        cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
    for a, b in g["diffs"]:
        diff_files(a, b, f"{g['name']}: {a} diverged")
    print(g["ok"])

def sink_client_twin(g):
    rm([f"build/{g['name']}-node.txt", f"build/{g['name']}-mikro.txt",
        f"build/{g['name']}-sink.log", f"build/{g['name']}.pid"])
    sink_log = f"build/{g['name']}-sink.log"
    node_txt = f"build/{g['name']}-node.txt"
    mikro_txt = f"build/{g['name']}-mikro.txt"
    try:
        start_bg(["node", g["fixture"]], sink_log, f"build/{g['name']}.pid")
        wait_ready(sink_log, g["ready"], 100,
                   f"{g['name']}: sink never became ready (port {g['port']} busy?)")
        node_cmd = ["node"] + g.get("node_args", []) + [g["client"]]
        node_out = subprocess.run(node_cmd, cwd=ROOT,
                                  env={**os.environ, **g.get("node_env", {})},
                                  stdout=subprocess.PIPE)
        lines = node_out.stdout.decode("utf-8", errors="replace").splitlines(keepends=True)
        for pat in g.get("node_filter", []):
            lines = [l for l in lines if pat not in l]
        Path(node_txt).write_text("".join(lines))
        if node_out.returncode != 0:
            cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
            die(f"{g['name']}: node client failed ({node_out.returncode})")
        if g.get("pre_sleep"):
            time.sleep(g["pre_sleep"])
        if run([MIKRO, g["client"]], env=g.get("mikro_env"),
               out=open(mikro_txt, "wb")) != 0:
            die(f"{g['name']}: mikro client failed")
        diff_files(mikro_txt, node_txt, f"{g['name']}: twin diverged")
        # the golden arms ride the live sink — run them before the finally kills it
        for i, arm in enumerate(g.get("arms", [])):
            out = f"build/{g['name']}-arm{i}.txt"
            if run([MIKRO] + arm["args"], env=arm.get("env"),
                   out=open(out, "wb")) != 0:
                die(f"{g['name']}: arm {i} failed")
            diff_files(out, arm["expect"], f"{g['name']}: arm {i} diverged")
    finally:
        cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
    print(g["ok"])

def four_way(g):
    rm(list(Path("build").glob(f"{g['name']}-*")))
    try:
        srv_log = f"build/{g['name']}-srv-node.log"
        start_bg(["node", g["server"]], srv_log, f"build/{g['name']}.pid")
        wait_ready(srv_log, g["ready"], 100, f"{g['name']}: node server never became ready (port {g['port']} busy?)")
        run(["node", g["client"]], out=open(f"build/{g['name']}-nn.txt", "wb"))
        time.sleep(0.3)
        run([MIKRO, g["client"]], out=open(f"build/{g['name']}-nm.txt", "wb"))
        cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
        srv_log = f"build/{g['name']}-srv-mikro.log"
        start_bg([MIKRO, g["server"]], srv_log, f"build/{g['name']}.pid")
        wait_ready(srv_log, g["ready"], 100, f"{g['name']}: mikro server never became ready")
        run(["node", g["client"]], out=open(f"build/{g['name']}-mn.txt", "wb"))
        time.sleep(0.3)
        run([MIKRO, g["client"]], out=open(f"build/{g['name']}-mm.txt", "wb"))
        for a, b in [("mm", "mn"), ("mm", "nn")]:
            diff_files(f"build/{g['name']}-{a}.txt", f"build/{g['name']}-{b}.txt",
                       f"{g['name']}: {a} vs {b} transcript diverged")
    finally:
        cleanup(f"build/{g['name']}.pid", g["sink_pattern"])
    print(g["ok"])

def ws_twin(g):
    rm(list(Path("build").glob("ws-gate-*")))
    rm(["build/ws-gate.pid", "build/ws-gate-node.pid", "build/ws-gate-mikro.pid"])
    try:
        start_bg(["node", g["node_sink"]], "build/ws-gate-node-srv.log", "build/ws-gate-node.pid")
        start_bg([MIKRO, g["mikro_sink"]], "build/ws-gate-mikro-srv.log", "build/ws-gate-mikro.pid")
        wait_ready("build/ws-gate-node-srv.log", g["ready"], 100,
                   "ws gate: node fixture never became ready (port 3035 busy?)")
        wait_ready("build/ws-gate-mikro-srv.log", g["ready"], 100,
                   "ws gate: mikro sink never became ready (port 3036 busy?)")
        for port, out in [(3035, "nc"), (3036, "mc")]:
            if run(["node", g["client"], f"ws://127.0.0.1:{port}/"],
                   out=open(f"build/ws-gate-{out}.txt", "wb")) != 0:
                die(f"ws gate: client against port {port} failed")
        subprocess.run(["cp", "build/ws-gate-mikro-srv.log", "build/ws-gate-mikro-srv-twin.log"], cwd=ROOT)
        if run(["node", g["rawclient"], "3036"],
               out=open("build/ws-gate-raw.txt", "wb")) != 0:
            die("ws gate: raw codec client failed")
    finally:
        cleanup("build/ws-gate-node.pid", g["node_sink_pattern"])
        cleanup("build/ws-gate-mikro.pid", g["sink_pattern"])
    diff_files("build/ws-gate-nc.txt", "build/ws-gate-mc.txt", "ws gate: client transcripts diverged")
    diff_files("build/ws-gate-node-srv.log", "build/ws-gate-mikro-srv-twin.log",
               "ws gate: server logs diverged")
    raw = Path("build/ws-gate-raw.txt").read_text()
    for row in g["grep_rows"]:
        if row not in raw:
            print(raw)
            die(f"ws gate: missing raw row: {row}")
    print(g["ok"])

def server_golden(g):
    rm([g["log"], g["client_out"], f"build/{g['name']}.pid"])
    try:
        start_bg([MIKRO, g["server"]], g["log"], f"build/{g['name']}.pid",
                  env=g.get("mikro_env"))
        wait_ready(g["log"], g["ready"], 100, f"{g['name']}: mikro server never became ready (port {g['port']} busy?)")
        if run([MIKRO, g["client"]], out=open(g["client_out"], "wb"), err_log=subprocess.STDOUT) != 0:
            die(f"{g['name']}: client failed")
    finally:
        cleanup(f"build/{g['name']}.pid", None)
    combined = f"build/{g['name']}-combined.txt"
    cat_to(g["combine"], combined)
    diff_files(combined, g["expect"],
               f"{g['name']}: transcript diverged from {g['expect']}")
    print(g["ok"])

def plain_twin(g):
    """Run one plain .mjs under node and mikro; byte-diff stdout."""
    rm([f"build/{g['name']}-node.txt", f"build/{g['name']}-mikro.txt"])
    node_out = f"build/{g['name']}-node.txt"
    mikro_out = f"build/{g['name']}-mikro.txt"
    if run(["node", g["script"]], out=open(node_out, "wb")) != 0:
        die(f"{g['name']}: node run failed")
    if run([MIKRO, g["script"]], out=open(mikro_out, "wb")) != 0:
        die(f"{g['name']}: mikro run failed")
    diff_files(mikro_out, node_out, f"{g['name']}: twin diverged")
    print(g["ok"])

def curl_golden(g):
    build_bundle(g, None)
    rm([g["log"], f"build/{g['name']}-out.txt", f"build/{g['name']}.pid"])
    try:
        start_bg([MIKRO, g["server"]], g["log"], f"build/{g['name']}.pid",
                  env=g.get("mikro_env"))
        wait_ready(g["log"], g["ready"], 100, f"{g['name']}: mikro server never became ready (port {g['port']} busy?)")
        for req in g["requests"]:
            if run(curl_args(req["args"], f"http://127.0.0.1:{g['port']}{req['args'][1]}"),
                   out=open(req["out"], "wb")) != 0:
                cleanup(f"build/{g['name']}.pid", None)
                die(f"{g['name']}: no answer on {req['args'][1]}")
    finally:
        cleanup(f"build/{g['name']}.pid", None)
    combined = f"build/{g['name']}-out.txt"
    cat_to(g["combine"], combined)
    diff_files(combined, g["expect"], f"{g['name']}: transcript diverged")
    print(g["ok"])

def script_twin(g):
    rm([f"build/{g['name']}-node.txt", f"build/{g['name']}-mikro.txt"])
    run(["node", g["script"]], out=open(f"build/{g['name']}-node.txt", "wb"))
    if run([MIKRO, g["script"]], out=open(f"build/{g['name']}-mikro.txt", "wb")) != 0:
        die(f"{g['name']}: mikro run failed")
    diff_files(f"build/{g['name']}-mikro.txt", f"build/{g['name']}-node.txt",
               f"{g['name']}: twin diverged")
    print(g["ok"])

def self_diff(g):
    run([MIKRO, g["script"]], out=open(g["out"], "wb"))
    if run([MIKRO, g["script"]], env=g["soft_env"],
           out=open(g["soft_out"], "wb")) != 0:
        die(f"{g['name']}: portable run failed")
    diff_files(g["out"], g["soft_out"], f"{g['name']}: hardware vs portable diverged")
    print(g["ok"])

def shell_gate(g):
    r = subprocess.run(["sh", g["script"], MIKRO], cwd=ROOT)
    if r.returncode != 0:
        die(f"{g['name']}: failed")

def server_client_twin(g):
    rm([f"build/mikrotext-gate-smoke.mjs", f"build/mikrotext-gate-node.txt",
        f"build/mikrotext-gate-mikro.txt", f"build/mikrotext-gate.pid",
        f"build/mikrotext-gate-nsrv.log", f"build/mikrotext-gate-msrv.log"])
    smoke = Path(g["smoke"])
    smoke.write_text(g.get("pre", "") + Path(g["bundle"]).read_text())
    try:
        start_bg(["node", str(smoke)], "build/mikrotext-gate-nsrv.log", g["pidfile"])
        wait_ready("build/mikrotext-gate-nsrv.log", g["ready"], 200,
                   "mikrotext gate: node server never became ready (port 29513 busy?)")
        if run(["node", g["client"]], out=open("build/mikrotext-gate-node.txt", "wb")) != 0:
            die("mikrotext gate: node client failed")
        cleanup(g["pidfile"], "mikrotext-gate-smok[e].mjs")
        time.sleep(0.3)
        start_bg([MIKRO, str(smoke)], "build/mikrotext-gate-msrv.log", g["pidfile"])
        wait_ready("build/mikrotext-gate-msrv.log", g["ready"], 200,
                   "mikrotext gate: mikro server never became ready")
        if run([MIKRO, g["client"]], out=open("build/mikrotext-gate-mikro.txt", "wb")) != 0:
            die("mikrotext gate: mikro client failed")
    finally:
        cleanup(g["pidfile"], "mikrotext-gate-smok[e].mjs")
    diff_files("build/mikrotext-gate-mikro.txt", "build/mikrotext-gate-node.txt",
               "mikrotext gate: twin diverged")
    print(g["ok"])

def examples_gate(g):
    # the whole flow is sweep-wrapped: any failure mid-pass must not
    # leak a listening server (a stray fails the next run loudly —
    # it never rides silently)
    try:
        return _examples_gate(g)
    finally:
        subprocess.run(["pkill", "-9", "-f", "todo-notes.mj[s]"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def _examples_gate(g):
    webhook = Path("test/examples-gate/webhook-body.json")
    sig = subprocess.run(["node", "test/examples-gate/sign.mjs"], cwd=ROOT,
                         stdin=webhook.open("rb"), stdout=subprocess.PIPE).stdout.decode().strip()
    rm(list(Path("build").glob("examples-gate-*")))
    # clear the port first — a stray listener fails loudly
    # (never silently rides a previous gate's server)
    r = subprocess.run(["lsof", "-nP", "-tiTCP:4000", "-sTCP:LISTEN"],
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    for pid in r.stdout.decode().split():
        try:
            os.kill(int(pid), signal.SIGKILL)
        except (ValueError, ProcessLookupError):
            pass
    if run([MIKRO, "--check", "examples/todo-notes/todo-notes.mjs"]) != 0:
        die("examples gate: the committed bundle does not pass --check")
    base = "http://127.0.0.1:4000"
    for engine in ("node", "mikro"):
        cmd = (["node"] if engine == "node" else [MIKRO]) + ["examples/todo-notes/todo-notes.mjs"]
        for pass_no in (1, 2):
            env = {"PORT": "4000",
                   "TODO_NOTES_DATA": f"build/examples-gate-data-{engine}.json"}
            log = f"build/examples-gate-{engine}-server{pass_no}.log"
            clear_port(4000)
            start_bg(cmd, log, f"build/examples-gate.pid", env)
            wait_ready(log, "listening", 100,
                       f"examples gate: {engine} service never became ready (port 4000 busy?)")
            prefix = f"build/examples-gate-{engine}-r"
            reqs = [
                (["GET", "/health"], "01"),
                (["POST", "/todos", "-H", "Content-Type: application/json", "-d", "@test/examples-gate/note-body.json"], "02"),
                (["POST", "/todos", "-H", "Content-Type: application/json", "-d", "@test/examples-gate/todo-body.json"], "03"),
                (["GET", "/todos"], "04"),
                (["GET", "/todos/search?q=ship"], "05"),
                (["GET", "/todos/search?q=%5B"], "06"),
                (["POST", "/todos/1/done"], "07"),
                (["POST", "/todos/1/done"], "08"),
                (["POST", "/todos/999/done"], "09"),
                (["GET", "/todos/stats"], "10"),
                (["GET", "/export"], "11"),
                (["POST", "/webhook", "-H", "Content-Type: application/json", "-H", f"X-Signature: {sig}", "-d", "@test/examples-gate/webhook-body.json"], "12"),
                (["POST", "/webhook", "-H", "Content-Type: application/json", "-H", f"X-Signature: {sig}", "-d", "@test/examples-gate/webhook-body.json"], "13"),
                (["POST", "/webhook", "-H", "Content-Type: application/json", "-H", "X-Signature: sha256=deadbeef", "-d", "@test/examples-gate/webhook-body.json"], "14"),
                (["GET", "/nope"], "15"),
            ]
            if pass_no == 1:
                for args, tag in reqs:
                    if run(curl_args(args, base + args[1]),
                           out=open(f"{prefix}{tag}.txt", "wb")) != 0:
                        die(f"examples gate: curl failed on row {tag}")
                cleanup(f"build/examples-gate.pid", None)
                clear_port(4000)  # the server must be gone before server2 boots
            else:
                for args, tag in [(["GET", "/todos"], "16"),
                                  (["POST", "/webhook", "-H", "Content-Type: application/json",
                                    "-H", f"X-Signature: {sig}",
                                    "-d", "@test/examples-gate/webhook-body.json"], "17")]:
                    if run(curl_args(args, base + args[1]),
                           out=open(f"{prefix}{tag}.txt", "wb")) != 0:
                        die(f"examples gate: curl failed on row {tag}")
                cleanup(f"build/examples-gate.pid", None)
        # end passes
    for engine in ("node", "mikro"):
        combined = f"build/examples-gate-{engine}-combined.txt"
        combine = [f"build/examples-gate-{engine}-server1.log"]
        combine += [f"build/examples-gate-{engine}-r{n:02d}.txt" for n in range(1, 16)]
        combine += [f"build/examples-gate-{engine}-server2.log",
                    f"build/examples-gate-{engine}-r16.txt",
                    f"build/examples-gate-{engine}-r17.txt"]
        cat_to(combine, combined)
    diff_files("build/examples-gate-mikro-combined.txt", "test/examples-gate/expected.txt",
               "examples gate: mikro transcript diverged from the pin — if examples/todo-notes changed on purpose, re-pin expected.txt in the same commit and say why")
    for engine in ("node", "mikro"):
        subprocess.run(["grep", "-vE", "^(Date|Keep-Alive): ",
                        f"build/examples-gate-{engine}-combined.txt"],
                       stdout=open(f"build/examples-gate-{engine}-filtered.txt", "wb"), cwd=ROOT)
    diff_files("build/examples-gate-mikro-filtered.txt", "build/examples-gate-node-filtered.txt",
               "examples gate: node twin diverged (Date/Keep-Alive already filtered from both sides)")
    print(g["ok"])

EXECUTORS = {
    "bundle-twin": bundle_twin,
    "fixture-twin": fixture_twin,
    "sink-client-twin": sink_client_twin,
    "four-way": four_way,
    "ws-twin": ws_twin,
    "server-golden": server_golden,
    "plain-twin": plain_twin,
    "curl-golden": curl_golden,
    "script-twin": script_twin,
    "self-diff": self_diff,
    "shell-gate": shell_gate,
    "server-client-twin": server_client_twin,
    "curl-matrix": examples_gate,
}

def main():
    if len(sys.argv) < 2:
        die("usage: run-gates.py <gate-name> [path-to-mikro]")
    name = sys.argv[1]
    g = BY_NAME.get(name)
    if g is None:
        die(f"unknown gate {name!r} (test/gates.json has {len(GATES)} gates)")
    EXECUTORS[g["kind"]](g)

if __name__ == "__main__":
    main()
