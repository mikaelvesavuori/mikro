#!/bin/bash
set -euo pipefail

# release.sh vX.Y.Z — the molnos-core lane shape: one script, two phases.
#
#   ./release.sh vX.Y.Z              bundle (default) — build and stage all
#                                    three release objects on THIS machine,
#                                    immediately: fresh release/ staging,
#                                    exact R2 object names, versioned +
#                                    latest + gzip twins + per-lane sums.
#                                    No tagging, no pushing — runnable any
#                                    time, before or after a cut.
#   ./release.sh vX.Y.Z --cut       cut — the publish phase: ship-lane laws
#                                     (clean main, fresh tag, tag/header
#                                     agreement), the annotated tag, and the
#                                     push that fires release.yml. The tag push
#                                     runs release.yml; its gate waits for the
#                                     branch CI for the same sha and refuses to
#                                     publish unless it is green; the publish
#                                     jobs download the CI-built linux artifacts
#                                     from that branch run and push them to R2.
#   ./release.sh vX.Y.Z --macos      macos — build + publish the darwin arm64
#                                     lane from THIS machine: the tagged tree
#                                     in a temp worktree, make test on the
#                                     built binary, version check, strip, the
#                                     same R2 objects/keys/sums as the CI
#                                     macOS lane (jurisdiction=eu). The hosted
#                                     macos-15 fleet provisions ~one runner per
#                                     run and dequeues pending jobs at ~15 min;
#                                     release-macos starved at that wall in
#                                     v0.2.6 and v0.2.10. GitHub stays the linux
#                                     publisher (CI-vetted bytes); the darwin
#                                     lane is owned by a Mac or not at all.
#                                     Requires the tag to exist (cut first).
#   --verify / --no-verify           settle the --cut ship-lane prompt
#                                     (--verify runs `make verify`, ~8-10 min)
#
# the same relationship as molnos-core's release.yml, which runs the very
# release.sh the developer runs: bundle locally whenever you want the
# artifacts in hand; the tag push is only the publishing decision, never a
# wait-for-CI-before-you-have-anything gate.
#
# as make targets: `make release VER=vX.Y.Z` cuts; `make release-bundle
# VER=vX.Y.Z` bundles.
#
# the bundle's honest caveats (docs/release.md): the x86_64 ELF builds with
# zig (a smoke sibling — the shipped x86_64 comes from CI's apt musl-gcc);
# the linux ELFs stay unstripped (darwin strip cannot touch a foreign arch);
# they cannot boot on this host — container or on-target smoke only:
#   docker run --rm -v "$PWD:/repo:ro" alpine /repo/release/mikro_<ver>_<arch> /repo/test/hello.js

die() { echo "release: $*" >&2; exit 1; }

VERSION=""
MODE="bundle"
DO_VERIFY=""
for arg in "$@"; do
  case "$arg" in
    --cut) MODE="cut" ;;
    --bundle) MODE="bundle" ;;
    --macos) MODE="macos" ;;
    --verify) DO_VERIFY=1 ;;
    --no-verify) DO_VERIFY=0 ;;
    -*) die "unrecognized flag: $arg (usage: ./release.sh vX.Y.Z [--cut [--verify|--no-verify] | --macos])" ;;
    *) [ -z "$VERSION" ] || die "one version only: '$VERSION' and '$arg'"; VERSION="$arg" ;;
  esac
done
[ -n "$VERSION" ] || die "usage: ./release.sh vX.Y.Z [--cut [--verify|--no-verify] | --bundle | --macos]"

# tag format law: vX.Y.Z — the same shape release.yml triggers on
echo "$VERSION" | grep -qxE 'v[0-9]+\.[0-9]+\.[0-9]+' || die "$VERSION is not a vX.Y.Z tag"

BARE="${VERSION#v}"

