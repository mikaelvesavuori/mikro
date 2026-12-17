#!/bin/bash
set -euo pipefail

# usage: ./release.sh vX.Y.Z [--verify|--no-verify]
#   --verify    run `make verify` (the ship lane, ~8-10 min), no prompt
#   --no-verify skip the ship lane, no prompt
# the same works as: make release VER=vX.Y.Z

die() { echo "release: $*" >&2; exit 1; }

VERSION=""
DO_VERIFY=""
for arg in "$@"; do
  case "$arg" in
    --verify) DO_VERIFY=1 ;;
    --no-verify) DO_VERIFY=0 ;;
    -*) die "unrecognized flag: $arg (usage: ./release.sh vX.Y.Z [--verify|--no-verify])" ;;
    *) [ -z "$VERSION" ] || die "one version only: '$VERSION' and '$arg'"; VERSION="$arg" ;;
  esac
done
[ -n "$VERSION" ] || die "usage: ./release.sh vX.Y.Z [--verify|--no-verify]"

# tag format law: vX.Y.Z — the same shape release.yml triggers on
echo "$VERSION" | grep -qxE 'v[0-9]+\.[0-9]+\.[0-9]+' || die "$VERSION is not a vX.Y.Z tag"

BARE="${VERSION#v}"

# the tag rides main
[ "$(git branch --show-current)" = "main" ] || die "not on main — the tag is cut on main only"
[ -z "$(git status --porcelain)" ] || die "working tree dirty — commit or stash first"
git fetch origin main --quiet
git merge-base --is-ancestor origin/main main || die "main is behind origin/main — pull first"

# the tag must be new
if git rev-parse -q --verify "refs/tags/$VERSION" >/dev/null 2>&1; then
  die "tag $VERSION already exists"
fi

# the version single-source: tag and MIKRO_VERSION must agree —
# this is the pre-tag twin of release.yml's binary --version check
HEADER_VERSION=$(sed -n 's/^#define MIKRO_VERSION "\(.*\)"$/\1/p' src/leaf/common.h)
[ -n "$HEADER_VERSION" ] || die "no MIKRO_VERSION define found in src/leaf/common.h"
[ "$HEADER_VERSION" = "$BARE" ] || die "version mismatch: tag $BARE vs MIKRO_VERSION \"$HEADER_VERSION\" in src/leaf/common.h — bump the header (its own reviewed commit), then retry"

# the ship lane (docs/release.md step 1): cut only after green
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

echo "release: tagged $VERSION and pushed"
echo
echo "watch (step 4): the Release action on the tag push — both static musl"
echo "linux arches (x86_64/aarch64) plus the native arm64 macOS binary"
echo "(the darwin lane), each built, smoked, and shipped to the R2 bucket"
echo "behind releases.mikrosuite.com"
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
