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

# The pinned jsoncons header still carries the pre-2004 Unicode notice, which is not
# DFSG-free; replace that comment block with the current Unicode License V3 text in
# the vendored copy, so the orig tarball itself carries the DFSG-free notice.
python3 - "$ROOT/vendor/sptk/jsoncons/include/jsoncons/utility/unicode_traits.hpp" <<'PY'
import re, sys
path = sys.argv[1]
text = open(path, encoding="utf-8").read()
new = '''/*
 * Includes code derived from Unicode, Inc decomposition code in ConvertUTF.h and ConvertUTF.c
 * http://www.unicode.org/
 *
 * The Unicode material in this file is redistributed under the Unicode License V3:
 *
 * UNICODE LICENSE V3
 *
 * COPYRIGHT AND PERMISSION NOTICE
 *
 * Copyright (c) 1991-2026 Unicode, Inc.
 *
 * NOTICE TO USER: Carefully read the following legal agreement. BY
 * DOWNLOADING, INSTALLING, COPYING OR OTHERWISE USING DATA FILES, AND/OR
 * SOFTWARE, YOU UNEQUIVOCALLY ACCEPT, AND AGREE TO BE BOUND BY, ALL OF THE
 * TERMS AND CONDITIONS OF THIS AGREEMENT. IF YOU DO NOT AGREE, DO NOT
 * DOWNLOAD, INSTALL, COPY, DISTRIBUTE OR USE THE DATA FILES OR SOFTWARE.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of data files and any associated documentation (the "Data Files") or
 * software and any associated documentation (the "Software") to deal in the
 * Data Files or Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, and/or sell
 * copies of the Data Files or Software, and to permit persons to whom the
 * Data Files or Software are furnished to do so, provided that either (a)
 * this copyright and permission notice appear with all copies of the Data
 * Files or Software, or (b) this copyright and permission notice appear in
 * associated Documentation.
 *
 * THE DATA FILES AND SOFTWARE ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
 * KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
 * THIRD PARTY RIGHTS.
 *
 * IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS INCLUDED IN THIS NOTICE
 * BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT OR CONSEQUENTIAL DAMAGES,
 * OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
 * WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
 * ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THE DATA
 * FILES OR SOFTWARE.
 *
 * Except as contained in this notice, the name of a copyright holder shall
 * not be used in advertising or otherwise to promote the sale, use or other
 * dealings in these Data Files or Software without prior written
 * authorization of the copyright holder.
 */'''
text, count = re.subn(r'/\*\n \* Includes code derived from Unicode.*?\*/', lambda m: new, text, count=1, flags=re.S)
if count != 1:
    sys.exit("vendor-sync: cannot locate the Unicode notice in " + path)
open(path, "w", encoding="utf-8").write(text)
PY

# Verify: the vendored copy carries exactly the pinned SPTK version.
VENDOR_VERSION=$(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' vendor/sptk/VERSION.txt)
[ "$VENDOR_VERSION" = "$SPTK_VERSION" ] || {
  echo "vendor-sync: vendored copy is SPTK $VENDOR_VERSION, pinned $SPTK_VERSION" >&2
  exit 1
}

echo "vendor-sync: vendored SPTK $VENDOR_VERSION into $ROOT/vendor/sptk"
