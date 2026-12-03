#!/usr/bin/env bash
# Build Spiral with the in-kernel self-test and run it headlessly.
# spiral-vm (the first-party KVM loader) implements the test-exit port 0xf4;
# an explicit NIC run keeps QEMU, which has the e1000/RTL8139 device models.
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

# --check-kvm boots a two-instruction stub rather than only creating a VM:
# an openable /dev/kvm is not enough, because a nested Intel VMX host can
# accept the VM and then refuse the guest entry itself.
machine=${SPIRAL_MACHINE:-auto}
if [ "$machine" = auto ]; then
    if [ -r /dev/kvm ] && [ -w /dev/kvm ] && make vmm >/dev/null 2>&1 &&
       build/spiral-vm --check-kvm >/dev/null 2>&1; then
        machine=spiral-vm
    else
        machine=qemu
    fi
fi
if [ -n "${NIC:-}" ]; then
    machine=qemu        # the e1000/RTL8139 device models live in QEMU
fi

case "$machine" in
spiral-vm)
    make vmm >/dev/null
    timeout 120 build/spiral-vm -kernel "$BUILD_DIR/spiral.elf" -m 256M \
        -display none -serial stdio --usb-keys --timeout 90 > "$LOG" 2>&1
    ;;
qemu)
    timeout 120 scripts/qemu.sh -kernel "$BUILD_DIR/spiral.elf" -display none \
        -serial stdio -no-reboot -m 256M -nic "${NIC:-none}" \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 > "$LOG" 2>&1
    ;;
*)
    echo "FAIL: SPIRAL_MACHINE must be auto, spiral-vm or qemu" >&2
    exit 2
    ;;
esac

# The guest's test-exit code is the suite status (0 = pass), and timeout may
# report 124 if the machine never exits.
status=$?
plain=$(sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\x1b\[K//g' -e 's/\r//g' "$LOG")

if grep -q "SELFTEST: PASS" <<<"$plain"; then
    # The USB report checks are skippable on machines without an xHCI
    # controller (the selftest logs "no xHCI controller" there), but when a
    # controller was really enumerated (root ports enumerated) the spiral-vm
    # run supplies --usb-keys and must type through it.  Matching 'xHCI'
    # alone was a false positive: every "no xHCI controller" line matched.
    if grep -q 'xhci: controller and HID devices.*root ports enumerated' <<<"$plain" &&
       ! grep -q 'u, s, b typed through xHCI' <<<"$plain"; then
        echo "selftest: FAIL (xHCI present but scripted HID reports not verified)" >&2
        echo "---------------- kernel output ----------------" >&2
        echo "$plain" >&2
        exit 1
    fi
    grep -E "SELFTEST:|FAIL " <<<"$plain" || true
    echo "selftest: PASS"
    exit 0
fi

echo "selftest: FAIL (machine status $status)" >&2
echo "---------------- kernel output ----------------" >&2
echo "$plain" >&2
exit 1
