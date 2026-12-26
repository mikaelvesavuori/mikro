---
title: Testing your app on Mikro
description: Keep your unit tests. Add a small lane that runs your bundle under mikro and Node and diffs the results — and how to verify that lane covers your source.
---

You already have unit tests. They run under Node and define what
"correct" means for your package. The question this page answers is
whether your bundle behaves correctly under Mikro as well.

Do not port the test suite. Add a small lane that exercises the critical
behavior under both engines. The rest of this page describes that lane.

## What stays, what gets added

| Lane | You keep it | What it shows |
|---|---|---|
| Your vitest/unit suite | unchanged, Node only | What "correct" means for your package |
| The mikro lane (this guide) | new, small | Mikro executes the same critical behaviors identically |
| Mikro's corpus, fuzzer, in-slice test262 | upstream (the runtime repo) | The engine itself, beyond anything a package can reach |

The unit suite is not rewritten. Node stays the reference, Mikro is the
implementation under test, and the bundle is what both engines execute.

## Why the alternatives don't work

- **Run the unit suite under mikro.** The suite needs its test
  framework, and the framework depends on APIs mikro does not provide by
  design — module resolution, worker threads, matchers built on `vm`,
  and so on. The suite verifies the framework, not mikro.
- **Capture a snapshot and diff against it.** A snapshot records what
  mikro printed once. It does not re-check Node's answer, so a wrong
  pin is invisible once committed.
- **Assume it works because the README says parity.** Mikro's claim is
  byte parity on its covered surface. A package's claim needs the same
  kind of evidence, produced per release.

## The lane, concretely

Three files in your repo, plus your existing unit suite. Two open-source
packages use this pattern (see [pikodb](https://github.com/mikaelvesavuori/pikodb)
and [mikroconf](https://github.com/mikaelvesavuori/mikroconf)):

```text
tests/mikro/twin.mjs    the runner — rebuilds your bundle with esbuild,
                        strips the export tail, appends the driver,
                        runs both engines, byte-diffs the transcripts
tests/mikro/driver.mjs  the plain-JS driver — runs under both engines,
                        prints exactly one deterministic JSON line per row
build/                  scratch space, gitignored, not edited by hand
```

Run:

```sh
npm run test:mikro
```

`MIKRO_BIN` points at the binary (default: `../mikro/build/mikro` next to
your checkout; CI sets it explicitly). When Mikro isn't available, the
wrapper stops with one clear line instead of a stack trace.

What the runner does:

1. bundles your entry with esbuild, using the same flags as the runtime
   repo's package gates
   (`esbuild --bundle --format=esm --platform=node --target=node24`),
2. fails if the export tail it relies on is missing from the bundle,
3. appends `driver.mjs` and executes the result under Node (the
   reference) and under Mikro, byte-comparing stdout and exit codes,
4. prints the first differing lines when they don't match — pointing at
   the row, not at a wall of logs.

**Servers** do the same with one twist: each engine boots the bundle as
a subprocess on a fixed private loopback port, a client drives an
identical request matrix against both, volatile response headers
(`Date`, `Keep-Alive`) are filtered identically on both sides, and a
second run after a restart confirms durable state survived the process.
This is what the runtime repo's
[examples gate](https://github.com/mikaelvesavuori/mikro/blob/main/test/examples-gate)
does, and it fits the same shape as your own service.

## Driver requirements

The driver must be deterministic:

- **One row, one line.** `console.log('row:', json(value))` where
  `json = JSON.stringify`. Nothing else may print.
- **Mask everything volatile** after parsing — timestamps, versions,
  ids, paths. The transcripts compare byte-for-byte; any drift breaks
  them.
- **No timers in correctness rows.** Use absolute past-expiry timestamps
  and lazy cleanup — sweep *before* the read, or the read collects the
  expired records first and the counter reports zero.
- **Counts, not orderings.** Fifty parallel writes report a size, never
  a winner.
- **Sort before you print** any key set.
- **An error row prints a verdict, not engine text.** `threw: true`, and
  the substring of the application-level message you consider stable;
  engine error strings differ between engines legitimately.
- **An in-process reopen proves nothing.** If your package keeps state
  in process memory, only a cold process against the seeded file proves
  anything about disk. The seed/verify phase covers that; the runner
  plants the fixtures (plain bytes) itself, identically for both engines.
- **The driver is plain JS in Mikro's frozen profile.** No imports of
  its own — appended imports land mid-file, which is a syntax error in
  both engines. Everything it touches comes from the bundle itself.

## Choosing the scenes

Do not port the suite row by row. Read it for the behaviors it protects
and express those as driver rows:

- The round-trips (write → read),
- The precedence and failure rules (what wins, what survives, what is
  refused),
- The invalid inputs (a corrupt config file, a missing file, boundary
  values),
- The restart (write, stop, boot cold, read again).

Ten to fifteen behavior classes is usually right. If your package
serializes its own on-disk format, the seed/corrupt fixture lives with
the runner (it plants the byte-level garbage identically in both scratch
dirs); the driver only *reads* it, cold, per engine.

## Measuring reach, not assuming it

Handwritten rows can miss branches, and a missed branch passes without
any sign. To find out what the driver executes:

```sh
npm run test:mikro -- --coverage
```

Mikro runs the same bundled smoke file as Node, so Node's line and
branch coverage of those runs maps back to your `src/` (esbuild
sourcemaps plus c8) and shows which lines and branches were executed.
Pin the measured result in a `coverage-floor.json` next to the driver;
raising-only, refreshed only after you regenerate it deliberately by
adding rows — never edited down to make a red test green.

Mikroconf, one of the reference implementations, started at 94% of
branches reached. The measured run found five paths the original rows
did not exercise; after adding rows for them, branch coverage of the
public API is 100%.

## Triage

- **Both engines fail the same rows.** A regression in your package. Fix
  it, and fix the test that should have caught it.
- **Mikro fails with a profile error naming a line.** Your code uses
  something mikro excludes by design. Adapt the package; the profile
  does not loosen to suit its users.
- **Mikro only, wrong output, a crash, or a different exit code.** An
  engine bug. Write it up with the row that reproduces it.

A green gate means every behavior class you listed runs identically under
both engines, and the coverage run shows no reachable path in your source
went unexercised. It does not say anything about paths a package cannot
trigger. Those are the responsibility of the runtime's corpus and fuzzer,
not of your suite.

## Reference implementations and further reading

- [pikodb](https://github.com/mikaelvesavuori/pikodb) — the twin as
  shipped (`tests/mikro/`), group-commit writes, CAS, TTL, compaction;
  CI runs it on every push.
- [mikroconf](https://github.com/mikaelvesavuori/mikroconf) — same
  recipe plus the coverage measurement; see its README, "Mikro
  compatibility".
- [What mikro supports](../reference/supported/) — the language and
  builtin surface mikro provides.
- [Mikro vs Node](../reference/comparison/) — when to choose which.
- The runtime repo's [verification lanes](https://github.com/mikaelvesavuori/mikro/blob/main/docs/testing.md) —
  how mikro itself is tested, and how these responsibilities are split
  between repos.
