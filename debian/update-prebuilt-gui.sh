#!/bin/sh
# Regenerate debian/prebuilt/react from gui-react/ for the source package.
# Run on a machine (or CI job) with network and the npm toolchain whenever
# gui-react/ changes; the buildds and Launchpad build offline.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/gui-react"
npm ci --no-audit --no-fund
npm run build
rm -rf "$ROOT/debian/prebuilt/react"
mkdir -p "$ROOT/debian/prebuilt"
cp -a "$ROOT/gui-react/build" "$ROOT/debian/prebuilt/react"
echo "update-prebuilt-gui: updated debian/prebuilt/react"
