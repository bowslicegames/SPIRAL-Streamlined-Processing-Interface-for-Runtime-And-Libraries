#!/bin/sh
# Verify the optional fw_cfg host inbox end to end: build the APPS_TAR image,
# publish a tar through QEMU's fw_cfg device, and read the unpacked file back
# from the guest shell.
set -e
cd "$(dirname "$0")/.."

DIR=$(mktemp -d)
TAR=$(mktemp /tmp/spiral-inbox.XXXXXX.tar)
LOG=$(mktemp /tmp/spiral-fwcfg.XXXXXX.log)
cleanup() { rm -rf "$DIR" "$TAR" "$LOG"; }
trap cleanup EXIT INT TERM

printf 'hello from fw_cfg\n' > "$DIR/host-note.txt"
tar -cf "$TAR" -C "$DIR" host-note.txt

make APPS_TAR="$TAR" >/dev/null

{
    sleep 5; printf 'ls /home/user/import\r'
    sleep 1; printf 'cat /home/user/import/host-note.txt\r'
    sleep 1; printf 'poweroff\r'
} | timeout 30 scripts/qemu.sh -kernel build-fwcfg/spiral.elf \
        -fw_cfg "name=opt/spiral/apps,file=$TAR" \
        -display none -serial stdio -no-reboot -m 256M -nic none \
        > "$LOG" 2>&1 || true

CLEAN=$(sed -e 's/\x1b\[[0-9;]*m//g' -e 's/\r//g' "$LOG")
FAIL=0
check() {
    if printf '%s' "$CLEAN" | grep -q "$1"; then
        printf '  ok    %s\n' "$2"
    else
        printf '  FAIL  %s\n' "$2"
        FAIL=1
    fi
}

printf 'fw_cfg inbox test\n'
check 'host inbox: 1 file' 'APPS_TAR build unpacked the published tar'
check 'host-note.txt' 'guest sees the unpacked file'
check 'hello from fw_cfg' 'guest reads the published contents'
if [ "$FAIL" -ne 0 ]; then
    printf '\nguest log: %s\n' "$LOG"
    # Keep the log for diagnosis, overriding cleanup.
    cp "$LOG" /tmp/spiral-fwcfg-failed.log
    exit 1
fi
printf 'fw_cfg inbox test passed\n'
