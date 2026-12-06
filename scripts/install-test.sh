#!/bin/sh
# Bootable-installer regression: install Spiral onto a blank disk, boot that
# disk on its own, then install beside an existing bootloader and boot both
# menu entries.  The image's stage-2 menu speaks to COM1, so every check is a
# marker in the captured serial log.
#
# The disk is booted with spiral-vm --boot-disk, which starts in real mode the
# way firmware does and answers int 10h/13h/15h/16h/1Ah.  Typing "2" at the
# menu works because its int 16h reads the serial console.
set -eu

cd "$(dirname "$0")/.."
VM=build/spiral-vm
WORK=$(mktemp -d /tmp/spiral-install.XXXXXX)
trap 'rm -rf "$WORK"' EXIT INT TERM

# spiral-vm is a KVM VMM, so this needs /dev/kvm; say so instead of failing
# inside the first boot.
[ -r /dev/kvm ] || { echo 'install test: no /dev/kvm, skipping the boot test' >&2; exit 2; }

command -v cc >/dev/null 2>&1 && command -v objcopy >/dev/null 2>&1 || {
    echo 'install test: need cc and objcopy to build the fake previous bootloader' >&2
    exit 2
}
make >/dev/null 2>&1 || { echo 'install test: build failed' >&2; exit 1; }
make vmm >/dev/null 2>&1 || { echo 'install test: spiral-vm build failed' >&2; exit 1; }

fail() {
    echo "install test: $*" >&2
    echo '---------------- serial log ----------------' >&2
    tr -d '\r' <"$log" | tail -60 >&2
    exit 1
}

# A previous bootloader for the dual-boot disk: it says who it is on COM1 and
# halts, so the menu's chainload path can be told apart from booting Spiral.
cat >"$WORK/foreign.S" <<'EOF'
.code16
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7c00, %sp
    sti
    movw $msg, %si
1:  lodsb
    testb %al, %al
    jz 2f
    movw $0x3f8, %dx
    outb %al, %dx
    jmp 1b
2:  hlt
    jmp 2b
msg: .asciz "PREVIOUS-BOOTLOADER\r\n"
.org 446
.byte 0x80, 0x00, 0x00, 0x00, 0x83, 0x00, 0x00, 0x00
.byte 0x00, 0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00
.org 510
.word 0xAA55
EOF
cc -m32 -c "$WORK/foreign.S" -o "$WORK/foreign.o"
ld -m elf_i386 -nostdlib -e _start -Ttext 0x7c00 -o "$WORK/foreign.elf" "$WORK/foreign.o"
objcopy -O binary "$WORK/foreign.elf" "$WORK/foreign.bin"

# Boot the installer and type one shell command.  The console drops the first
# line while the kernel is still starting, so warm it up with `true`.
install_onto() {
    disk=$1
    command=$2
    log=$3
    {
        sleep 3
        echo true
        sleep 2
        echo "$command"
        sleep 18
        echo halt
        sleep 2
    } | timeout 60 "$VM" -kernel build/spiral.elf --disk "$disk" -m 512M \
        -display none -serial stdio --timeout 50 >"$log" 2>&1 || true
}

# The installed disk must boot by itself: stage 1 -> menu -> stage 2 copies
# the kernel to 16 MiB, verifies both segment checksums and enters the shim.
boot_disk() {
    disk=$1
    keys=${2:-}
    late=${3:-}
    if [ -n "$keys" ] || [ -n "$late" ]; then
        {
            sleep 1
            printf '%s' "$keys"
            if [ -n "$late" ]; then
                sleep 9
                printf '%s\n' "$late"
                sleep 3
            else
                sleep 8
            fi
        } | timeout 40 "$VM" --boot-disk "$disk" -m 512M -display none \
            -serial stdio --timeout 25 2>&1 || true
    else
        timeout 40 "$VM" --boot-disk "$disk" -m 512M -display none \
            -serial stdio --timeout 25 2>&1 || true
    fi
}

have() {
    tr -d '\r' <"$log" | grep -q "$1" || fail "$2"
}

# ---------------------------------------------------------------- whole disk
log=$WORK/whole-install.log
: >"$WORK/whole.img"
truncate -s 64M "$WORK/whole.img"
install_onto "$WORK/whole.img" 'install 0 yes' "$log"
have 'install: bootable' 'whole-disk install did not report a bootable disk'
have 'install: verified: boot header, 2 segments' \
    'whole-disk install did not verify what it wrote'

log=$WORK/whole-boot.log
boot_disk "$WORK/whole.img" "" 'mount; df; store' | tr -d '\r' >"$log"
have 'Spiral boot menu' 'the installed disk did not run the stage-2 menu'
have 'boot: segment loaded' 'stage 2 did not load the kernel image'
have 'installed volume /dev/hda2' 'the booted system did not use the installed volume'
have 'spiralfs on / type spiralfs (hda2, installed volume, read-write)' \
    'mount did not report the installed volume as the root filesystem'
have '(installed volume hda2, writable)' 'df did not report the installed volume'
have 'store: installed volume /dev/hda2' 'store denied the disk the system booted from'
have 'conch shell ready' 'the installed disk did not reach the shell'
echo 'install: whole-disk boot OK'

# ------------------------------------------------------------------ dual boot
: >"$WORK/dual.img"
truncate -s 64M "$WORK/dual.img"
dd if="$WORK/foreign.bin" of="$WORK/dual.img" conv=notrunc status=none
# A marker inside the foreign partition, to prove the table was left alone.
printf 'FOREIGN-PART' | dd of="$WORK/dual.img" bs=1 seek=$((2048 * 512 + 4)) \
    conv=notrunc status=none

log=$WORK/dual-install.log
install_onto "$WORK/dual.img" 'install 0 dual yes' "$log"
have 'dual boot, 1 existing partition(s) kept' \
    'dual install did not keep the existing partition'
have 'install: dual boot ready' 'dual install did not report the second menu entry'

# The old entry must still be first, untouched, and Spiral's entries appended.
entry=$(dd if="$WORK/dual.img" bs=1 skip=446 count=16 status=none |
    od -An -tx1 | tr -s ' \n' ' ')
case $entry in
' 80 00 00 00 83 00 00 00 00 08 00 00 00 20 00 00'*) : ;;
*) fail "the existing partition entry changed: $entry" ;;
esac
marker=$(dd if="$WORK/dual.img" bs=1 skip=$((2048 * 512 + 4)) count=12 status=none)
[ "$marker" = 'FOREIGN-PART' ] || fail 'the foreign partition data was overwritten'

log=$WORK/dual-default.log
boot_disk "$WORK/dual.img" | tr -d '\r' >"$log"
have '2) Previous bootloader' 'the menu did not offer the previous bootloader'
have 'installed volume /dev/hda3' 'the dual-boot system did not use its root partition'
have 'conch shell ready' 'the default menu entry did not boot Spiral'

log=$WORK/dual-entry2.log
boot_disk "$WORK/dual.img" 2 | tr -d '\r' >"$log"
have 'PREVIOUS-BOOTLOADER' 'menu entry 2 did not chainload the previous MBR'
if grep -q 'conch shell ready' "$log"; then
    fail 'menu entry 2 booted Spiral instead of the previous bootloader'
fi
echo 'install: dual-boot boot OK (entry 1 Spiral, entry 2 previous MBR)'

if grep -q 'KERNEL PANIC\|boot: stopped' "$WORK"/*.log; then
    fail 'a boot reported a failure'
fi
echo 'INSTALL: PASS (whole disk and dual boot install, boot and chainload)'
