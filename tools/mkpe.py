#!/usr/bin/env python3
"""Emit a real PE32+ console executable (x86_64) with an import table.

The image imports GetStdHandle, WriteFile and ExitProcess from kernel32.
Spiral's PE loader maps the sections, binds those imports to user-mode
thunks that trap into the Win32 personality, and enters the program in ring 3.

Usage: mkpe.py OUTPUT
"""
import struct
import sys

IMAGE_BASE = 0x400000
TEXT_RVA = 0x1000
RDATA_RVA = 0x2000
MSG_RVA = 0x2000
IAT_RVA = 0x2100
ILT_RVA = 0x2140
IMP_RVA = 0x2180
DLL_RVA = 0x2200
HN_RVA = 0x2220

MSG = b"hello from a Windows PE32+ binary (imports bound by Spiral)\r\n"
APIS = ["GetStdHandle", "WriteFile", "ExitProcess"]

FILE_ALIGN = 0x200
SECTION_ALIGN = 0x1000


def build():
    hints = {}
    rva = HN_RVA
    for name in APIS:
        hints[name] = rva
        rva += 2 + len(name.encode()) + 1
        rva = (rva + 1) & ~1

    # ---- .text -----------------------------------------------------------
    code = bytearray()

    def emit(raw):
        code.extend(raw)

    def call_iat(target_rva, opcode=b"\xFF\x15"):
        start = len(code)
        code.extend(opcode + b"\x00\x00\x00\x00")
        next_rva = TEXT_RVA + len(code)
        struct.pack_into("<i", code, start + len(opcode), target_rva - next_rva)

    emit(b"\x48\x83\xEC\x28")                 # sub rsp, 0x28 (shadow space)
    emit(b"\xB9" + struct.pack("<i", -11))    # mov ecx, STD_OUTPUT_HANDLE
    call_iat(IAT_RVA)                         # GetStdHandle
    emit(b"\x48\x89\xC1")                     # mov rcx, rax
    start = len(code)
    emit(b"\x48\x8D\x15\x00\x00\x00\x00")     # lea rdx, [rip + msg]
    next_rva = TEXT_RVA + len(code)
    struct.pack_into("<i", code, start + 3, MSG_RVA - next_rva)
    emit(b"\x41\xB8" + struct.pack("<I", len(MSG)))  # mov r8d, len
    emit(b"\x45\x31\xC9")                     # xor r9d, r9d
    call_iat(IAT_RVA + 8)                     # WriteFile
    emit(b"\x31\xC9")                         # xor ecx, ecx
    call_iat(IAT_RVA + 16)                    # ExitProcess
    emit(b"\xEB\xFE")                         # jmp $
    code.extend(b"\x90" * (0x200 - len(code)))

    # ---- .rdata ----------------------------------------------------------
    rdata = bytearray(0x400)
    rdata[0:len(MSG)] = MSG

    for i, name in enumerate(APIS):
        struct.pack_into("<Q", rdata, IAT_RVA - RDATA_RVA + i * 8, hints[name])
        struct.pack_into("<Q", rdata, ILT_RVA - RDATA_RVA + i * 8, hints[name])

    struct.pack_into("<IIIII", rdata, IMP_RVA - RDATA_RVA,
                     ILT_RVA, 0, 0, DLL_RVA, IAT_RVA)
    # second descriptor stays all-zero (terminator)

    dll = b"kernel32.dll\x00"
    rdata[DLL_RVA - RDATA_RVA:DLL_RVA - RDATA_RVA + len(dll)] = dll

    for name, name_rva in hints.items():
        off = name_rva - RDATA_RVA
        struct.pack_into("<H", rdata, off, 0)
        encoded = name.encode()
        rdata[off + 2:off + 2 + len(encoded)] = encoded
        rdata[off + 2 + len(encoded)] = 0

    # ---- headers ---------------------------------------------------------
    headers = bytearray(FILE_ALIGN)
    headers[0:2] = b"MZ"
    struct.pack_into("<I", headers, 0x3C, 0x80)
    headers[0x80:0x84] = b"PE\x00\x00"

    coff = struct.pack("<HHIIIHH", 0x8664, 2, 0, 0, 0, 0xF0, 0x0022)
    headers[0x84:0x84 + 20] = coff

    opt = bytearray(0xF0)
    struct.pack_into("<HBBIIIII", opt, 0, 0x20B, 14, 0,
                     0x200, 0x400, 0, 0x1000, 0x1000)
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<II", opt, 32, SECTION_ALIGN, FILE_ALIGN)
    struct.pack_into("<HHHHHH", opt, 40, 6, 0, 0, 0, 6, 0)
    struct.pack_into("<I", opt, 52, 0)
    struct.pack_into("<III", opt, 56, 0x3000, FILE_ALIGN, 0)
    struct.pack_into("<HH", opt, 68, 3, 0)     # console subsystem
    struct.pack_into("<QQQQ", opt, 72, 0x100000, 0x1000, 0x100000, 0x1000)
    struct.pack_into("<II", opt, 104, 0, 16)
    struct.pack_into("<II", opt, 112 + 1 * 8, IMP_RVA, 40)  # import directory
    headers[0x98:0x98 + 0xF0] = opt

    def section(name, vsize, vaddr, rawsize, rawptr, chars):
        return struct.pack("<8sIIIIIIHHI", name.ljust(8, b"\x00")[:8],
                           vsize, vaddr, rawsize, rawptr, 0, 0, 0, 0, chars)

    table = section(b".text", 0x200, TEXT_RVA, 0x200, FILE_ALIGN, 0x60000020)
    table += section(b".rdata", 0x400, RDATA_RVA, 0x400, 0x400, 0x40000040)
    headers[0x188:0x188 + len(table)] = table

    return bytes(headers) + bytes(code) + bytes(rdata)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    with open(sys.argv[1], "wb") as f:
        f.write(build())
    return 0


if __name__ == "__main__":
    sys.exit(main())
