#!/bin/sh
# Boot the Spiral arm64 image on QEMU's virt machine.
#
#   scripts/arm64-qemu.sh build-arm64/spiral-os-1.1.5-arm64.img
#
# QEMU is pinned to gic-version=2 because the arm64 bring-up drives the GICv2
# distributor and CPU interface; the default on some QEMU builds is GICv3.
# QEMU_DATA points at the QEMU data directory when QEMU is not installed in the
# usual prefix (for example an extracted package tree).
set -eu

if [ "$#" -lt 1 ]; then
    echo "usage: $0 <arm64 image> [extra qemu arguments...]" >&2
    exit 2
fi

IMAGE=$1
shift

QEMU=${QEMU:-qemu-system-aarch64}

set -- "$QEMU" \
    -M virt,gic-version=2 \
    -cpu cortex-a53 \
    -m 256M \
    -smp 1 \
    -net none \
    -display none \
    -monitor none \
    -serial stdio \
    -no-reboot \
    -kernel "$IMAGE" \
    "$@"

if [ -n "${QEMU_DATA:-}" ]; then
    set -- "$@" -L "$QEMU_DATA"
fi

exec "$@"
