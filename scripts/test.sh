#!/usr/bin/env bash
# Build Spiral with the in-kernel self-test and run it headlessly.
# QEMU's isa-debug-exit reports the suite status through port 0xf4.
set -uo pipefail
cd "$(dirname "$0")/.."

BUILD_DIR=build-test
LOG=$(mktemp -t spiral-selftest.XXXXXX)
cleanup() { rm -f "$LOG"; }
trap cleanup EXIT

echo "building self-test image..."
if ! make BUILD="$BUILD_DIR" CFLAGS_EXTRA='-DSPIRAL_SELFTEST -DSPIRAL_TEST_EXIT'; then
    echo "FAIL: build failed" >&2
    exit 1
fi

timeout 60 scripts/qemu.sh -kernel "$BUILD_DIR/spiral.elf" -display none \
    -serial stdio -no-reboot -m 256M -nic "${NIC:-none}" \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 > "$LOG" 2>&1

# QEMU exits with (code << 1) | 1, and timeout may report 124.
status=$?
plain=$(sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\x1b\[K//g' -e 's/\r//g' "$LOG")

if grep -q "SELFTEST: PASS" <<<"$plain"; then
    grep -E "SELFTEST:|FAIL " <<<"$plain" || true
    echo "selftest: PASS"
    exit 0
fi

echo "selftest: FAIL (qemu status $status)" >&2
echo "---------------- kernel output ----------------" >&2
echo "$plain" >&2
exit 1
