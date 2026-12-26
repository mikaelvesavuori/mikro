#!/bin/sh
# corpus-diff — the corpus byte-diff, the single shared recipe.
#
# Every test/*.expected runs its test/*.js twin under the mikro binary
# and stdout is diffed byte-for-byte; mikro exits 0 everywhere except
# the dual-oracle tla-forever.js (exit 13 on both engines —
# tools/corpus-pin.py's DIVERGENCES registry owns the reason; keep the
# exception below in sync with it).
#
# One implementation, three callers: `make corpus` / `make dev` /
# `make test` (the Makefile target), CI's alpine-runtime job (the musl
# binary inside the container), and anything else that needs "run the
# corpus under THIS binary" — the loop previously lived inline in both
# the Makefile and ci.yml, so a registry change could drift past one
# copy silently.
#
# POSIX sh, no bashisms (busybox must run it); absolute stdout parity
# with the old Makefile recipe ("name: ok" per file, crash/fail lines
# on divergence).
#
# Usage: sh tools/corpus-diff.sh [path-to-mikro] [jobs]
#        (cwd = repo root; defaults: ./build/mikro, all cores,
#        serial fallback when xargs -P is absent)

set -u

if [ "${1:-}" = "--one" ]; then
  # one file, invoked by the xargs fan-out below: --one <bin> <expected>
  BIN="$2"
  e="$3"
  j="${e%.expected}.js"
  tmp=$(mktemp "${TMPDIR:-/tmp}/corpus.XXXXXXXX") || exit 1
  err="$tmp.err"
  "$BIN" "$j" >"$tmp" 2>"$err"
  rc=$?
  case "$j" in */tla-forever.js) exp=13;; *) exp=0;; esac
  if [ "$rc" -ne "$exp" ]; then
    echo "corpus crash ($rc, expected $exp): $j"
    cat "$err"
    rm -f "$tmp" "$err"
    exit 1
  fi
  if diff "$tmp" "$e" >/dev/null 2>&1; then
    echo "$(basename "$e" .expected): ok"
    rm -f "$tmp" "$err"
    exit 0
  fi
  echo "corpus fail: $j"
  diff "$tmp" "$e" | head -12
  rm -f "$tmp" "$err"
  exit 1
fi

BIN="${1:-./build/mikro}"
JOBS="${2:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}"
fails=0

[ -d test ] || { echo "corpus-diff: run from the repo root (test/ not found)" >&2; exit 2; }
[ -x "$BIN" ] || [ -f "$BIN" ] || { echo "corpus-diff: no binary at $BIN" >&2; exit 2; }
[ -n "$(ls test/*.expected 2>/dev/null)" ] || { echo "corpus-diff: no test/*.expected found" >&2; exit 2; }

# parallel when possible: each corpus file is an independent process, and
# the serial run costs ~10x on the dev box — but a busybox/one-core box
# (the alpine container's fallback) must still work, hence the probe
if [ "$JOBS" -gt 1 ] 2>/dev/null && command -v xargs >/dev/null 2>&1; then
  # busybox xargs has -P (verified 1.37) but a stripped or exotic box
  # may not — a failed probe falls back to the serial loop, never a
  # skipped corpus
  echo x | xargs -P1 -n1 true >/dev/null 2>&1 || JOBS=1
fi

if [ "$JOBS" -gt 1 ] 2>/dev/null; then
  # xargs propagates any child failure as its own nonzero exit
  # (GNU 123, busybox 1) — and the print comes from the failing
  # child itself, loud and byte-identical either way.
  # (SC2011 deliberately not silenced: corpus filenames are code
  # identifiers — a name with whitespace breaks a dozen Makefile
  # recipes long before it reaches this pipe)
  ls test/*.expected | xargs -P"$JOBS" -n1 sh "$0" --one "$BIN"
  exit $?
fi

for e in test/*.expected; do
  sh "$0" --one "$BIN" "$e" || fails=1
done
[ "$fails" -eq 0 ] || { echo "corpus-diff: FAILED"; exit 1; }
exit 0
