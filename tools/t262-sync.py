#!/usr/bin/env python3
"""t262-sync — vendor the in-slice subset of tc39/test262 into test/t262/.

test262 is BSD-licensed (Ecma International; see test/t262/LICENSE).
This tool copies the byte-exact subset mikro claims (the frozen
language profile's slice, as defined by t262-run.py's SLICE_FEATURES)
— both the language dirs and the built-ins dirs — plus the
harness files the subset includes, and records provenance in
test/t262/NOTICE and test/t262/MANIFEST.json (upstream commit + per-file
sha256). Re-running it re-derives the subset deterministically; it never
hand-edits — test/t262 is regenerated, not maintained.

Usage:
  python3 tools/t262-sync.py [--src /path/to/existing/test262-clone]
                              [--sha <upstream-commit>] [--check]

  --src   reuse an existing clone (offline vendoring). Default: clone
          github.com/tc39/test262 into a build/t262-upstream tmp dir at
          --sha (or the recorded SHA from test/t262/NOTICE).
  --sha   upstream commit to vendor. Default: the SHA recorded in
          test/t262/NOTICE (recorded at d1389871).
  --check verify the vendored tree against MANIFEST.json (no copies).

Exits 0 on success; 2 on any inconsistency (never partially vendored).
"""

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEST = ROOT / "test" / "t262"
NOTICE = DEST / "NOTICE"
MANIFEST = DEST / "MANIFEST.json"

sys.path.insert(0, str(ROOT / "tools"))


def die(msg):
    print(f"t262-sync: {msg}", file=sys.stderr)
    sys.exit(2)


def load_runner():
    spec = __import__("importlib.util", fromlist=["util"])
    sp = ROOT / "tools" / "t262-run.py"
    loader = spec.spec_from_file_location("t262_run", sp)
    mod = spec.module_from_spec(loader)
    mod.__name__ = "t262_run"
    loader.loader.exec_module(mod)
    return mod


def upstream_sha():
    if NOTICE.exists():
        m = re.search(r"upstream commit\s+([0-9a-f]{40})", NOTICE.read_text())
        if m:
            return m.group(1)
    if MANIFEST.exists():
        try:
            man = json.loads(MANIFEST.read_text())
            if re.fullmatch(r"[0-9a-f]{40}", man.get("upstream", "")):
                return man["upstream"]
        except Exception:
            pass
    return "d13898713a32f2078d86b3248e03c3dd5bd8fbcd"


