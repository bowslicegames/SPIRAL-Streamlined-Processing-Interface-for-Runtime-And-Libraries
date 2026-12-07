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

echo "smp: FAIL (machine status $status)" >&2
echo "---------------- kernel output ----------------" >&2
echo "$plain" >&2

# Logs of a public repository still need a GitHub sign-in; annotations do not.
# A timeout is otherwise just "exit code 2" on the run page, so publish the
# status, the build's symbol addresses (a CI compiler can move functions) and
# the whole short kernel log; %0A is the workflow-command newline.
if [ -n "${GITHUB_ACTIONS:-}" ]; then
    printf '::error::smp: FAIL (machine status %s, log %s bytes)\n' \
        "$status" "$(wc -c < "$LOG" 2>/dev/null || echo 0)"
    printf '::error::smp: gcc %s; %s\n' \
        "$(gcc -dumpversion 2>/dev/null || echo unknown)" \
        "$(nm "$BUILD_DIR/kernel64.elf" 2>/dev/null |
           grep -E ' (T|t) (paging_protect_kernel|paging_allow_exec|smp_boot|net_status|kpanic|__stack_chk_fail)$' |
           tr '\n' ' ')"
    log_escaped=$(head -c 4000 "$LOG" 2>/dev/null |
                  sed -e 's/%/%25/g' -e 's/\r//g' |
                  awk '{ printf "%s%%0A", $0 }')
    printf '::error::smp: kernel log: %s\n' "$log_escaped"
    # Long logs are truncated above, so keep the tail that says how it ended.
    printf '%s\n' "$plain" | grep -av '^[[:space:]]*$' | tail -n 5 |
        while IFS= read -r line; do
            printf '::error::%s\n' "$line"
        done
fi
exit 1