# the version single-source: the tag and MIKRO_VERSION must agree in BOTH
# phases — the bundle names objects after it, the cut's CI lane enforces it
# against the binary (--version) again
HEADER_VERSION=$(sed -n 's/^#define MIKRO_VERSION "\(.*\)"$/\1/p' src/leaf/common.h)
[ -n "$HEADER_VERSION" ] || die "no MIKRO_VERSION define found in src/leaf/common.h"
[ "$HEADER_VERSION" = "$BARE" ] || die "version mismatch: $BARE vs MIKRO_VERSION \"$HEADER_VERSION\" in src/leaf/common.h — bump the header (its own reviewed commit), then retry"

if [ "$MODE" = "bundle" ]; then
  # fresh staging — the molnos lane: rm the old output, rebuild, stage
  rm -rf release
  make artifacts

  echo
  echo "release: bundled $VERSION locally — staged objects (exact R2 names):"
  ls -lh release
  echo
  echo "smoke locally (container):"
  echo "  docker run --rm -v \"\$PWD:/repo:ro\" alpine /repo/release/mikro_${BARE}_aarch64 /repo/test/hello.js"
  echo
  echo "publish when you're ready: ./release.sh $VERSION --cut"
  echo "(release.yml ships the linux artifacts once the branch CI for the tag's"
  echo " sha goes green — the release does not re-run CI; and the macOS lane"
  echo " ships via './release.sh $VERSION --macos' from a Mac)"
  exit 0
fi

# ——— the macos lane — build + publish the darwin artifact here ———
# The hosted macos-15 fleet provisions ~one runner per run on this
# private repo; jobs that never get a runner are dequeued at ~15 min,
# and the darwin release lane starved at that wall (v0.2.6, v0.2.10).
# GitHub stays the linux publisher (CI-vetted bytes); the macOS lane is
# owned by a Mac: the tagged tree in a temp worktree, the same bar the
# CI lane holds it to (make test on the built binary + version check),
# the same objects/keys/sums/jurisdiction as the CI macOS lane.
# Requires: the tag already cut (--cut runs before this).
if [ "$MODE" = "macos" ]; then
  # the bucket: the repo's CLOUDFLARE_R2_BUCKET_NAME variable (mikrosuite),
  # readable read-only via gh; override with R2_BUCKET=... when needed
  R2_BUCKET="${R2_BUCKET:-}"
  if [ -z "$R2_BUCKET" ] && command -v gh >/dev/null 2>&1; then
    R2_BUCKET="$(gh variable list 2>/dev/null | awk '$1=="CLOUDFLARE_R2_BUCKET_NAME" {print $2; exit}')"
  fi
  [ -n "$R2_BUCKET" ] || die "R2 bucket unknown — set R2_BUCKET to the bucket name (the repo variable CLOUDFLARE_R2_BUCKET_NAME)"
  # the tag must already exist — this publishes the macOS artifact for
  # an already-cut release; it never tags
  git rev-parse -q --verify "refs/tags/$VERSION" >/dev/null || die "tag $VERSION does not exist — cut the release first (./release.sh $VERSION --cut)"
  [ "$(git branch --show-current)" = "main" ] || die "not on main — the macos lane runs on main only"
  [ -z "$(git status --porcelain)" ] || die "working tree dirty — commit or stash first"
  git fetch origin main --quiet
  git merge-base --is-ancestor origin/main main || die "main is behind origin/main — pull first"
  git merge-base --is-ancestor "$VERSION" main || die "tag $VERSION is not an ancestor of main"
  # build the tagged tree — the shipped binary is the tagged bytes, not
  # whatever main happens to be
  TMPW="$(mktemp -d -t mikro-macos-XXXXXX)"
  trap 'git worktree remove --force "$TMPW" >/dev/null 2>&1; rm -rf "$TMPW"' EXIT
  echo "macos: building $VERSION from the tagged tree in $TMPW"
  git worktree add --detach "$TMPW" "$VERSION" >/dev/null
  ( cd "$TMPW" && make )
  ( cd "$TMPW" && ./build/mikro --version | tee /dev/stderr | grep -qx "mikro $BARE" )
  # the artifact gate: the whole corpus + all gates on the binary that
  # ships — the same bar the CI macOS lane holds it to
  ( cd "$TMPW" && make test )
  strip "$TMPW/build/mikro"
  # stage the exact R2 object names (mirrors the CI macOS lane)
  rm -rf release
  mkdir release
  cp "$TMPW/build/mikro" "release/mikro_${BARE}_macos_arm64"
  gzip -9 -k "release/mikro_${BARE}_macos_arm64"
  cp "release/mikro_${BARE}_macos_arm64"    "release/mikro_latest_macos_arm64"
  cp "release/mikro_${BARE}_macos_arm64.gz" "release/mikro_latest_macos_arm64.gz"
  ( cd release && shasum -a 256 mikro_*_macos_arm64 mikro_*_macos_arm64.gz > "mikro_${BARE}_macos_SHA256SUMS.txt" )
  ls -lh release
  echo
  echo "macos: uploading to r2 bucket '$R2_BUCKET' (jurisdiction=eu)"
  ( cd release && for f in *; do
      npx --yes wrangler@4.177.0 r2 object put "$R2_BUCKET/$f" --file="$f" --jurisdiction=eu --remote
    done )
  echo
  echo "macos: published the $VERSION darwin lane — mikro_${BARE}_macos_arm64 (+ latest twin, .gz twins, sums)"
  echo "        latest_macos is now the darwin build of the tagged tree"
  exit 0
