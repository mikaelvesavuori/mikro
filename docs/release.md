# Release process

Versioning: pre-1.0 — breaking changes allowed, always named in the release notes.
There is no `CHANGELOG.md`; each release gets notes on GitHub. Tags are annotated
`vX.Y.Z` on `main`, cut only after the full ship lane goes green.

## Cutting a release

1. **Ship lane green**: `make verify` across the board on `main` (serialized; ~8–10 min — the two test262 censuses dominate). `verify` also runs the ASan battery over the corpus and all 37 gates, and the coverage floor.
2. **Bump + notes**: set `MIKRO_VERSION` in `src/leaf/common.h`; write the release notes (what changed, what's known-broken). Commit `"release vX.Y.Z"`.
3. **Bundle (any time, before or after the cut)**: `./release.sh vX.Y.Z` (or `make release-bundle VER=vX.Y.Z`) — the molnos-core lane shape: one script that builds and stages all three release objects on the dev box, immediately. Fresh `release/` staging under the exact R2 object names (versioned + latest + gzip twins + per-lane sums). No tag, no push — this is the artifacts-in-hand lane, runnable whenever you want them. Honest caveats: the x86_64 ELF builds with zig (a smoke twin — the shipped x86_64 comes from apt musl-gcc), the linux ELFs stay unstripped, and they cannot boot on the darwin host — container or on-target only (`docker run --rm -v "$PWD:/repo:ro" alpine /repo/release/mikro_<ver>_<arch> /repo/test/hello.js`). The bundle is never the publish path.
4. **Tag**: `./release.sh vX.Y.Z --cut` (or `make release VER=vX.Y.Z`). It enforces the lane's laws — tag/header version agreement, annotated tag, clean main, fresh tag — prompts for the ship lane (`--verify`/`--no-verify` settle it), then pushes `main` and the tag. The tag push fires `release.yml`. Nothing publishes until the branch CI for the tagged commit goes green (see step 5).
5. **Binaries (linux, via GitHub)**: the tag push runs `release.yml`, whose `gate` job waits for the branch CI run for the same sha (polling the workflow API; the tag changes no bytes, so the branch pipe is the gate — the release does not re-run the whole pipeline). The publish jobs wait on it (`needs: gate`): nothing ships if the pipe is red or never ran for this sha. The linux `release` job downloads exactly the CI-built `mikro-x86_64/aarch64-linux-musl` artifacts (no recompile — the bytes that ship are the bytes CI just vetted: stripped by the lane, `make test` / qemu smoke there, `--version` re-checked against the tag here) and pushes to the Cloudflare R2 bucket behind `releases.mikrosuite.com`. The parallel `release-macos` job rebuilds the native arm64 macOS binary on macos-15 behind the same gate (CI uploads no darwin binary; a stripped Mach-O — Apple allows no full-static, so the static claim stays scoped to Linux). **The hosted darwin lane is a coin flip**: this private repo provisions ~one macOS runner per run, and jobs that never get one are dequeued at ~15 minutes — it starved at that wall in v0.2.6 and v0.2.10. Keep it as the fallback; treat the local lane as the real one (step 6). Linux lane keys: `mikro_X.Y.Z_<arch>`, `mikro_latest_<arch>`, their `.gz` twins (the compressed download path), and `mikro_X.Y.Z_SHA256SUMS.txt`. macOS lane keys: `mikro_X.Y.Z_macos_arm64`, `mikro_latest_macos_arm64`, their `.gz` twins, and `mikro_X.Y.Z_macos_SHA256SUMS.txt` (one sums file per lane). The tag workflow creates the GitHub release page if none exists (the `gh-release-page` job, behind the linux lane: attached x86_64 asset, placeholder body) — 'latest release' therefore tracks shipped tags automatically, which the molnos CLI reads to advertise mikro upgrades. The remaining manual step is the curated notes (`gh release edit vX.Y.Z`); they must keep the maturity statement: pre-release, not independently audited.
6. **macOS lane (from a Mac, canonical)**: `./release.sh vX.Y.Z --macos` — the darwin arm64 binary is built and published from this machine, not the hosted fleet. It refuses unless the tag exists, main is clean and in sync with origin, and the tag is an ancestor of main; builds the **tagged tree** in a temp worktree; requires `make test` on the built binary and `--version` agreement with the tag; strips; stages the same R2 object names as the CI lane (versioned + latest + `.gz` twins + `mikro_X.Y.Z_macos_SHA256SUMS.txt`); uploads with `wrangler r2 object put --jurisdiction=eu` (authenticated via `npx wrangler@4.177.0 login`; the bucket name is read from the repo's `CLOUDFLARE_R2_BUCKET_NAME` variable — override with `R2_BUCKET=...`). The bytes are locally built and locally gated — which is the point: the CI darwin bytes exist only when the fleet grants a runner, and v0.2.9 and v0.2.10 are the proof it does not reliably. If the CI rerun already published this version's macOS lane, do not re-run the local lane — whoever ships first wins and the object stays single-writer.
7. **Smoke**: run `examples/todo-notes` against the released binary — `curl -sSL -o mikro.gz https://releases.mikrosuite.com/mikro_latest_macos_arm64.gz && gunzip mikro.gz` (or the raw object, `mikro_latest_x86_64` on Linux, with no gunzip step), `chmod +x mikro`, then `./mikro examples/todo-notes/todo-notes.mjs`; run one package gate (`make mikroserve-gate`); run `mikro --version`.

## Verifying a release

Releases are pre-audit engineering, not signed gospel — but every byte
that lands on `releases.mikrosuite.com` is checkable end to end:

1. **Checksums** (both lanes, always): each lane publishes
   `mikro_<v>_SHA256SUMS.txt` (linux, sha256sum format:
   `mikro_<v>_<arch>`, its `.gz` twin, and the same names for the
   `latest` shortcuts) and `mikro_<v>_macos_SHA256SUMS.txt` (macOS).
   Download the sums file for your lane and

   ```sh
   # Linux
   sha256sum -c --ignore-missing mikro_<v>_SHA256SUMS.txt
   # macOS
   shasum -a 256 -c --ignore-missing mikro_<v>_macos_SHA256SUMS.txt
   ```

   — `--ignore-missing` is required: the files name the whole lane, you
   have one or two of them. If the sums do not match, do not run the
   binary; report it.

2. **Build provenance** (CI-built linux artifacts; the macCI job's
   artifacts, and the canonical macOS lane on macos-15, both attest):
   the x86_64 and aarch64 `musl` artifacts are attested at build time
   with `actions/attest-build-provenance` — the attestation binds the
   exact bytes (plus the debug twin and `SHA256SUMS.txt`) to the
   workflow, the commit and the build steps. Verify with:

   ```sh
   gh attestation verify mikro_<v>_x86_64 --repo mikaelvesavuori/mikro
   ```

   For a private repository the attestations live in the repo's
   attestation store (not the public Sigstore log), so the check needs
   `gh` authenticated against this repo. The locally built macOS lane
   (`./release.sh vX.Y.Z --macos`, step 6) is attested by the
   `release-macos` GitHub lane only when that job actually runs — a
   purely local publish carries no attestation; verify it against
   `mikro_<v>_macos_SHA256SUMS.txt` instead.

3. **GitHub release**: the `gh-release-page` job attaches the CI-built
   x86_64 binary to the tag page and records the CI run it came from.
   Compare its attestation against the run reported there (`gh run view`
   on the run id from the job log) if you want to rule out a swapped
   asset.

None of this makes the binary trustworthy in the audit sense — it makes
it *unambiguous*: the bytes are the bytes that passed CI, and any
substitution is detectable. The maturity statement stays: pre-release,
not independently audited.

## What a release is not

- Not an audit. The conformance evidence (gates, census, ASan) is engineering discipline, not assurance. The README and SECURITY.md carry that statement; do not let it drift out.
- Not LTS. No backport policy before 1.0.

## Known-fail delists (between releases)

Known-fail delists from `tools/t262-baseline.py --update` are their own commit, after review — never folded into a release commit. Boundary/profile changes need an explicit decision.
