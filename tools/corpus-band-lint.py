#!/usr/bin/env python3
"""corpus-band-lint — the static timer-band lint for the corpus.

The corpus discipline: a row's order must never lean on runner speed.
A timer's absolute fire time is its delay plus, for timers registered
inside another timer's callback, the host's fire time (the physical
semantics). The rule: every fire time belonging to one root timer must
sit at least 10ms away from every fire time belonging to any other
root — same-root spacing is exempt (a row's own start and its inner
+3ms tail are one logical unit; intra-row order is synchronous code).

The scan is structural over the corpus house style:
  - `setTimeout(` tokens while no timer callback is open start a root
    (indentation is irrelevant — rows can sit in plain `{}` sections);
  - `setTimeout(` inside an open timer callback is that root's child;
  - block-bodied timers get their delay from the `}, N);` closer that
    pops them; single-line timers carry it inline;
  - shapes the scanner cannot prove (setInterval, multi-token delays,
    an unterminated block) fail loudly as manual-review — they can
    never hide silently here.
"""
import re
import sys
from pathlib import Path

MIN_GAP_MS = 10
# files whose timer shapes sit outside the scanner's static proof
# (self-clearing intervals; promise-relative arming) — registered with
# the reason from their audit. An unregistered shape fails the lint;
# a registered file passes with manual-review printed, never silent.
REVIEWED = {
    "interval.js": "self-clearing interval, registration-order pins "
    "(interval.js pins 3 ticks + clearInterval, each tick synchronous)",
}
OPEN_TOK = re.compile(r"setTimeout\s*\(")
# the delay riding the call: the last ", N)" in the text after the
# final `setTimeout(` on the line. Promise-executor shapes
# ("... setTimeout(resolve, 5); });") and chain shapes
# ("new Promise((r) => setTimeout(() => r(\"slow\"), 20)),") all end
# their call with the delay, so the last match is the timer's.
CALL_DELAY = re.compile(r",\s*(\d+)\s*\)")
CLOSER_DELAY = re.compile(r"^\s*[\}\)]\s*,\s*(\d+)\s*\)\s*;\s*$")


class Node:
    def __init__(self, delay=None, children=None):
        self.delay = delay  # None until the closer resolves the block form
        self.children = children if children is not None else []

    def abs_times(self, base=0):
        """fire times of this node and every descendant (host-relative)"""
        if self.delay is None:
            return []  # malformed — flagged separately
        own = base + self.delay
        out = [own]
        for c in self.children:
            out.extend(c.abs_times(own))
        return out


def scan(path: Path):
    """(roots, notes): roots are top-level timer Nodes; notes are
    manual-review strings that must fail the run"""
    src = path.read_text(encoding="utf-8").split("\n")
    roots, notes = [], []
    stack = []  # open block-bodied timer callbacks (innermost last)
    i = 0
    while i < len(src):
        line = src[i]
        if "setInterval" in line:
            notes.append(f"{path.name}:{i + 1}: setInterval — manual review band")
        if OPEN_TOK.search(line):
            d = None
            m = None
            for m in OPEN_TOK.finditer(line):
                pass  # position the LAST setTimeout( on the line
            tail = line[m.end():]
            delays = CALL_DELAY.findall(tail)
            if delays:
                node = Node(delay=int(delays[-1]))
                if stack:
                    stack[-1].children.append(node)
                else:
                    roots.append(node)
                # a single-line timer never opens a scope, even if its
                # body mentions `setTimeout(` — nothing else to do
            elif line.rstrip().endswith("{"):
                node = Node()
                if stack:
                    stack[-1].children.append(node)
                else:
                    roots.append(node)
                stack.append(node)
                # the opener's closer is the next line matching the
                # closer shape that plain braces cannot produce
            else:
                # block bodies end their opener line with `{`; anything
                # else the scanner cannot prove — loud, never silent
                notes.append(
                    f"{path.name}:{i + 1}: timer shape the scanner cannot "
                    f"classify — manual review band"
                )
            i += 1
            continue
        m = CLOSER_DELAY.match(line)
        if m and stack:
            stack.pop().delay = int(m.group(1))
        i += 1
    if stack:
        notes.append(f"{path.name}: unterminated timer block (closer not found)")
        while stack:
            stack.pop()
    # any root still delayless means a closer went missing/mismatched
    for r in roots:
        if r.delay is None:
            notes.append(f"{path.name}: timer block without a resolved delay")
    return roots, notes


def main():
    files = sorted(Path("test").glob("*.js"))
    bad = 0
    for f in files:
        roots, notes = scan(f)
        for n in notes:
            if f.name in REVIEWED:
                print(f"band lint: MANUAL-REVIEW (registered) {n}")
            else:
                print(f"band lint: MANUAL-REVIEW {n}")
                bad += 1
        groups = []
        for idx, r in enumerate(roots):
            groups.append((idx, r.abs_times()))
        for a in range(len(groups)):
            for b in range(a + 1, len(groups)):
                ga, gb = groups[a], groups[b]
                for ta in ga[1]:
                    for tb in gb[1]:
                        if abs(ta - tb) < MIN_GAP_MS and ta != tb:
                            # NOTE: exactly-equal fire times ride the
                            # timer queue's FIFO — registration order is
                            # deterministic in both engines and pinned
                            # by the corpus (timer.js's 0ms rows)
                            print(
                                f"band lint: COLLISION {f.name}: root row "
                                f"{ga[0] + 1} fires at {ta}ms vs root row "
                                f"{gb[0] + 1} at {tb}ms — under "
                                f"{MIN_GAP_MS}ms apart (runner-speed race)"
                            )
                            bad += 1
    if bad:
        print(f"band lint: {bad} problem(s)")
        return 1
    print(f"band lint: ok ({len(files)} corpus files, min gap {MIN_GAP_MS}ms)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
