#!/usr/bin/env bash
# Boot the self-test image on four CPUs and require every AP to come online,
# take an IPI and be accounted for by the kernel.
set -uo pipefail
cd "$(dirname "$0")/.."

BUILD_DIR=build-test
CPUS=${SMP_CPUS:-4}
LOG=$(mktemp -t spiral-smp.XXXXXX)
cleanup() { rm -f "$LOG"; }
trap cleanup EXIT

echo "building self-test image..."
if ! make BUILD="$BUILD_DIR" CFLAGS_EXTRA='-DSPIRAL_SELFTEST -DSPIRAL_TEST_EXIT'; then
    echo "FAIL: build failed" >&2
    exit 1
fi

# This job runs on the newest runner, which is where a compiler target
# default can introduce non-baseline code; gate the image that will boot.
echo "checking for non-baseline instructions..."
scripts/check-isa.sh "$BUILD_DIR/kernel64.elf" "$BUILD_DIR"/root/bin/* || {
    echo "FAIL: the image is not baseline x86-64" >&2
    exit 1
}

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
    make vmm >/dev/null || { echo "FAIL: cannot build spiral-vm" >&2; exit 1; }
    timeout 180 build/spiral-vm -kernel "$BUILD_DIR/spiral.elf" -smp "$CPUS" \
        -m 512M -display none -serial stdio --usb-keys --timeout 120 > "$LOG" 2>&1
    ;;
qemu)
    timeout 180 scripts/qemu.sh -kernel "$BUILD_DIR/spiral.elf" -smp "$CPUS" \
        -display none -serial stdio -no-reboot -m 512M -nic none \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 > "$LOG" 2>&1
    ;;
*)
    echo "FAIL: SPIRAL_MACHINE must be auto, spiral-vm or qemu" >&2
    exit 2
    ;;
esac

status=$?
plain=$(sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\x1b\[K//g' -e 's/\r//g' "$LOG")

if grep -q "smp: $CPUS of $CPUS CPUs online" <<<"$plain" &&
   grep -q "PASS  SMP: AP startup and IPIs" <<<"$plain" &&
   grep -q "SELFTEST: PASS" <<<"$plain"; then
    grep -E "smp:|SMP:|SELFTEST:" <<<"$plain" || true
    echo "smp: PASS"
    exit 0
fi

echo "smp: FAIL (runner status $status)" >&2
echo "---------------- kernel output ----------------" >&2
echo "$plain" >&2

# Logs of a public repository still need a GitHub sign-in; annotations do not.
# A timeout is otherwise just "exit code 2" on the run page, so publish the
# status, the compiler, the RIP resolved against the image that actually ran,
# and the tail of the kernel log; %0A is the workflow-command newline.
if [ -n "${GITHUB_ACTIONS:-}" ]; then
    printf '::error::smp: FAIL (runner status %s; wanted "smp: %s of %s CPUs online" and "SELFTEST: PASS"; log %s bytes)\n' \
        "$status" "$CPUS" "$CPUS" "$(wc -c < "$LOG" 2>/dev/null || echo 0)"
    printf '::error::smp: gcc %s\n' "$(gcc -dumpversion 2>/dev/null || echo unknown)"
    # A process kill also prints "at rip="; only the panic dump starts with
    # two spaces and "rip=", and the last dump is the one that halted.
    rip=$(printf '%s\n' "$plain" | sed -n 's/^  rip=\([0-9a-fA-F]\{16\}\).*/\1/p' | tail -n 1)
    if [ -n "$rip" ]; then
        printf '::error::smp: fault at 0x%s -> %s\n' "$rip" \
            "$(addr2line -f -e "$BUILD_DIR/kernel64.elf" "0x$rip" 2>/dev/null | tr '\n' ' ')"
    fi
    # The tail is where a hang or a panic is; 4000 bytes keeps it in one note.
    log_escaped=$(tail -c 4000 "$LOG" 2>/dev/null |
                  sed -e 's/%/%25/g' -e 's/\r//g' |
                  awk '{ printf "%s%%0A", $0 }')
    printf '::error::smp: kernel log: %s\n' "$log_escaped"
    printf '%s\n' "$plain" | grep -av '^[[:space:]]*$' | tail -n 3 |
        while IFS= read -r line; do
            printf '::error::%s\n' "$line"
        done
fi
exit 1
