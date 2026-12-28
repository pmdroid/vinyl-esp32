#!/usr/bin/env bash
# Bump the firmware version in CMakeLists.txt (project(vinyl_bridge VERSION "X.Y.Z")).
# Usage: scripts/bump-version.sh 2.1.2
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT/apps/firmware"
NEW="${1:-}"
[[ "$NEW" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "usage: $0 X.Y.Z" >&2; exit 1; }
OLD="$(grep -oE 'project\(vinyl_bridge VERSION "[^"]+"' CMakeLists.txt | grep -oE '[0-9]+\.[0-9]+\.[0-9]+')"
sed -i '' -E "s/(project\(vinyl_bridge VERSION \")[^\"]+(\")/\1${NEW}\2/" CMakeLists.txt
echo "version: ${OLD:-?} -> ${NEW}"
