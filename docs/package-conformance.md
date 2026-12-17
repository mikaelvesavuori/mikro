# Package conformance — how the testing split works and how to apply it in another repo

**Status:** standing playbook.
Reference this document from the next package that moves its critical
paths into its own repo — mikroserve is next. The pikodb repository is the reference implementation; read
`pikodb/tests/mikro/` alongside this document, not instead of it.

---

## 1. The split in one paragraph

mikro owns **runtime correctness and boot canaries**; the package owns
**its own correctness — under mikro as well as under node**. mikro's
`make test` must stay fully self-contained: fresh clone, no network,
no sibling checkouts, nothing to install — the corpus, the fuzzer, ASan,
and one boot canary per census entry ("the real bundle starts and answers,
byte-identically to node, or refuses loudly"). The package's own repo
owns the **critical paths**, via a framework-free twin suite that builds
the bundle from *current source*, runs it under node and mikro, and
byte-diffs the transcripts. Node is the oracle; mikro is the subject.
Neither side can do the other's job: mikro cannot see deep package
semantics (it would have to re-implement the package's own test suite
inside a runtime with no module resolution, no eval and no frameworks),
and a package cannot prove mikro green — it can only prove itself
runnable under mikro at every commit.

Why the split exists (three failure modes it removes):

1. **Direction of testing.** mikro's gates tested packages from mikro's side — the semantics were duplicated as smoke drivers, grew stale, and could never represent the package's real surface.
2. **Stale pins.** `bundle-gate` diffed mikro against a hand-maintained `expected.txt` without ever running node. A pin records what mikro printed once; it never re-asks node what it *should* print. Every package gate is a node twin now — except mikroserve's, still a pinned transcript; upgrading it is the first triage step, and no new static pin may ever land.
3. **Snapshot drift.** `vendor-check` pins bytes *inside the mikro repo*. It cannot prove the vendored bundle matches upstream (deliberately — no network, no siblings), so the snapshot can lag upstream forever while CI stays green. The package-side suite rebundles from current source at test time, which makes drift the package's problem, where it belongs.

## 2. What a boot canary is (mikro side)

A boot canary proves exactly this: mikro loads the vendored bundle,
boots the package's real code path, and produces byte-identical output
to node on a *minimal* driver. It catches engine regressions on covered
paths in `make test`, on any fresh clone, offline. It does not prove
the package works — that is the package-side suite's job, and the two
are complements, not substitutes.

Mechanics (see `Makefile`, `bundle-gate`):

```bash
sed '/^export {/,$d' test/vendor/pikodb.mjs > build/…smoke.mjs
cat test/bundle-gate/driver.js >> build/…smoke.mjs
rm -rf build/pikodb-gate-db
node build/…smoke.mjs > build/…-node.txt
rm -rf build/pikodb-gate-db
./build/mikro build/…smoke.mjs > build/…-mikro.txt
diff build/…-mikro.txt build/…-node.txt
```

Laws:

- **Parity, not pins.** The oracle is a live node run, never a saved transcript. If node's output changes legitimately, the twin goes red — that is the check working, not annoyance.
- **Fresh scratch dirs per engine run; one shared dir per engine only for the sequential cold-load chain** (verify/corrupt reuse the seeded dir and recreate the lock as they go). Concurrent sharing across engines is never allowed.
- **No package-semantics growth.** If a canary driver starts growing rows that mean "the package is correct", stop — that's what `tests/mikro/` in the package is for.

## 3. The package-side recipe

Everything below is what the pikodb pilot does. Deviations need a reason,
stated in the commit message and here.

### 3.1 Layout

```text
package-repo/
  tests/mikro/driver.mjs # the conformance driver (plain JS, no imports)
  tests/mikro/twin.mjs # the runner (plain node, ~60 lines)
```

`package.json`:

```json
"test:mikro": "node tests/mikro/twin.mjs"
```

### 3.2 The driver — mikro's frozen subset is the law

The driver is **appended to the stripped esbuild bundle** and executed
under both engines. It is plain JavaScript in mikro's profile, because
mikro will execute it:

- **No imports of its own.** Appended imports land mid-file and are a SyntaxError in both engines. Everything the driver touches must come from the bundle itself (its top-level bindings, e.g. `PikoDB`, `createServer`) or be constructed there. Node builtins the bundle needs (`node:fs`, …) are fine — esbuild externalizes them and the bundle keeps them at the top.
- **Determinism or it doesn't ship.** Every row prints exactly one line of deterministic JSON. Volatile fields are masked after `JSON.parse`: timestamps, version counters, ids, paths. `dictionaryHash` is kept — it is a sorted sha256, deterministic across engines, and it pins the hash path for real.
- **No timers for correctness rows.** Use absolute past `expirationTimestamp` instead of `setTimeout` races. The two-lane timer law makes timer-dependent transcripts flaky on principle.
- **Concurrency rows print counts, not orderings.** `Promise.all` of 50 writes → print `size: 54`, never "which write won".
- **Sweep before reads.** pikodb lazily GCs expired records on read; pin `cleanupAllExpired`'s counter *before* any `get`, or you print the already-collected value.
- **Cross-process proof of durability.** If the package keeps a process-level registry (pikodb's static `PikoDB.states`), an in-process "reopen" never touches disk — do not claim durability from it. Split the suite into phases via an env var (`PIKODB_PHASE`) and a path env var for the scratch DB; the runner orchestrates: `seed` (write fixtures) → `verify` (cold process reads them back) → `corrupt` (cold start must throw the quarantine error; the runner plants the garbage file). Print markers, never raw error texts — engine error strings diverge legitimately; pikodb's "Corrupt file moved to" is the stable substring.
- **The runner does the filesystem assertions the driver can't.** The driver can't `readdir` (no imports). Corruption fixtures are planted and verified by the runner, in node.
- **Full phase runs first** and covers everything in one process; `seed`/`verify`/`corrupt` share one scratch dir per engine; `full` gets its own. Never share across engines.

### 3.3 The runner — node orchestrates, mikro obeys

- Bundle with the census recipe: `esbuild src/index.ts --bundle --format=esm --platform=node --target=node24`. For zero-dependency packages no aliases; for aliased deps (mikrotext → mikroserve) mirror the vendored-alias trick.
- Strip the export tail by *searching* for `^export {` (or the `export default X;` form) — if it is not found, the pikodb build reshaped itself and the runner must fail loudly, not silently pass.
- Per phase and per engine: `rm -rf` the scratch dir (except the persistent seed/verify/corrupt chain), `spawnSync` the engine, capture stdout/stderr/status.
- Compare byte-for-byte; on mismatch print the first differing lines `node:` vs `mikro:` with line numbers, dump both transcripts to `build/…-{node,mikro}.txt`, exit 1. Green prints one summary line.
- Any phase where mikro exits non-zero but node exits zero is a divergence, full stop — even if the outputs look similar.

### 3.4 The wrapper

`npm run test:mikro` must work on a fresh clone with no arguments
(given the sibling mikro repo checked out at `../mikro`).
`MIKRO_BIN` overrides the binary path; missing binary = clear error, not
a stack trace.

### 3.5 CI — the loud skip

mikro is a private repo and the package's CI is a different repo; GitHub's
`GITHUB_TOKEN` cannot read across that boundary. The job:

```yaml
- id: preflight
  env: { MIKRO_TOKEN: ${{ secrets.MIKRO_TOKEN }} }
  run: |
    if [ -z "$MIKRO_TOKEN" ]; then echo "token=false" >> "$GITHUB_OUTPUT"; else echo "token=true" >> "$GITHUB_OUTPUT"; fi
- uses: actions/checkout@v5
  if: steps.preflight.outputs.token == 'true'
  with: { repository: mikaelvesavuori/mikro, token: ${{ secrets.MIKRO_TOKEN }}, path: mikro }
# … build mikro (make -C mikro), npm install, MIKRO_BIN=… npm run test:mikro
- if: steps.preflight.outputs.token != 'true'
  run: echo "::warning::MIKRO_TOKEN not set — mikro conformance twin skipped; run it locally"
```

(Secrets cannot be used in `if:` — decide in a step output.) Without the
secret the job skips **with a warning**, never green-by-omission; with
it, the full twin runs on every push/PR. Local runs remain the enforced
gate until the secret exists. The working implementation of this pattern
is `pikodb/.github/workflows/build.yml` (the `mikro` job) — copy it,
don't reinvent it.

### 3.6 Re-vendoring mikro's boot canary after upstream lands

When a package ships from its repo:

1. In the mikro repo: rebundle (`esbuild … --outfile test/vendor/<pkg>.mjs`), review the diff, `python3 tools/vendor-check.py --pin`, run `make bundle-gate`.
2. mikro's canary is a smoke by design; the package's suite is the evidence. Never "fix" mikro's gate by porting the package's scenes into it.
3. The package's own conformance must pass in the package repo before re-vendoring; the canary exists to catch engine regressions, not new package semantics.

## 4. Pikodb behaviors the conformance driver must respect

- **Asyncgen `yield*` is out of profile** (loud refusal; deviations §29). pikodb's `PikoTable` async iterator is reshaped to `for await … yield` — behavior-identical, engine-agnostic. The out-of-profile cut is not touched. Rule: **the package adapts, the profile does not loosen**.
- **A cold start without dictionaries registered quarantines a valid table file** ("Corrupt file moved to …" is pikodb's path for a dictionary-mismatch load failure). Not a mikro issue; the conformance driver registers dictionaries at boot, as pikodb intends.
- **In-process reopen never cold-loads** (pikodb's static `PikoDB.states` registry). The seed/verify phase is the disk proof.
- **Lazy GC ordering matters** for ttl rows — sweep counts are meaningless if a read already collected.

## 5. Applying it to another package — checklist

Pick the critical paths from the package's own suite, not from its
README. If the package's vitest/spec suite covers it, the conformance
driver probably should (in miniature); if it doesn't, the package's
suite has a gap — fix that first or explicitly waive. For each:

1. Read the package's `src/index.ts`; list imports — every one must be a mikro-implemented builtin or a bundled dependency. Unknowns → deviations/profile, stop and measure first — the census is demand-driven.
2. Name the fresh-disk or cold-load requirements (fs-backed state? a server? a singleton registry?) and design the phase split (`full` / `seed` / `verify` / `corrupt`-analogue).
3. Write the driver rows; mask every volatile field; sweep before reads; counts not orderings; no `Date.now` assertions.
4. Handler-style packages (servers, clients): copy the mikrotext/ mikroserve dual-boot pattern — each engine boots the bundle, a node client drives identical requests, byte-diff transcripts.
5. Land `twin.mjs`, `package.json` script, CI job with the loud skip, README section, CHANGELOG entry.
6. Keep mikro's boot canary green; re-vendor the snapshot in the same change; update the package's entry to point at the package suite ("critical paths live in `<pkg>`'s `test:mikro`").
7. Run both engines until byte-identical. If mikro fails: (a) out-of-profile refusal → minimal package adaptation, commit message says so; (b) engine bug → fix it, or record an out-of-profile deviation in `docs/deviations.md`, and only then re-run; (c) package bug found on node too → package issue, not a workaround in the driver.
8. Triage order (claim-risk): mikroserve → mikrotext/mikroauth driver extensions → the plain census twins → ecosystem-bundle rows (last or never — no meaningful repo to host the suite).

## 6. Anti-patterns

- A static `expected.txt` for a package gate. Parity or nothing.
- Growing mikro's canary into package validation.
- Porting the package's framework (vitest & co.) into the driver.
- Sharing a scratch dir between engines for mutable state.
- Printing timestamps/paths/ids without masking.
- Weakening mikro's frozen profile so a package passes. The profile is fixed; out-of-profile cuts are not negotiated package-by-package.
- Treating the canary's green as "the package works" — it means "mikro boots the bundle as of this commit".

## 7. Maintenance law

When upstream package code moves: ship the package release, then
re-vendor + `vendor-check --pin` in mikro in the same change, and re-run
both suites. When either goes red: the red side owns the investigation —
package transcript diverged on both engines → package regression; only
mikro red → engine regression (a out-of-profile deviation in `docs/deviations.md`
or a fix); both red in the same direction → legitimate semantic change,
re-diff with cause stated.

## 8. References

- `README.md` (The profile) — the exclusion list of record (the out-of-profile cuts),
  `docs/deviations.md` — the divergences mapped to source and pins.
- `mikrojs/Makefile` (`bundle-gate`, and `mikrotext-gate` for the
  dual-boot server pattern); `mikrojs/test/vendor/README.md` (vendor law);
  `mikrojs/tools/vendor-check.py` (bytes-in-this-repo pinning).
- The split of jobs: packages own critical-path conformance; mikro
  keeps boot canaries.
- `pikodb/tests/mikro/` — driver and runner in place;
  `pikodb/package.json` (`test:mikro`); `pikodb/README.md` ("Mikro
  compatibility"); `pikodb/CHANGELOG.md` (Unreleased).
- `mikroconf/tests/mikro/` — the second implementation, from the same
  recipe but runner-seeded fixtures (plain-JSON seeds; a stated deviation,
  see its `twin.mjs` header) plus the coverage census layer: the rows are
  c8-measured against `src/*.ts` and floor-gated in
  `mikroconf/tests/mikro/coverage-floor.json`, raising-only — every
  branch reachable through the public API is exercised, the unreachables
  are named in the runner; `mikroconf/README.md` ("Mikro compatibility").
- `docs/testing.md` — mikro's internal two-lane contract (the same
  split philosophy, inside one repo).
