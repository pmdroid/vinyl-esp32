#!/usr/bin/env bash
# Decode an ESP32-C5 (RISC-V) backtrace / address into file:line.
# Usage:
#   scripts/decode-backtrace.sh 0x42008abc 0x42009def
#   pbpaste | scripts/decode-backtrace.sh           # decode all 0x... in stdin
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/env.sh
source "$ROOT/scripts/env.sh"
cd "$ROOT/apps/firmware"
ELF="build/vinyl_bridge.elf"
[ -f "$ELF" ] || { echo "error: $ELF not found — build first (scripts/build.sh)" >&2; exit 1; }

if [ "$#" -gt 0 ]; then
  ADDRS=("$@")
else
  # shellcheck disable=SC2207
  ADDRS=($(grep -oE '0x4[0-9a-fA-F]{7}' || true))
fi
[ "${#ADDRS[@]}" -gt 0 ] || { echo "no addresses given" >&2; exit 1; }
exec riscv32-esp-elf-addr2line -pfiaC -e "$ELF" "${ADDRS[@]}"
