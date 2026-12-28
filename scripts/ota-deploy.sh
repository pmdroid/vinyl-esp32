#!/usr/bin/env bash
# Build then push firmware over Wi-Fi (TCP 5001) — no USB needed.
# Usage: scripts/ota-deploy.sh [device-ip]
#   - device-ip optional; if omitted, ota_flash.py uses vinyl-bridge.local.
#   - Bump the version first with scripts/bump-version.sh if shipping a release.
#
# The build runs inside the IDF env (subshell); the push runs OUTSIDE it,
# because the IDF shell export breaks macOS socket routing.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT/apps/firmware"
IP="${1:-}"

( source "$ROOT/scripts/env.sh" && idf.py build )

BIN="build/vinyl_bridge.bin"
[ -f "$BIN" ] || { echo "error: $BIN not found after build" >&2; exit 1; }

if [ -n "$IP" ]; then
  exec python3 tools/ota_flash.py "$BIN" "$IP"
else
  exec python3 tools/ota_flash.py "$BIN"
fi
