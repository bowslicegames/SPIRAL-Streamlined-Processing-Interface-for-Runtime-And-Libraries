#!/bin/sh
# Spiral - build the hybrid BIOS/UEFI ISO
#
# grub-mkrescue builds only the host's default platform (and its EFI path
# expects /usr/share/grub/unicode.pf2).  This script builds both boot images
# explicitly:
#
#   * a BIOS El Torito core (eltorito.img) that reads /boot/grub from the CD;
#   * a standalone x86_64-efi GRUB with the kernel in its memdisk, packaged
#     in a small FAT image that firmware can mount as an EFI boot image.
#
# Both entries are listed in the ISO's El Torito catalog, so the same file
# boots on BIOS/CSM and on UEFI.
set -eu

BUILD=${BUILD:-build}
IMAGE=${IMAGE:-$BUILD/spiral.elf}
GRUB_LIB=${GRUB_LIB:-/usr/lib/grub}
GRUB_BIOS_DIR=${GRUB_BIOS_DIR:-$GRUB_LIB/i386-pc}
GRUB_EFI_DIR=${GRUB_EFI_DIR:-$GRUB_LIB/x86_64-efi}

for tool in xorriso grub-mkimage grub-mkstandalone mformat mcopy; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "mkiso: $tool is required (install grub-pc-bin," >&2
        echo "       grub-efi-amd64-bin, xorriso and mtools)" >&2
        exit 127
    fi
done
if [ ! -f "$IMAGE" ]; then
    echo "mkiso: kernel image $IMAGE is missing (run make first)" >&2
    exit 1
fi
if [ ! -d "$GRUB_BIOS_DIR" ]; then
    echo "mkiso: no GRUB BIOS modules at $GRUB_BIOS_DIR (install grub-pc-bin)" >&2
    exit 1
fi
if [ ! -d "$GRUB_EFI_DIR" ]; then
    echo "mkiso: no GRUB UEFI modules at $GRUB_EFI_DIR (install grub-efi-amd64-bin)" >&2
    exit 1
fi

ROOT=$BUILD/iso
rm -rf "$ROOT"
mkdir -p "$ROOT/boot/grub/i386-pc" "$ROOT/EFI/BOOT"
cp "$IMAGE" "$ROOT/boot/spiral.elf"

cat > "$ROOT/boot/grub/grub.cfg" <<'GRUBCFG'
set timeout=0
set default=0

menuentry "Spiral OS" {
    multiboot2 /boot/spiral.elf
    boot
}
GRUBCFG

# The BIOS core loads normal.mod and the menu from the CD's /boot/grub.
cp -R "$GRUB_BIOS_DIR/." "$ROOT/boot/grub/i386-pc/"
grub-mkimage -O i386-pc-eltorito \
    -o "$ROOT/boot/grub/i386-pc/eltorito.img" \
    -p /boot/grub -d "$GRUB_BIOS_DIR" \
    biosdisk iso9660 part_msdos normal search

# UEFI: a standalone image also works when the firmware does not parse the
# ISO9660 tree by itself.  The kernel is in its embedded memdisk.
grub-mkstandalone -d "$GRUB_EFI_DIR" -O x86_64-efi \
    -o "$ROOT/EFI/BOOT/BOOTX64.EFI" \
    --install-modules="multiboot2 normal" \
    --modules="multiboot2 normal" \
    --locales= --fonts= \
    "boot/grub/grub.cfg=$ROOT/boot/grub/grub.cfg" \
    "boot/spiral.elf=$IMAGE"

# Minimal FAT image holding EFI/BOOT/BOOTX64.EFI for the El Torito entry.
EFI_IMG=$BUILD/efi.img
rm -f "$EFI_IMG"
truncate -s 8M "$EFI_IMG"
mformat -i "$EFI_IMG" -T 16384 -h 16 -s 32 ::
mcopy -i "$EFI_IMG" -s "$ROOT/EFI" ::
cp "$EFI_IMG" "$ROOT/boot/grub/efi.img"

xorriso -as mkisofs -R -J -joliet-long -o "$BUILD/spiral.iso" \
    -b boot/grub/i386-pc/eltorito.img -no-emul-boot -boot-load-size 4 \
    -boot-info-table \
    --eltorito-alt-boot -e boot/grub/efi.img -no-emul-boot \
    "$ROOT"

echo "ISO: $BUILD/spiral.iso"
