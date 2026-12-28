#!/usr/bin/env bash
# Build the firmware in the ESP-IDF environment.
# Usage: scripts/build.sh [extra idf.py args]   e.g. scripts/build.sh -DSOME=1
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/env.sh
source "$ROOT/scripts/env.sh"
cd "$ROOT/apps/firmware"
exec idf.py build "$@"
