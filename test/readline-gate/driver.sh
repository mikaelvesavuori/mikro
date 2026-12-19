#!/bin/sh
# The readline gate — process.stdin + node:readline line mode.
# Every fixture runs under node and mikro with the same piped stdin bytes and
# the outputs are byte-diffed (the twin law): the line/question/promises/
# for-await/history faces, the \r\n and lone-\r terminators, the multi-byte
# UTF-8 split law, the EOF unterminated tail line (delivered to 'line'
# listeners and the iterator, never to a pending question), and the
# double-close idempotency pin.
# Mikro-only pins (no node twin exists for a mikro refusal):
#   - foreign input objects refuse with ERR_MIKRO_UNSUPPORTED (mikro has
#     no node streams; input must be process.stdin)
# The pipe IS the test rig: node does not stream regular-file stdin
# through readline either, and a regular-file input would dodge the pipe
# path wholesale.
#
# Usage: sh test/readline-gate/driver.sh [path-to-mikro] (cwd = repo root)
set -u
BIN="${1:-./build/mikro}"
OUTDIR="${TMPDIR:-/tmp}/readline-gate-out.$$"
mkdir -p "$OUTDIR"
trap 'rm -rf "$OUTDIR"' EXIT
printf 'A\nB\n'               > "$OUTDIR/in-ab.txt"
printf 'answer42\n'           > "$OUTDIR/in-answer.txt"
printf 'a\nb\n'               > "$OUTDIR/in-ab2.txt"
printf 'no-newline-line'      > "$OUTDIR/in-tail.txt"
printf 'A\r\nB\rC\nD\r'        > "$OUTDIR/in-crlf.txt"
printf 'one\ntwo\nthree\n'    > "$OUTDIR/in-hist.txt"
printf 'ABC\n'                > "$OUTDIR/in-abc.txt"
printf 'h\303\251llo w\303\266rld \342\202\254\n' > "$OUTDIR/in-utf8.txt"
MICRO_OUT="$OUTDIR/mikro.txt"; NODE_OUT="$OUTDIR/node.txt"
fails=0
pass=0

twin() { # <fixture> <input-file>
  timeout 5 "$BIN" "test/readline-gate/$1.mjs" < "$2" > "$MICRO_OUT" 2>&1
  nrc=$?
  timeout 5 node "test/readline-gate/$1.mjs" < "$2" > "$NODE_OUT" 2>&1
  norc=$?
  if [ "$nrc" = "$norc" ] && cmp -s "$MICRO_OUT" "$NODE_OUT"; then
    pass=$((pass + 1))
  else
    fails=$((fails + 1))
    echo "readline gate FAIL: $1 (mikro rc=$nrc vs node rc=$norc)"
    echo "--- mikro:"; sed 's/^/    /' "$MICRO_OUT" | head -8
    echo "--- node:";  sed 's/^/    /' "$NODE_OUT"  | head -8
  fi
}

twin line-events "$OUTDIR/in-ab.txt"
twin question    "$OUTDIR/in-answer.txt"
twin question-no-cb "$OUTDIR/in-answer.txt"
twin promises    "$OUTDIR/in-answer.txt"
twin async-iter  "$OUTDIR/in-ab2.txt"
twin no-newline  "$OUTDIR/in-tail.txt"
twin crlf        "$OUTDIR/in-crlf.txt"
twin history     "$OUTDIR/in-hist.txt"
twin stdin-data  "$OUTDIR/in-abc.txt"
twin emit-close  "$OUTDIR/in-ab.txt"
twin utf8        "$OUTDIR/in-utf8.txt"

# mikro-only: the foreign-input refusal (input must be process.stdin)
timeout 5 "$BIN" test/readline-gate/foreign-input.mjs > "$MICRO_OUT" 2>&1
if grep -qF "ERR_MIKRO_UNSUPPORTED" "$MICRO_OUT" && grep -qF "process.stdin" "$MICRO_OUT"; then
  pass=$((pass + 1))
else
  fails=$((fails + 1))
  echo "readline gate FAIL: foreign-input refusal"
  sed 's/^/    /' "$MICRO_OUT" | head -5
fi

echo "readline gate: $pass passed, $fails failed"
[ "$fails" = 0 ] || exit 1
echo "readline gate: ok"
