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
#                                     push that fires release.yml. The full
#                                     CI pipeline runs on the tag first
#                                     (ci.yml as a reusable workflow) and
#                                     the publish jobs wait on it; the
#                                     CI-built binaries ship to the R2
#                                     bucket unchanged.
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
    --verify) DO_VERIFY=1 ;;
    --no-verify) DO_VERIFY=0 ;;
    -*) die "unrecognized flag: $arg (usage: ./release.sh vX.Y.Z [--cut [--verify|--no-verify]])" ;;
    *) [ -z "$VERSION" ] || die "one version only: '$VERSION' and '$arg'"; VERSION="$arg" ;;
  esac
done
[ -n "$VERSION" ] || die "usage: ./release.sh vX.Y.Z [--cut [--verify|--no-verify]]"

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
  echo "(release.yml re-runs the full CI pipeline on the tag, then ships the"
  echo " CI-built binaries to the R2 bucket — the local bundle is proof and"
  echo " smoke, never the publisher)"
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
