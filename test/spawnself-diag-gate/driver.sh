#!/bin/sh
# spawnself-diagnostics-gate — every spawnSelf pre-exec failure names the
# step and errno under MOLNOS_DEBUG_CHILD=1, and the parent sees the
# step-specific exit code (125 for chdir here).
# The setpgid EPERM race (measured ~1/2000 on macOS) is not deterministic;
# this gate pins the diagnostic law on a deterministic failure face.
set -u
BIN="${1:-./build/mikro}"
OUT="${TMPDIR:-/tmp}/spawnself-diag-out.$$"; ERR="${TMPDIR:-/tmp}/spawnself-diag-err.$$"
trap 'rm -f "$OUT" "$ERR"' EXIT
MIKRO_ALLOW_REEXEC=1 MOLNOS_DEBUG_CHILD=1 "$BIN" test/spawnself-diag-gate/probe.mjs >"$OUT" 2>"$ERR"
pass=0; fails=0
if grep -qF "spawnSelf: chdir(" "$ERR" && grep -qF "errno 2" "$ERR"; then
  pass=$((pass + 1))
else
  fails=$((fails + 1))
  echo "spawnself-diag gate FAIL: missing diagnostic (child stderr would look like):"; cat "$ERR"
fi
if grep -qF '"exitCode":125' "$OUT"; then pass=$((pass + 1)); else fails=$((fails + 1)); echo "spawnself-diag gate FAIL: want 125 (chdir)"; cat "$OUT"; fi
echo "spawnself-diag gate: $pass passed, $fails failed"
[ "$fails" = 0 ] || exit 1
echo "spawnself-diag gate: ok"
