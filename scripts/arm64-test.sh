#!/bin/sh
# Build the arm64 image and verify it boots on QEMU virt.
#
#   make test-arm64
#
# QEMU and QEMU_DATA can point at a QEMU that is not installed in the usual
# prefix; see scripts/arm64-qemu.sh.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"

make arm64

version=$(sed -n 's/^#define SPIRAL_VERSION "\(.*\)"/\1/p' kernel/include/version.h)
if [ -z "$version" ]; then
    echo "arm64-test: could not read SPIRAL_VERSION from kernel/include/version.h" >&2
    exit 1
fi
IMAGE="build-arm64/spiral-os-${version}-arm64.img"
if [ ! -f "$IMAGE" ]; then
    echo "arm64-test: $IMAGE was not produced" >&2
    exit 1
fi

cross=${ARM64_CROSS:-}
if [ -z "$cross" ]; then
    if command -v aarch64-none-elf-nm >/dev/null 2>&1; then
        cross=aarch64-none-elf-
    else
        cross=aarch64-linux-gnu-
    fi
fi
kernel_end=$(${cross}nm build-arm64/spiral-arm64.elf |
    awk '$3 == "_kernel_end" { print $1; exit }')
if [ -z "$kernel_end" ]; then
    echo "arm64-test: _kernel_end not found in build-arm64/spiral-arm64.elf" >&2
    exit 1
fi
expected_image_size=$((0x$kernel_end - 0x40080000))

exec python3 scripts/arm64-qemu-test.py "$IMAGE" "$expected_image_size"
