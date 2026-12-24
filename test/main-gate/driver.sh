#!/bin/sh
# The main-gate — the CLI contract of the binary itself, pinned with
# inline goldens (no node twin exists for a runtime's own CLI; the
# law is the same pin-vs-golden the tla-forever exit-13 row uses).
# : main.c measured 24.17% covered — the thinnest file in the
# union (argument parsing, --check, --version, the open-failure face,
# the fatal diagnostic paths). Every case below is rc + stdout + stderr.
# bad-syntax.mjs is checked in with exactly `const x = ;\n` — the
# compile-error offset (10) is part of the golden.
#
# Usage: sh test/main-gate/driver.sh [path-to-mikro] (cwd = repo root)
set -u
BIN="${1:-./build/mikro}"
FIXTURE="test/main-gate/bad-syntax.mjs"
OUT=/tmp/main-gate-out.$$; ERR=/tmp/main-gate-err.$$
BOOM=/tmp/main-gate-boom.$$.mjs
fails=0
pass=0

check() { # <label> <expected-rc> <expected-stdout> <expected-stderr> <args...>
  label="$1"; e_rc="$2"; e_out="$3"; e_err="$4"; shift 4
  "$BIN" "$@" > "$OUT" 2> "$ERR"
  rc=$?
  out=$(cat "$OUT"); err=$(cat "$ERR")
  ok=1
  [ "$rc" = "$e_rc" ] || ok=0
  [ "$out" = "$e_out" ] || ok=0
  [ "$err" = "$e_err" ] || ok=0
  if [ "$ok" = 1 ]; then
    pass=$((pass + 1))
  else
    fails=$((fails + 1))
    echo "main gate FAIL: $label"
    echo "   rc=$rc (want $e_rc)"
    echo "   stdout='$out' (want '$e_out')"
    echo "   stderr='$err' (want '$e_err')"
  fi
}

check_pattern() { # <label> <expected-rc> <substr1> <substr2> <args...>
  label="$1"; e_rc="$2"; s1="$3"; s2="$4"; shift 4
  "$BIN" "$@" > "$OUT" 2> "$ERR"
  rc=$?
  ok=1
  [ "$rc" = "$e_rc" ] || ok=0
  grep -qF "$s1" "$OUT" || ok=0
  grep -qF "$s2" "$OUT" || ok=0
  if [ "$ok" = 1 ]; then
    pass=$((pass + 1))
  else
    fails=$((fails + 1))
    echo "main gate FAIL: $label"
    echo "   rc=$rc (want $e_rc)"; sed 's/^/   stdout: /' "$OUT" | head -5; sed 's/^/   stderr: /' "$ERR" | head -3
  fi
}

printf 'throw new Error("boom");\n' > "$BOOM"

check "--version"          0 "mikro 0.2.10" "" --version
check "no args is usage"   1 "" "usage: mikro [--check] [--version] <bundle.mjs> [args...]"
check "--check ok"         0 "test/hello.js: profile ok" "" --check test/hello.js
check "--check needs arg"  1 "" "usage: mikro [--check] [--version] <bundle.mjs> [args...]" --check
check "--check bad syntax" 1 "" "mikro: 10: expected an expression" --check "$FIXTURE"
check "run bad syntax"     1 "" "mikro: 10: expected an expression" "$FIXTURE"
check "nonexistent file"   1 "" "mikro: cannot open 'test/main-gate/no-such-file.mjs'" test/main-gate/no-such-file.mjs
check "unknown flag"       1 "" "mikro: cannot open '--definitely-not-a-flag'" --definitely-not-a-flag test/hello.js
check "uncaught throw"     1 "" "mikro: Error: boom" "$BOOM"
check_pattern "--dump hello.js" 0 "== program" "INVOKE" --dump test/hello.js
check "--dump of bad syntax" 1 "" "mikro: 10: expected an expression" --dump "$FIXTURE"

rm -f "$OUT" "$ERR" "$BOOM"

echo "main gate: $pass passed, $fails failed (cli faces)"
[ "$fails" = 0 ] || exit 1
echo "main gate: ok"
