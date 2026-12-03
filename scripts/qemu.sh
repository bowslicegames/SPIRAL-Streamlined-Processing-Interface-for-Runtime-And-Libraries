#!/bin/sh
# Run QEMU from the workspace-local toolchain, with the BIOS files QEMU needs.
set -e

# A workspace-local prefix is preferred; otherwise use the system QEMU, which
# knows its own BIOS images.  This keeps the same wrapper usable on CI.
if [ -z "${QEMU_HOME:-}" ] && [ -x "$HOME/opt/qemu/usr/bin/qemu-system-x86_64" ]; then
    QEMU_HOME=$HOME/opt/qemu
fi
if [ -z "${QEMU_HOME:-}" ]; then
    QEMU=$(command -v qemu-system-x86_64 || true)
    if [ -z "$QEMU" ]; then
        echo "qemu-system-x86_64 not found in PATH" >&2
        echo "install qemu-system-x86, or set QEMU_HOME to a prefix that has" >&2
        echo "usr/bin/qemu-system-x86_64 and its BIOS images" >&2
        exit 127
    fi
    exec "$QEMU" "$@"
fi

QEMU=$QEMU_HOME/usr/bin/qemu-system-x86_64
if [ ! -x "$QEMU" ]; then
    echo "qemu-system-x86_64 not found at $QEMU" >&2
    echo "install qemu-system-x86, or set QEMU_HOME to a prefix that has" >&2
    echo "usr/bin/qemu-system-x86_64 and its BIOS images" >&2
    exit 127
fi

export LD_LIBRARY_PATH="$QEMU_HOME/usr/lib/x86_64-linux-gnu:$QEMU_HOME/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export QEMU_MODULE_DIR="$QEMU_HOME/usr/lib/x86_64-linux-gnu/qemu"

BIOS=$QEMU_HOME/bios
mkdir -p "$BIOS"
for d in "$QEMU_HOME/usr/share/qemu" "$QEMU_HOME/usr/share/seabios" "$QEMU_HOME/usr/lib/ipxe/qemu"; do
    [ -d "$d" ] || continue
    for f in "$d"/*.bin "$d"/*.rom; do
        [ -e "$f" ] || continue
        cp -n "$f" "$BIOS/" 2>/dev/null || true
    done
done
# A graphical display (VNC/sdl/gtk) also needs QEMU's keymap tables.
if [ -d "$QEMU_HOME/usr/share/qemu/keymaps" ]; then
    mkdir -p "$BIOS/keymaps"
    cp -n "$QEMU_HOME/usr/share/qemu/keymaps/"* "$BIOS/keymaps/" 2>/dev/null || true
fi

if [ ! -f "$BIOS/bios-256k.bin" ]; then
    echo "missing BIOS images under $BIOS" >&2
    exit 127
fi

exec "$QEMU" -L "$BIOS" "$@"
