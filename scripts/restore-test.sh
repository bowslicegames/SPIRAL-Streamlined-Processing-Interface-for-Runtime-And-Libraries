#!/bin/sh
# Snapshot apply failure regression: a snapshot that validates but cannot be
# applied must not leave half a tree behind.  The crafted stream creates a
# file at /tmp/txn-conflict, then asks for a directory underneath that file;
# a correct detached restore discards the whole stream and keeps the initrd.
set -eu

cd "$(dirname "$0")/.."
DISK=$(mktemp /tmp/spiral-restore.XXXXXX)
LOG=$(mktemp /tmp/spiral-restore-log.XXXXXX)
trap 'rm -f "$DISK" "$LOG"' EXIT INT TERM
truncate -s 32M "$DISK"

python3 - "$DISK" <<'PY'
import struct
import sys
import zlib

def rec(kind, path, data=b""):
    return (struct.pack("<IBBHI", 0x52454352, kind, 0, len(path), len(data))
            + path.encode() + data)

# The first record is valid; the second asks for a child under a file.
payload = (rec(1, "/tmp/txn-conflict", b"x")
           + rec(2, "/tmp/txn-conflict/child")
           + struct.pack("<I", 0x454E4421))
capacity = 32760                   # (65536 - 16) / 2 sectors on a 32 MiB disk
header = bytearray(struct.pack("<8sIIIIIIII", b"SPIRALFS", 1, 1,
                               len(payload), 2, 0, zlib.crc32(payload),
                               16, capacity))
header += bytes(512 - len(header))
blank = bytearray(header)
blank[24:28] = b"\0\0\0\0"        # checksum field is excluded
struct.pack_into("<I", header, 24, zlib.crc32(blank))

with open(sys.argv[1], "r+b") as f:
    f.seek(0)
    f.write(header)
    f.seek(16 * 512)
    f.write(payload)
PY

{
    sleep 3
    printf 'ls /tmp\n'
    sleep 1
    printf 'poweroff\n'
    sleep 2
} | timeout 25 scripts/qemu.sh -kernel build/spiral.elf \
    -drive "file=$DISK,format=raw,if=ide" -nographic -no-reboot \
    -m 256M -nic none >"$LOG" 2>&1

if grep -q 'KERNEL PANIC' "$LOG"; then
    echo 'restore test: kernel panic' >&2
    exit 1
fi
if tr -d '\r' <"$LOG" | grep -q 'txn-conflict'; then
    echo 'restore test: failed snapshot left partial tree behind' >&2
    tail -40 "$LOG" >&2
    exit 1
fi
echo 'RESTORE: PASS (failed snapshot left the live tree untouched)'
