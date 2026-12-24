# Release process

Versioning: pre-1.0 — breaking changes allowed, always named in the release notes.
There is no `CHANGELOG.md`; each release gets notes on GitHub. Tags are annotated
`vX.Y.Z` on `main`, cut only after the full ship lane goes green.

## Cutting a release

1. **Ship lane green**: `make verify` across the board on `main` (serialized; ~8–10 min — the two test262 censuses dominate). `verify` also runs the ASan battery over the corpus and all 28 gates, and the coverage floor.
2. **Bump + notes**: set `MIKRO_VERSION` in `src/leaf/common.h`; write the release notes (what changed, what's known-broken). Commit `"release vX.Y.Z"`.
3. **Bundle (any time, before or after the cut)**: `./release.sh vX.Y.Z` (or `make release-bundle VER=vX.Y.Z`) — the molnos-core lane shape: one script that builds and stages all three release objects on the dev box, immediately. Fresh `release/` staging under the exact R2 object names (versioned + latest + gzip twins + per-lane sums). No tag, no push — this is the artifacts-in-hand lane, runnable whenever you want them. Honest caveats: the x86_64 ELF builds with zig (a smoke twin — the shipped x86_64 comes from apt musl-gcc), the linux ELFs stay unstripped, and they cannot boot on the darwin host — container or on-target only (`docker run --rm -v "$PWD:/repo:ro" alpine /repo/release/mikro_<ver>_<arch> /repo/test/hello.js`). The bundle is never the publish path.
4. **Tag**: `./release.sh vX.Y.Z --cut` (or `make release VER=vX.Y.Z`). It enforces the lane's laws — tag/header version agreement, annotated tag, clean main, fresh tag — prompts for the ship lane (`--verify`/`--no-verify` settle it), then pushes `main` and the tag. The tag push fires `release.yml`. Nothing publishes until the branch CI for the tagged commit goes green (see step 5).
5. **Binaries**: the tag push runs `release.yml`, whose `gate` job waits for the branch CI run for the same sha (polling the workflow API; the tag changes no bytes, so the branch pipe is the gate — the release does not re-run the whole pipeline). The publish jobs wait on it (`needs: gate`): nothing ships if the pipe is red or never ran for this sha. The linux `release` job downloads exactly the CI-built `mikro-x86_64/aarch64-linux-musl` artifacts (no recompile — the bytes that ship are the bytes CI just vetted: stripped by the lane, `make test` / qemu smoke there, `--version` re-checked against the tag here) and pushes to the Cloudflare R2 bucket behind `releases.mikrosuite.com`. The parallel `release-macos` job rebuilds the native arm64 macOS binary on macos-15 behind the same gate (CI uploads no darwin binary; a stripped Mach-O — Apple allows no full-static, so the static claim stays scoped to Linux). Linux lane keys: `mikro_X.Y.Z_<arch>`, `mikro_latest_<arch>`, their `.gz` twins (the compressed download path), and `mikro_X.Y.Z_SHA256SUMS.txt`. macOS lane keys: `mikro_X.Y.Z_macos_arm64`, `mikro_latest_macos_arm64`, their `.gz` twins, and `mikro_X.Y.Z_macos_SHA256SUMS.txt` (one sums file per lane — the jobs run parallel and the keys stay disjoint). CI's `static-linux` job still publishes the x86_64 artifact (stripped + dwarf twin) for the manual GitHub release; attach it and publish the notes. The release notes must keep the maturity statement: pre-release, not independently audited.
6. **Smoke**: run `examples/todo-notes` against the released binary — `curl -sSL -o mikro.gz https://releases.mikrosuite.com/mikro_latest_macos_arm64.gz && gunzip mikro.gz` (or the raw object, `mikro_latest_x86_64` on Linux, with no gunzip step), `chmod +x mikro`, then `./mikro examples/todo-notes/todo-notes.mjs`; run one package gate (`make mikroserve-gate`); run `mikro --version`.

## What a release is not

- Not an audit. The conformance evidence (gates, census, ASan) is engineering discipline, not assurance. The README and SECURITY.md carry that statement; do not let it drift out.
- Not LTS. No backport policy before 1.0.

## Known-fail delists (between releases)

Known-fail delists from `tools/t262-baseline.py --update` are their own commit, after review — never folded into a release commit. Boundary/profile changes need an explicit decision.
