#!/usr/bin/env python3
"""Emit a real 64-bit Mach-O executable (x86_64) using Darwin syscalls.

One __TEXT segment, LC_MAIN entry point, BSD write(4)/exit(1) syscalls with
the 0x2000000 prefix. Spiral's macho loader maps the segment and enters it
through the Darwin personality.

Usage: mkmacho.py OUTPUT
"""
import struct
import sys

VMADDR = 0x400000
CODE_OFF = 0x1000
SEGNAME = b"__TEXT\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
MSG = b"hello from a Mach-O x86_64 binary (BSD syscalls, no dyld)\n"


def build():
    code = bytearray()

    def emit(raw):
        code.extend(raw)

    emit(b"\xB8" + struct.pack("<I", 0x2000004))   # mov eax, SYS_write
    emit(b"\xBF" + struct.pack("<I", 1))           # mov edi, 1
    lea_at = len(code)
    emit(b"\x48\x8D\x35\x00\x00\x00\x00")          # lea rsi, [rip + msg]
    emit(b"\xBA" + struct.pack("<I", len(MSG)))    # mov edx, len
    emit(b"\x0F\x05")                              # syscall
    emit(b"\xB8" + struct.pack("<I", 0x2000001))   # mov eax, SYS_exit
    emit(b"\x31\xFF")                              # xor edi, edi
    emit(b"\x0F\x05")                              # syscall
    msg_off = CODE_OFF + len(code)
    disp = msg_off - (CODE_OFF + lea_at + 7)
    struct.pack_into("<i", code, lea_at + 3, disp)
    emit(MSG)

    file_size = CODE_OFF + len(code)
    vmsize = (file_size + 0xFFF) & ~0xFFF

    segment = struct.pack("<II16sQQQQIIII", 0x19, 72, SEGNAME,
                          VMADDR, vmsize, 0, file_size, 7, 5, 0, 0)
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, CODE_OFF, 0)

    header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000007, 3, 2,
                         2, len(segment) + len(lc_main), 0, 0)

    image = bytearray(header + segment + lc_main)
    image.extend(b"\x00" * (CODE_OFF - len(image)))
    image.extend(code)
    return bytes(image)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    with open(sys.argv[1], "wb") as f:
        f.write(build())
    return 0


if __name__ == "__main__":
    sys.exit(main())
