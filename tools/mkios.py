#!/usr/bin/env python3
"""Emit a real arm64 Mach-O executable header, as an iOS app binary would be.

Spiral has no ARM64 application loader, so this image exists to exercise the
*inspection* path honestly: `file`, `compat` and `app install` must classify it
as Mach-O arm64 and say it cannot run it.  It is never entered.

Usage: mkios.py OUTPUT
"""
import struct
import sys

VMADDR = 0x100000000
CODE_OFF = 0x1000
SEGNAME = b"__TEXT\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
MSG = b"arm64 mach-o: inspected by Spiral, not executed\n"
ARM64_RET = b"\xC0\x03\x5F\xD6"          # ret


def build():
    code = bytearray(ARM64_RET)
    msg_off = CODE_OFF + len(code)
    # adr x1, msg ; mov x0, #1 ; mov x16, #4 ; svc #0x80 ; mov x0, #0 ; svc
    delta = msg_off - CODE_OFF
    code.extend(struct.pack("<I", 0x10000001))            # adr x1, +4
    code.extend(struct.pack("<I", 0xD2800020))            # mov x0, #1
    code.extend(struct.pack("<I", 0xD2800080))            # mov x16, #4 (write)
    code.extend(struct.pack("<I", 0xD4001001))            # svc #0x80
    code.extend(MSG)
    _ = delta

    file_size = CODE_OFF + len(code)
    vmsize = (file_size + 0xFFF) & ~0xFFF

    segment = struct.pack("<II16sQQQQIIII", 0x19, 72, SEGNAME,
                          VMADDR, vmsize, 0, file_size, 7, 5, 0, 0)
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, CODE_OFF, 0)

    # CPU_TYPE_ARM64 | CPU_SUBTYPE_ARM64_ALL, MH_EXECUTE
    header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2,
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
