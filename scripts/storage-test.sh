#!/bin/sh
# Disk-backed storage regression: deep paths survive, deletions stay deleted.
# This boots the normal image twice against a fresh 32 MiB ATA disk.
set -eu

cd "$(dirname "$0")/.."
DISK=$(mktemp /tmp/spiral-storage.XXXXXX)
LOG1=$(mktemp /tmp/spiral-storage-boot1.XXXXXX)
LOG2=$(mktemp /tmp/spiral-storage-boot2.XXXXXX)
trap 'rm -f "$DISK" "$LOG1" "$LOG2"' EXIT INT TERM
truncate -s 32M "$DISK"

boot() {
    log=$1
    shift
    # The image boots in a few ms, but wait for QEMU/BIOS to get there.
    {
        sleep 4
        for command in "$@"; do
            printf '%s\n' "$command"
            sleep 1
        done
        printf 'poweroff\n'
        sleep 2
    } | timeout 25 scripts/qemu.sh -kernel build/spiral.elf \
        -drive "file=$DISK,format=raw,if=ide" -nographic -no-reboot \
        -m 256M -nic none >"$log" 2>&1
}

boot "$LOG1" \
    'mkdir -p /home/user/a/b/c/d/e/f/g/h/i' \
    'echo deep-value > /home/user/a/b/c/d/e/f/g/h/i/file.txt' \
    'app remove linux-demo' \
    'sync'
boot "$LOG2" \
    'cat /home/user/a/b/c/d/e/f/g/h/i/file.txt' \
    'ls /apps'

if ! tr -d '\r' <"$LOG2" | grep -q 'deep-value'; then
    echo 'storage test: deep path did not survive reboot' >&2
    tail -40 "$LOG2" >&2
    exit 1
fi
if tr -d '\r' <"$LOG2" | grep -q 'linux-demo'; then
    echo 'storage test: removed package reappeared after reboot' >&2
    tail -40 "$LOG2" >&2
    exit 1
fi
if grep -q 'KERNEL PANIC' "$LOG1" "$LOG2"; then
    echo 'storage test: kernel panic' >&2
    exit 1
fi
echo 'STORAGE: PASS (deep path persisted, removal survived reboot)'
