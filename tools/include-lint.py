#!/usr/bin/env python3
"""include-lint — the src/ layering law, enforced.

The filesystem IS the law; this lint is its checkable form. One
directory per tier, derived — never hand-tabulated:

  src/          the composition roots (main.c, host.c, modules.c) —
                may include anything; they wire the tiers together
  src/leaf/     the plateau headers every tier may include
                (common.h, value.h, gc.h, host.h, codec.h) — the
                value representation, the GC face, the registry
                declarations, the codec face
  src/engine/   interpreter core (lex, compile, dump, vm, vm-async,
                gc, regex, object + the obj-* strata) — may include
                leaf, engine and the engine-private headers only.
                The private surface is named by the -internal.h
                suffix (object-internal.h, vm-internal.h,
                compile-internal.h): strata shared state and VM
                implementation types. No other tier — not runtime, not
                io, not leaf — may include one; "never public" is
                enforced here.
  src/runtime/  (modules.h-free strata: url, events, codec, cbrt) —
                may include leaf + engine + runtime headers
  src/io/       the poller, net, fetch, dns, ws, eventsource,
                httpsmap, conn, timer — may include leaf + engine +
                runtime + io + crypto headers (io may depend on
                crypto — e.g. the WebSocket accept digest needs SHA-1
                — but crypto depends on nothing, so the dag stays
                acyclic)
  src/crypto/   hashes only — common.h and crypto headers, nothing else

A new file classifies itself by where it lives; an unclassifiable
path fails loudly (never silent). Any quoted-include edge that
violates its tier's arrow fails — with one explicit escape:
KNOWN_VIOLATIONS, an enumerated list of today's real dependencies.
Each entry names why the edge is needed; an allowlist entry whose
include disappears is a stale entry — the lint fails on that so the
list can never rot.

Usage: tools/include-lint.py          (cwd = repo root; exit 0 = clean)
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"

PRIVATE_SUFFIX = "-internal.h"


def scan_tree():
    """Files by tier. Header basenames must be unique across the tree —
    flat includes (the -I path) make a duplicate an ambiguity."""
    tiers = {}          # tier name -> set of files (relative to src/)
    by_basename = {}    # header basename -> rel path
    for path in sorted(SRC.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(SRC)
        if len(rel.parts) == 1:
            tier = "root"
        else:
            tier = rel.parts[0]
        if tier not in ("root", "leaf", "engine", "runtime", "io", "crypto"):
            raise SystemExit(f"include-lint: unclassed src/{rel.as_posix()} — "
                            "a new top-level tier is a design event; the "
                            "loud, never-silent path")
        if path.suffix == ".h" or path.name.endswith(PRIVATE_SUFFIX):
            if path.name in by_basename:
                raise SystemExit(
                    f"include-lint: duplicate header name {path.name} "
                    f"({by_basename[path.name]} and {rel.as_posix()}) — flat "
                    "includes cannot carry two files with one basename")
            by_basename[path.name] = rel.as_posix()
        tiers.setdefault(tier, set()).add(rel.as_posix())
    return tiers, by_basename


def header_tier(decl, header, basename_map):
    """The tier of an included header, derived from where the file
    actually lives. Engine-private headers are their own tier."""
    rel = basename_map.get(header)
    if rel is None:
        raise SystemExit(f"include-lint: unknown header {decl} — no header "
                         "named that under src/ (is the include a typo? "
                         "the loud, never-silent path)")
    if len(rel.split("/")) == 1:
        return "root"  # a header at src/ top: include-lint never allows
    if rel.startswith("leaf/"):
        return "leaf"
    if rel.startswith("engine/"):
        return "engine-private" if header.endswith(PRIVATE_SUFFIX) else "engine"
    if rel.startswith("runtime/"):
        return "runtime"
    if rel.startswith("io/"):
        return "io"
    if rel.startswith("crypto/"):
        return "crypto"
    raise SystemExit(f"include-lint: header {decl} at {rel} — unclassed")


ARROWS = {
    "root": None,  # everything
    "leaf": {"leaf", "engine"},
    "engine": {"leaf", "engine", "engine-private"},
    "runtime": {"leaf", "engine", "runtime"},
    "io": {"leaf", "engine", "runtime", "io", "crypto"},
    "crypto": {"crypto"},
}


def allowed(tier, htier):
    if tier == "root":
        return True
    if htier in ARROWS[tier]:
        return True
    return False


# today's real dependencies — an entry here is a review event, not a
# routine subtraction; a stale entry (the include is gone) fails the
# lint. The empty allowlist is the steady state — every cross-tier edge
# must be justified individually.
KNOWN_VIOLATIONS = {}


def main():
    tiers, by_basename = scan_tree()
    violations, stale = [], []
    include_re = re.compile(r'^\s*#include\s*"([^"]+\.h)"')
    for path in sorted(SRC.glob("**/*.c")) + sorted(SRC.glob("**/*.h")):
        tier = "root" if len(path.relative_to(SRC).parts) == 1 \
            else path.relative_to(SRC).parts[0]
        rel = path.relative_to(ROOT).as_posix()
        for i, line in enumerate(path.read_text().split("\n"), 1):
            m = include_re.match(line)
            if not m:
                continue
            header = m.group(1)
            if header == "common.h":
                continue  # the leaf floor: includable by every tier
            htier = header_tier(f'"{header}" (from {rel})', header, by_basename)
            if allowed(tier, htier):
                continue
            if (rel, header) in KNOWN_VIOLATIONS:
                continue
            violations.append(f"{rel}:{i}: tier '{tier}' may not include "
                              f"'{header}' (a '{htier}' header)")
    for (rel, header) in KNOWN_VIOLATIONS:
        p = ROOT / rel
        if not p.exists():
            stale.append(f"{rel}: file missing")
            continue
        found = any(include_re.match(l) and include_re.match(l).group(1) == header
                    for l in p.read_text().split("\n"))
        if not found:
            stale.append(f"{rel}: {header} — allowlisted but no longer "
                         "included (stale; remove)")
    if stale:
        for s in stale:
            print(f"include-lint: STALE allowlist entry: {s}")
    if violations:
        for v in violations:
            print(f"include-lint: {v}")
        return 1
    if stale:
        return 1
    counts = ", ".join(f"{t}={len(f)}" for t, f in sorted(tiers.items()) if f)
    print(f"include-lint: ok — layering law holds, no exceptions ({counts})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
