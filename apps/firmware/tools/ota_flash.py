#!/usr/bin/env python3
"""ota_flash.py — Push firmware to ESP32 Vinyl Bridge over TCP.

Usage:
  ./tools/ota_flash.py firmware.bin [host] [port]

Default: host=vinyl-bridge.local, port=5001

Protocol:
  Script → ESP32:
    OTA_BEGIN:  magic "OTAB" (4) + total_size (u32 LE) + sha256 (32 raw bytes)
    OTA_CHUNK:  magic "OTAC" (4) + offset (u32 LE) + data (4096 bytes)
    OTA_COMMIT: magic "OTAM" (4)

  ESP32 → Script (after each command):
    "OTAS" + type (u8) + payload_len (u16 LE) + payload
    type 0x00 PROGRESS: u8 percentage
    type 0x01 COMPLETE: NUL-terminated version string
    type 0xFF FAILED:   u16 LE error_code + NUL-terminated description
"""

import hashlib
import socket
import struct
import sys
import time


MAGIC_BEGIN  = b"OTAB"
MAGIC_CHUNK  = b"OTAC"
MAGIC_COMMIT = b"OTAM"
MAGIC_RESP   = b"OTAS"

CHUNK_SIZE = 4096

ERROR_LABELS = {
    0: "success",
    1: "invalid image",
    2: "partition full",
    3: "version downgrade",
    4: "write failure",
    5: "internal error",
}


def recv_resp(sock: socket.socket, timeout: float = 10.0) -> tuple:
    """Read and parse a response frame. Returns (type, payload) or raises."""
    sock.settimeout(timeout)
    hdr = recv_exact(sock, 7)  # magic(4) + type(1) + plen(2)
    magic = hdr[:4]
    if magic != MAGIC_RESP:
        raise RuntimeError(f"bad response magic: {magic!r}")
    rtype = hdr[4]
    plen = struct.unpack("<H", hdr[5:7])[0]
    payload = recv_exact(sock, plen) if plen > 0 else b""
    return rtype, payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("connection closed while reading response")
        buf += chunk
    return buf


def send_frame(sock: socket.socket, data: bytes):
    sock.sendall(data)


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <firmware.bin> [host] [port]",
              file=sys.stderr)
        sys.exit(1)

    fw_path = sys.argv[1]
    host = sys.argv[2] if len(sys.argv) > 2 else "vinyl-bridge.local"
    port = int(sys.argv[3]) if len(sys.argv) > 3 else 5001

    with open(fw_path, "rb") as f:
        fw_data = f.read()

    total_size = len(fw_data)
    sha256 = hashlib.sha256(fw_data).digest()

    print(f"Firmware: {fw_path}")
    print(f"  Size: {total_size} bytes ({total_size / 1024 / 1024:.1f} MB)")
    print(f"  SHA-256: {hashlib.sha256(fw_data).hexdigest()}")
    print(f"  Target: {host}:{port}")
    print()

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(5)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    try:
        sock.connect((host, port))
    except (socket.timeout, ConnectionRefusedError, OSError) as e:
        print(f"ERROR: Cannot connect to {host}:{port} ({e})", file=sys.stderr)
        sys.exit(1)

    print(f"Connected to {host}:{port}")

    # OTA_BEGIN: send image metadata, then proceed directly to chunks.
    begin = MAGIC_BEGIN + struct.pack("<I", total_size) + sha256
    send_frame(sock, begin)
    print("Sent OTA_BEGIN")

    # OTA_CHUNK loop
    offset = 0
    last_pct = -1
    while offset < total_size:
        chunk_len = min(CHUNK_SIZE, total_size - offset)
        chunk_data = fw_data[offset : offset + chunk_len]

        hdr = MAGIC_CHUNK + struct.pack("<I", offset)
        send_frame(sock, hdr + chunk_data)
        offset += chunk_len
        time.sleep(0.01)  # throttle to avoid overflowing ESP32 TCP/flash buffers

        pct = offset * 100 // total_size
        if pct != last_pct:
            print(f"\rFlashing... {pct}% ", end="", flush=True)
            last_pct = pct

    print("")

    # OTA_COMMIT
    send_frame(sock, MAGIC_COMMIT)
    print("Sent OTA_COMMIT, waiting for result...")

    # Read final response
    sock.settimeout(30)
    try:
        rtype, payload = recv_resp(sock, timeout=30)
    except (ConnectionError, socket.timeout) as e:
        print(f"ERROR: No response after commit ({e})", file=sys.stderr)
        sys.exit(1)

    if rtype == 0x01:
        version = payload.rstrip(b"\x00").decode("utf-8", errors="replace")
        print(f"OTA SUCCESS — device updated to {version}")
        print("Waiting for device to reboot...")
        # The ESP32 reboots, so the connection will drop.
        time.sleep(3)
        try:
            sock2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock2.settimeout(10)
            sock2.connect((host, port))
            print("Device is back online")
            sock2.close()
        except Exception:
            print("Device is rebooting (expected)")
    elif rtype == 0xFF:
        code_raw = payload[:2]
        code = struct.unpack("<H", code_raw)[0]
        desc = payload[2:].rstrip(b"\x00").decode("utf-8", errors="replace")
        label = ERROR_LABELS.get(code, f"code {code}")
        print(f"OTA FAILED: [{label}] {desc}", file=sys.stderr)
        sys.exit(1)
    elif rtype == 0x00:
        pct = payload[0] if payload else 0
        print(f"OTA progress: {pct}% (unexpected at this stage)")
    else:
        print(f"Unknown response type: 0x{rtype:02x}", file=sys.stderr)
        sys.exit(1)

    sock.close()


if __name__ == "__main__":
    main()
