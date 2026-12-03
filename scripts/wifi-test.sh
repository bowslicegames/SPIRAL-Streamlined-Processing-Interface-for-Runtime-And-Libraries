#!/bin/sh
# Spiral - build and boot the self-test with the ivshmem 802.11 radio.
#
# QEMU has no 802.11 NIC.  spiral-vm's --ivshmem maps a PCI shared-memory
# BAR (the same 1af4:1110 layout QEMU's ivshmem-plain uses);
# tools/wifi-peer.py maps the same file and answers real 802.11 frames.
# The boot must use the PCI path, which is why the log is checked for the
# "ivshmem" backend marker as well as the self-test result.
set -eu
cd "$(dirname "$0")/.."

SHM=${TMPDIR:-/tmp}/spiral-wifi.$$.shm
LOG=$(mktemp /tmp/spiral-wifi.XXXXXX.log)
PEERLOG=$(mktemp /tmp/spiral-wifi-peer.XXXXXX.log)
PEER=
cleanup() {
    [ -n "$PEER" ] && kill "$PEER" 2>/dev/null || true
    rm -f "$SHM" "$LOG" "$PEERLOG"
}
trap cleanup EXIT INT TERM

echo "building self-test image..."
make BUILD=build-test CFLAGS_EXTRA='-DSPIRAL_SELFTEST -DSPIRAL_TEST_EXIT' >/dev/null

python3 tools/wifi-peer.py "$SHM" > "$PEERLOG" 2>&1 &
PEER=$!
for _ in $(seq 1 50); do
    if grep -q 'wifi-peer: ready' "$PEERLOG"; then break; fi
    if ! kill -0 "$PEER" 2>/dev/null; then
        echo "wifi-test: radio peer failed" >&2
        cat "$PEERLOG" >&2
        exit 1
    fi
    sleep 0.1
done
if ! grep -q 'wifi-peer: ready' "$PEERLOG"; then
    echo "wifi-test: radio peer did not become ready" >&2
    cat "$PEERLOG" >&2
    exit 1
fi

# --check-kvm boots a stub guest, so a host that cannot enter a guest at all
# (nested Intel VMX) falls back to QEMU here as well.
machine=${SPIRAL_MACHINE:-auto}
if [ "$machine" = auto ]; then
    if [ -r /dev/kvm ] && [ -w /dev/kvm ] && make vmm >/dev/null 2>&1 &&
       build/spiral-vm --check-kvm >/dev/null 2>&1; then
        machine=spiral-vm
    else
        machine=qemu
    fi
fi

case "$machine" in
spiral-vm)
    echo "booting with ivshmem 802.11 radio on spiral-vm..."
    make vmm >/dev/null
    timeout 120 build/spiral-vm -kernel build-test/spiral.elf -m 256M \
        -display none -serial stdio --ivshmem "$SHM" --usb-keys --timeout 90 > "$LOG" 2>&1 || true
    ;;
qemu)
    echo "booting with ivshmem 802.11 radio on QEMU..."
    timeout 120 scripts/qemu.sh -kernel build-test/spiral.elf -display none \
        -serial stdio -no-reboot -m 256M -nic none \
        -object memory-backend-file,id=wifi,size=1M,mem-path="$SHM",share=on \
        -device ivshmem-plain,memdev=wifi \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 > "$LOG" 2>&1 || true
    ;;
*)
    echo "wifi-test: SPIRAL_MACHINE must be auto, spiral-vm or qemu" >&2
    exit 2
    ;;
esac

plain=$(sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\r//g' "$LOG")
if ! printf '%s' "$plain" | grep -q 'SELFTEST: PASS'; then
    echo "wifi-test: self-test failed" >&2
    printf '%s\n' "$plain" | tail -30 >&2
    exit 1
fi
if ! printf '%s' "$plain" | grep -q 'wifi: ivshmem 802.11 test radio'; then
    echo "wifi-test: guest did not bind the ivshmem PCI radio" >&2
    printf '%s\n' "$plain" | grep -E 'wifi|PCI|pci' | tail -20 >&2
    exit 1
fi
printf 'wifi-test: PASS (PCI 802.11 frames + self-test)\n'