fi

# ——— the cut ———

# the tag rides main
[ "$(git branch --show-current)" = "main" ] || die "not on main — the tag is cut on main only"
[ -z "$(git status --porcelain)" ] || die "working tree dirty — commit or stash first"
git fetch origin main --quiet
git merge-base --is-ancestor origin/main main || die "main is behind origin/main — pull first"

# the tag must be new
if git rev-parse -q --verify "refs/tags/$VERSION" >/dev/null 2>&1; then
  die "tag $VERSION already exists"
fi

# the ship lane (docs/release.md): cut only after green
if [ -z "$DO_VERIFY" ]; then
  printf "run 'make verify' first? (ship lane, ~8-10 min) [y/N] "
  read -r answer || answer=""
  case "$answer" in
    y|Y|yes|YES) DO_VERIFY=1 ;;
    *) DO_VERIFY=0 ;;
  esac
fi
[ "$DO_VERIFY" = "0" ] || make verify

# the tag: annotated, exactly as the docs law requires
git tag -a "$VERSION" -m "mikro $VERSION"

# push main first (it may carry the bump/notes commit), then push the
# tag — the tag push is what fires release.yml
git push origin main
git push origin "$VERSION"

echo
echo "release: tagged $VERSION and pushed"
echo
echo "watch (step 4): the Release action on the tag push — the full CI"
echo "pipeline runs on the tag (build, gates, fuzz, ASan, the two-window"
echo "census, both static musl linux arches), then the CI-built x86_64/"
echo "aarch64 binaries ship to the R2 bucket alongside the native arm64"
echo "macOS binary (the darwin lane, rebuilt on macos-15 behind the same"
echo "green gate)"
echo
echo "manual remainder (step 4): attach the stripped x86_64 artifact (the dwarf"
echo "twin stays in the CI artifact lane) and publish the notes — keep the"
echo "maturity statement: pre-release, not independently audited"
echo
echo "smoke (step 5):"
echo "  curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_macos_arm64 && chmod +x mikro   # arm64 mac"
echo "  curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_x86_64 && chmod +x mikro       # linux x86_64"
echo "  ./mikro examples/todo-notes/todo-notes.mjs"
echo "  make mikroserve-gate   # one package gate"
echo "  ./mikro --version      # must report: mikro $BARE"
echo "  .gz twins exist per arch and per latest (the compressed download path)"
echo "  verify with sha256sum --check against the published SHA256SUMS"