def sha256_file(p):
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def select(tr, tree):
    paths = []
    for sub, dirs in (("language", tr.LANGUAGE_DIRS),
                      ("built-ins", tr.BUILTIN_DIRS)):
        for base in dirs:
            d = tree / "test" / sub / base
            if not d.exists():
                continue
            for p in d.glob("**/*.js"):
                fm = tr.frontmatter(p.read_text(encoding="utf-8", errors="replace"))
                if tr.tag_out_of_slice(tr.features(fm)):
                    continue
                if "module" in tr.flags(fm) or "noStrict" in tr.flags(fm):
                    continue
                paths.append(p)
    return sorted(paths)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src",
                    help="existing test262 clone (read-only); skips network")
    ap.add_argument("--sha", help="upstream commit to vendor")
    ap.add_argument("--check", action="store_true",
                    help="verify test/t262 against MANIFEST.json and exit")
    args = ap.parse_args()

    if args.check:
        if not MANIFEST.exists():
            die("no MANIFEST.json — not vendored yet")
        man = json.loads(MANIFEST.read_text())
        bad = []
        for rel, want in man["files"].items():
            p = DEST / rel
            if not p.exists() or sha256_file(p) != want:
                bad.append(rel)
        if bad:
            die(f"MANIFEST mismatch in {len(bad)} file(s): {bad[:5]}")
        print(f"t262-sync: ok — test/t262 matches MANIFEST ({len(man['files'])} files, upstream {man['upstream']})")
        return

    sha = args.sha or upstream_sha()
    if args.src:
        tree = Path(args.src).resolve()
    else:
        tree = ROOT / "build" / "t262-upstream"
        if tree.exists() and (tree / "harness").exists():
            print(f"t262-sync: reusing {tree}")
        else:
            shutil.rmtree(tree, ignore_errors=True)
            print(f"t262-sync: fetching test262 at {sha} (this can take a while) ...")
            tree.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(["git", "clone", "--no-checkout",
                            "--filter=blob:none",
                            "https://github.com/tc39/test262.git",
                            str(tree)], check=True)
            subprocess.run(["git", "-C", str(tree), "checkout", sha], check=True)
    if not (tree / "harness").is_dir() or not (tree / "test" / "language").is_dir():
        die(f"{tree} does not look like a test262 checkout")

    tr = load_runner()
    selected = select(tr, tree)
    print(f"t262-sync: {len(selected)} in-slice files (language + built-ins) from {tree}")

    harness_needed = {"sta.js", "assert.js", "doneprintHandle.js"}
    include_ok = re.compile(r"^[\w.\-]+$")
    for p in selected:
        fm = tr.frontmatter(p.read_text(encoding="utf-8", errors="replace"))
        for h in tr.includes(fm):
            h = h.strip().strip("[]").strip()
            if include_ok.match(h):
                harness_needed.add(h)

    # stage into a sibling temp dir, then swap atomically
    stage = DEST.with_name("t262.stage")
    shutil.rmtree(stage, ignore_errors=True)
    (stage / "language").mkdir(parents=True)
    (stage / "built-ins").mkdir()
    (stage / "harness").mkdir()

    files = {}
    for p in selected:
        rel = p.relative_to(tree / "test")
        out = stage / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(p, out)
        files[rel.as_posix()] = sha256_file(out)

    missing = [h for h in sorted(harness_needed) if not (tree / "harness" / h).exists()]
    # a bracketed include in the naive parser is not a real harness file —
    # keep the set accurate and report it rather than vendoring junk
    if missing:
        print(f"t262-sync: note — includes not found in upstream harness/ (parser artifact or genuinely absent): {missing}")
    for h in sorted(harness_needed):
        src = tree / "harness" / h
        if src.exists():
            shutil.copyfile(src, stage / "harness" / h)
            files[f"harness/{h}"] = sha256_file(stage / "harness" / h)

    shutil.copyfile(tree / "LICENSE", stage / "LICENSE")
    files["LICENSE"] = sha256_file(stage / "LICENSE")

    (stage / "NOTICE").write_text(
        "test262 — ECMAScript Test Suite\n"
        "Upstream: https://github.com/tc39/test262\n"
        f"upstream commit {sha}\n"
        "Vendored by tools/t262-sync.py — do not edit files under test/t262/\n"
        "by hand; re-run the tool (it re-derives the in-slice subset\n"
        "deterministically). License: see LICENSE (BSD, Ecma International;\n"
        "copyright retained by the test262 authors).\n")
    files["NOTICE"] = sha256_file(stage / "NOTICE")

    man = {"upstream": sha, "selection": "language + built-ins dirs; features ⊆ SLICE_FEATURES; flags ⊉ module/noStrict",
           "files": files}
    (stage / "MANIFEST.json").write_text(json.dumps(man, indent=1, sort_keys=False) + "\n")

    # the baselines are repo files, not tool output — preserve them
    # across the swap (a re-vendor must never drop the ratchet)
    preserved = {}
    for name in ("baseline.json", "baseline-builtins.json"):
        p = DEST / name
        if p.exists():
            preserved[name] = p.read_bytes()

    shutil.rmtree(DEST, ignore_errors=True)
    stage.rename(DEST)
    for name, data in preserved.items():
        (DEST / name).write_bytes(data)
    print(f"t262-sync: vendored {len(files)} files -> test/t262/ (upstream {sha})")


if __name__ == "__main__":
    main()
