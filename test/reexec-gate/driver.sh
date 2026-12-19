#!/bin/sh
# The reexec-gate — process.spawnSelf, the MIKRO_ALLOW_REEXEC opt-in and
# the re-exec-under-limits battery. Goldens are platform-normalized
# (rusage numbers never appear); what is pinned is semantics:
# exit codes, signal, timedOut, env passing, the refusal face.
# The opt-in itself is the contract under test: no env var, no spawn —
# ever, loudly.
#
# Usage: sh test/reexec-gate/driver.sh [path-to-mikro] (cwd = repo root)
set -u
BIN="${1:-./build/mikro}"
OUTDIR="${TMPDIR:-/tmp}/reexec-gate-out.$$"
WRITTEN="$OUTDIR/written.txt"
OUT="$OUTDIR/stdout"; ERR="$OUTDIR/stderr"
mkdir -p "$OUTDIR"
trap 'rm -rf "$OUTDIR"' EXIT
fails=0
pass=0

# 1) refusal — without the opt-in the call must refuse loudly
env -u MIKRO_ALLOW_REEXEC "$BIN" test/reexec-gate/refusal.mjs > "$OUT" 2> "$ERR"
rc=$?
if [ "$rc" = 1 ] && grep -qF "ERR_MICRO_UNSUPPORTED" "$ERR" && grep -qF "MIKRO_ALLOW_REEXEC=1" "$ERR"; then
  pass=$((pass + 1))
else
  fails=$((fails + 1))
  echo "reexec gate FAIL: refusal face (rc=$rc)"; sed 's/^/   /' "$ERR" | head -3
fi

# 2) the battery — with the opt-in
MIKRO_ALLOW_REEXEC=1 MOLNOS_GATE_OUT="$WRITTEN" "$BIN" test/reexec-gate/parent.mjs > "$OUT" 2> "$ERR"
rc=$?
if [ "$rc" = 0 ]; then pass=$((pass + 1)); else
  fails=$((fails + 1)); echo "reexec gate FAIL: battery rc=$rc"; sed 's/^/   /' "$OUT" "$ERR" | head -5
fi
grep -qF "ok: 0 null false number boolean" "$OUT" && pass=$((pass + 1)) || { fails=$((fails + 1)); echo "reexec gate FAIL: ok line"; cat "$OUT"; }
grep -qF "fail: 3 null false" "$OUT"            && pass=$((pass + 1)) || { fails=$((fails + 1)); echo "reexec gate FAIL: fail line"; cat "$OUT"; }
grep -qF "loop: null 9 true" "$OUT"             && pass=$((pass + 1)) || { fails=$((fails + 1)); echo "reexec gate FAIL: wall-clock kill (want signal 9, timedOut)"; cat "$OUT"; }
grep -qF "writer: done" "$OUT"                  && pass=$((pass + 1)) || { fails=$((fails + 1)); echo "reexec gate FAIL: writer spawn"; cat "$OUT"; }
if [ -f "$WRITTEN" ] && grep -qF "probe=writer home=undefined" "$WRITTEN"; then
  pass=$((pass + 1))
else
  fails=$((fails + 1)); echo "reexec gate FAIL: env passing (want 'probe=writer home=undefined')"; cat "$WRITTEN" 2>/dev/null
fi

echo "reexec gate: $pass passed, $fails failed"
[ "$fails" = 0 ] || exit 1
echo "reexec gate: ok"
