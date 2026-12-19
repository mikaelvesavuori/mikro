# Testing — the two lanes

Testing is split into a cheap **dev lane** (the per-edit loop) and an
expensive **ship lane** (CI and pre-push). The lanes exist so the inner
loop costs seconds, and the full bar still runs on every push.

## The dev lane — `make dev` (~9 seconds)

Run after **every edit**:

```bash
make dev
```

which is:

1. Build (if needed).
2. `./build/mikro --check` on every `test/*.js` — the profile check.
3. `tools/corpus-band-lint.py` — the static timer-band lint.
4. The corpus byte-diff — every `test/*.js` with a matching `test/*.expected` runs under mikro and diffs stdout **byte-for-byte** (a mikro crash after its final print fails loudly). The recipe lives in **`tools/corpus-diff.sh`** — the exact same script the alpine CI job runs against the musl binary, so the two can never drift.
5. `tools/corpus-pin.py --check` — the live oracle: every `.expected` is re-checked against Node 26 **right now**, not a frozen pin. CI runs this too (it is wired into `make test`).
6. `make md-lint` — markdownlint-cli2 over every repo-authored markdown file. Skips loudly until `npm install` has run once (the docs' exemption set lives in `.markdownlint-cli2.yaml`).

Never run `make test` / `make verify` per edit. They are ship-lane
costs, not edit-lane costs.

## The ship lane — `make verify` (~10 minutes)

Run when trying to ship (CI runs the same steps on every push as
separate steps in `.github/workflows/ci.yml`; CI does not run
`make verify` wholesale):

```bash
make verify # = trust (test + 1000-seed fuzz)
              # + claims-check + vendor-check
              # + t262 (both vendored windows, ratcheted)
              # + asan (the ASan/UBSan battery — corpus, all gates,
              # AND the 1000 fuzz seeds under the instrumented binary:
              # the plain-binary fuzz gate byte-diffs stdout, so an oob
              # read or UB that happens not to perturb output is
              # invisible to it; this pass turns that class into an abort)
              # + coverage (corpus + gates union, floor-gated, raising-only;
              # the floor lives in test/coverage-floor.json and carries a
              # per-file tier for the thinnest files — checked against the
              # same run, registered via tools/coverage.py --track)
              # + t262-sync --check
```

`verify` runs its steps as a serial sub-make: trust's gates and the
ASan phase bind fixed loopback ports, and coverage's instrumented
rebuild wipes `build/` — those steps cannot run concurrently. Everything
else in the tree stays parallel. Expect ~8–10 minutes, dominated by the
two t262 censuses — the census output is silent until each window
completes; that is the census, not a hang.

## What "conformant" means here

Mikro's conformance evidence comes from three places, in order of
practical value:

1. **The corpus** — `test/*.js` with byte-pinned `test/*.expected` transcripts, diffed in CI and re-checked live against Node 26 on every run. This is the law: what a bundle emits, mikro does byte-identically.
2. **The parity gates** — esbuild-bundled real code byte-diffed against Node 26 (the gate manifest, `test/gates.json`).
3. **test262, ratcheted** — the vendored slice at `test/t262/` (pinned copy of upstream, byte-verified by `tools/t262-sync.py --check`) runs two windows under the frozen ES2026 profile:

   ```sh
   make t262 # both windows against their committed baselines
   make t262-language # language window only
   ```

   Any failure not in `test/t262/baseline.json` or `test/t262/baseline-builtins.json`, and any lost PASS, breaks the build. The baselines are ratcheted only by an explicit `tools/t262-baseline.py --update`, never edited by hand. The boundary class is profile law, not a failure bucket — the reasons live one per family in the baselines.

Mikro's oracle is **Node behavior**, not test262: the frozen slice pins
what bundles emit, the loud-refusal family is the complement, and the
spec suite is the ratchet, not the referee.

## The corpus oracle (`tools/corpus-pin.py`)

For every `test/*.expected`:

- `--check` (default, CI-enforced): run the corpus twin under Node 26 byte-diff stdout; exit 1 with `file:line` on drift. Node must be v26.x — the oracle is version-pinned by design.
- `--update`: re-pin from Node. Never blanket-updates — every drift is reviewed and re-pinned deliberately.
- The **divergence registry** (`DIVERGENCES` in the tool) lists the loud, reasoned exceptions: `tla-forever.js` (exit code 13 on both engines), `math-sum-precise.js` (node run with `--js-sum-precise`), and a few documented mikro laws. Nothing else is exempt: a registry entry whose twin disappears fails the tool, and a byte-drift outside the registry fails `--check`.

## House guidance

- Per edit: `make dev`. Full stop.
- Trying to ship: `make verify`.
- **Build flavors and `build/`**: the dev, static (`make static` / dockerized musl), ASan and coverage builds all write into `build/` (asan into `build/asan/`, coverage via a full clean). A leftover foreign-flavor object set bricks the next plain build with `ld: unknown file type` errors — `make clean` before switching flavors (this bit the dev box once with musl x86-64 objects left by a docker run; the fix is one `make clean`, this note is so the error is recognizable).
- **The corpus byte-diff recipe is `tools/corpus-diff.sh`, one implementation**: `make corpus` and CI's alpine job both call it. Its `tla-forever.js` exit-13 exception mirrors `DIVERGENCES` in `tools/corpus-pin.py` — keep the two in sync.
- **The syscall-census pins**: `pinned-aarch64.txt` regenerates locally (native arm64 docker); the x86_64 twin can only be regenerated on real iron — Rosetta misdecodes x32 mode. The static-linux CI job diffs it, and on a mismatch uploads the regenerated pin as the **`census-pin-x86_64` artifact** of the failed run (and prints it in the log). Download it over `test/syscall-census/pinned-x86_64.txt` and commit — never hand-edit a pin; never expect a local regen on this machine. `tools/syscall-census.py` writes all scratch I/O (strace logs, the assembled mikroserve smoke bundle) to a mkdtemp dir (`$TMPDIR`, override with `MIKRO_CENSUS_SCRATCH`), never into `build/` — a static release build traced on Alpine must not dirty the checkout it runs from; keep it that way.
- **The coverage floor's `per_file` tier**: files listed there carry their own line-coverage floor against the same measured run (the aggregate hides a thin file — main.c sat at ~24% while the union read 77.9%). A tracked file below its floor, or missing from the report after a rename, breaks `make coverage`. Register/refresh with `tools/coverage.py --track <file>`; never hand-edit the numbers down.
- **Fuzz seed counts are a run-parameter, deliberate ones now**: the wired bar is 1000 (`make trust`, `make asan`, CI's ubuntu legs); CI's macos-15 build leg runs a 200-seed hot pass — macOS bills 10x on private repos, and the dev box's daily `make trust` owns the full darwin fuzz bar anyway (the same rationale the macos-15 fleet pin uses). `tools/claims-check.py` keeps seed counts out of the claim surface on purpose.
- A red `make t262` is a genuine regression — treat it as one. A red `make test` should be re-run once before you believe it. The weekly flake-hunt cron runs `make test` on ubuntu + macos; a red there is a flake alarm to investigate, never a merged red main.
- All gates are declared in **`test/gates.json`** and executed by **`tools/run-gates.py`**; the Makefile keeps one-line wrappers (`make x-gate` == `python3 tools/run-gates.py x-gate ./build/mikro`). Add or change a gate in the manifest, not inline in the Makefile. `claims-check`, `coverage` and the `.PHONY` list derive from it too.
- Gates bind fixed loopback ports; readiness is poll-based, never slept.
- Re-pinning an `.expected`: review the drift line by line; if mikro is wrong, fix mikro; if node is wrong by design or mikro deviates by documented law, add a `DIVERGENCES` entry with the reason — never blanket `--update`.

## Anchors

- `docs/deviations.md` — the deliberate divergences, mapped to source and pins.
- `docs/internals.md` — the engine's invariants.
- `docs/modules.md` — the module map.
- `docs/host-quirks.md` — field notes: what bites when code runs on mikro.
- `docs/spawn-self.md` — `process.spawnSelf` and its opt-in.
- `docs/package-conformance.md` — the cross-repo testing split and its playbook.
- `docs/release.md` — how a release is cut.
