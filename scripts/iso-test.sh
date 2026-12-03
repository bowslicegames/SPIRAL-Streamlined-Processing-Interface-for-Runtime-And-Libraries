#!/bin/sh
# Spiral - boot-test the hybrid ISO under BIOS and UEFI
#
# Both firmware paths must reach the conch shell, report the 8/8 baseline and
# accept 'halt'.  The ISO is built by scripts/mkiso.sh; this script only boots
# it, so a failure here is a real boot failure, not a build check.
set -eu

ISO=${ISO:-build/spiral.iso}
[ -f "$ISO" ] || { echo "iso-test: $ISO is missing (run make iso)" >&2; exit 1; }

# scripts/qemu.sh owns QEMU discovery: a workspace-local prefix is used when
# present, otherwise its PATH/system-QEMU fallback is used (CI).

TMP=${TMPDIR:-/tmp}/spiral-iso-test.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT INT TERM

# A machine that powers itself off ends with status 0; an older QEMU may ignore
# the ACPI write and end with status 124 from timeout.  In both cases the
# serial markers below are required.
boot() {
    name=$1
    log=$2
    shift 2
    rm -f "$log"
    set +e
    { for _ in $(seq 1 20); do sleep 2; printf 'halt\n'; done; } | \
        timeout 90 scripts/qemu.sh "$@" > "$log" 2>&1
    status=$?
    set -e
    case "$status" in
        0|124) ;;
        *) echo "iso-test: $name QEMU failed with status $status" >&2
           sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\r//g' "$log" | tail -20 >&2
           exit 1 ;;
    esac
    for marker in "boot complete" "baseline 8/8 required targets met" \
                  "System halted"; do
        if ! grep -a -q "$marker" "$log"; then
            echo "iso-test: $name did not reach '$marker'" >&2
            sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\r//g' "$log" | tail -20 >&2
            exit 1
        fi
    done
    echo "iso-test: $name PASS"
}

boot "BIOS" "$TMP/bios.log" \
    -cdrom "$ISO" -boot d -display none -serial stdio -no-reboot \
    -m 256M -nic none

# OVMF ships as split code/variable images.  The variables are copied because
# firmware writes its boot order into them.
ovmf_dir=
for d in "${OVMF_DIR:-}" "$HOME/opt/qemu/usr/share/OVMF" \
         "$HOME/opt/qemu/usr/share/ovmf" /usr/share/OVMF /usr/share/ovmf; do
    [ -n "$d" ] || continue
    [ -f "$d/OVMF_CODE_4M.fd" ] && [ -f "$d/OVMF_VARS_4M.fd" ] && \
        ovmf_dir=$d && break
    [ -f "$d/OVMF_CODE.fd" ] && [ -f "$d/OVMF_VARS.fd" ] && \
        ovmf_dir=$d && break
    [ -f "$d/OVMF.fd" ] && ovmf_dir=$d && break
done
[ -n "$ovmf_dir" ] || { echo "iso-test: no OVMF images found (install ovmf)" >&2; exit 1; }

if [ -f "$ovmf_dir/OVMF_CODE_4M.fd" ]; then
    code=$ovmf_dir/OVMF_CODE_4M.fd
    vars=$ovmf_dir/OVMF_VARS_4M.fd
elif [ -f "$ovmf_dir/OVMF_CODE.fd" ]; then
    code=$ovmf_dir/OVMF_CODE.fd
    vars=$ovmf_dir/OVMF_VARS.fd
else
    code=
    vars=
fi

if [ -n "$code" ]; then
    cp "$vars" "$TMP/OVMF_VARS.fd"
    boot "UEFI" "$TMP/uefi.log" \
        -machine q35 \
        -drive if=pflash,format=raw,readonly=on,file="$code" \
        -drive if=pflash,format=raw,file="$TMP/OVMF_VARS.fd" \
        -cdrom "$ISO" -boot order=d -display none -serial stdio \
        -no-reboot -m 256M -nic none
else
    boot "UEFI" "$TMP/uefi.log" -machine q35 -bios "$ovmf_dir/OVMF.fd" \
        -cdrom "$ISO" -boot order=d -display none -serial stdio \
        -no-reboot -m 256M -nic none
fi

echo "ISO: PASS (BIOS and UEFI)"
