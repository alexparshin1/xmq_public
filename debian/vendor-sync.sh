#!/bin/sh
# Vendor SPTK into vendor/sptk/. Run at release-tarball time, not on every local build:
# the copy is frozen at release time and travels with the .orig.tar.xz.
#
# The copy is made from git, not from the worktree - a worktree on the release tag can carry
# local edits, and a frozen vendored copy is only meaningful if it is exactly the release.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SPTK_VERSION=$(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' VERSION.SPTK.txt)
[ -n "$SPTK_VERSION" ] || { echo "vendor-sync: VERSION.SPTK.txt is empty" >&2; exit 1; }
SPTK_REPO="${SPTK_REPO:-$HOME/workspace/sptk5}"

[ -d "$SPTK_REPO/.git" ] || { echo "vendor-sync: $SPTK_REPO is not a SPTK repository" >&2; exit 1; }

# git archive reads the ref, so a worktree on another commit changes nothing about what
# gets copied - but the ref must exist. Prefer the release tag; older pins were branch names.
SPTK_REF="refs/tags/$SPTK_VERSION"
git -C "$SPTK_REPO" rev-parse --verify --quiet "$SPTK_REF^{commit}" >/dev/null || {
  SPTK_REF="refs/heads/$SPTK_VERSION"
  git -C "$SPTK_REPO" rev-parse --verify --quiet "$SPTK_REF^{commit}" >/dev/null || {
    echo "vendor-sync: SPTK tag or branch $SPTK_VERSION not found in $SPTK_REPO" >&2
    exit 1
  }
}

rm -rf vendor/sptk
mkdir -p vendor/sptk
git -C "$SPTK_REPO" archive "$SPTK_REF" code | tar -x -C vendor/sptk --strip-components=1

# Drop editor backup files from the pinned tag: dh_clean deletes *.orig files from
# the build tree, which makes dpkg-source report a deleted file that is not in the
# patch series. The backup is not part of the release.
find vendor/sptk -type f -name '*.orig' -delete

# Verify: the vendored copy carries exactly the pinned SPTK version.
VENDOR_VERSION=$(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' vendor/sptk/VERSION.txt)
[ "$VENDOR_VERSION" = "$SPTK_VERSION" ] || {
  echo "vendor-sync: vendored copy is SPTK $VENDOR_VERSION, pinned $SPTK_VERSION" >&2
  exit 1
}

echo "vendor-sync: vendored SPTK $VENDOR_VERSION into $ROOT/vendor/sptk"
