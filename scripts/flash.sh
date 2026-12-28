#!/usr/bin/env bash
# Flash over USB serial and open the monitor. Requires a USB-connected board.
# Usage: scripts/flash.sh [-p /dev/cu.usbserial-XXXX]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/env.sh
source "$ROOT/scripts/env.sh"
cd "$ROOT/apps/firmware"
exec idf.py "$@" flash monitor
