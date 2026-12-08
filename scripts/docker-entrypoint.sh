#!/bin/sh
# Spiral OS container entry point.
#
#   build (default)  rebuild build/spiral.elf + build/spiral.iso, copy the ISO
#                    to /out (when it is a writable host mount) and to
#                    /spiral/spiral-os-<version>.iso, print the SHA-256
#   test             run the in-kernel self-test (scripts/test.sh); KVM is used
#                    when /dev/kvm was passed to the container, otherwise QEMU
#   run              boot the ISO's serial console under QEMU (no KVM needed)
#   shell            interactive shell in /spiral, for anything else
#
# `docker run --device /dev/kvm ... test` is the fast path; see README.md.
set -eu

cd /spiral

version=$(sed -n 's/^#define SPIRAL_VERSION "\([^"]*\)"/\1/p' kernel/include/version.h)
[ -n "$version" ] || { echo "spiral: could not read SPIRAL_VERSION" >&2; exit 1; }

name="spiral-os-${version}.iso"

publish_iso() {
    iso=$1
    for dest in /spiral/$name /out/$name; do
        case "$dest" in
            /out/*)
                # /out is the declared volume; writing into it without a host
                # mount would bury the ISO in the container's scratch layer.
                if [ -d /out ] && [ -w /out ]; then
                    cp -f "$iso" "$dest"
                fi
                ;;
            *)
                cp -f "$iso" "$dest"
                ;;
        esac
    done
    echo "spiral: $name"
    echo "spiral: $(stat -c%s "$iso") bytes"
    sha256sum "$iso"
}

case "${1:-build}" in
    build)
        make -j"$(nproc)" iso
        publish_iso build/spiral.iso
        ;;
    test)
        scripts/test.sh
        ;;
    run)
        [ -s spiral-os.iso ] || make iso
        # -nographic puts the serial console on this terminal; the guest halts
        # on 'halt' at the conch prompt.  TCG is used because a container
        # cannot assume KVM; pass --device /dev/kvm and -enable-kvm if wanted.
        exec qemu-system-x86_64 -cdrom spiral-os.iso -m 256M -nographic
        ;;
    shell|sh|bash)
        shift
        exec /bin/bash "$@"
        ;;
    *)
        echo "usage: docker run [--device /dev/kvm] <image> [build|test|run|shell]" >&2
        exit 2
        ;;
esac
