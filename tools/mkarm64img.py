#!/usr/bin/env python3
"""Wrap a flat aarch64 kernel in the arm64 Linux Image header.

QEMU's virt machine understands the arm64 Image format: a 64-byte header whose
first instruction branches to the real entry point, followed by the kernel.
The header carries the effective memory image size and the "ARM\\x64" magic
(offset 56), which tells the loader that text_offset and image_size are present.
The image size cannot be derived from the flat binary: it must include BSS and
the stack, so the caller passes _kernel_end - the load address.

The kernel is linked at 0x40080040, while QEMU loads this image at 0x40080000,
so code0 is a branch over the header to the entry point.  The resulting file is
a raw .img: boot it with -kernel, or write it to media behind an arm64 loader.
"""

import argparse
import struct
import sys

HEADER_SIZE = 64
IMAGE_MAGIC = 0x644D5241  # "ARM\x64", little endian
BRANCH_OVER_HEADER = 0x14000010  # b #0x40
# The conventional 0x80000 offset from RAM base.  This is not cosmetic: QEMU's
# arm64 loader treats a text_offset below its 4 KiB bootloader page as an
# offset from a 2 MiB boundary and would load the image at RAM base + 2 MiB,
# where every absolute pointer in a kernel linked at 0x40080040 would be wrong.
TEXT_OFFSET = 0x80000
MAX_IMAGE_SIZE = 512 * 1024 * 1024


def build_header(body_size: int, image_size: int) -> bytes:
    return struct.pack(
        "<IIQQQQQQII",
        BRANCH_OVER_HEADER,  # code0
        0,                   # code1
        TEXT_OFFSET,         # load 0x80000 past RAM base, i.e. 0x40080000
        image_size,          # effective memory image size, BSS/stack included
        0,                   # flags: little endian, 4 KiB pages
        0, 0, 0,             # res2, res3, res4
        IMAGE_MAGIC,
        0,                   # res5
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image-size", type=lambda s: int(s, 0), required=True,
                        help="effective memory image size in bytes, including BSS "
                             "(_kernel_end - 0x40080000)")
    parser.add_argument("input", help="flat kernel binary")
    parser.add_argument("output", help="arm64 image to write")
    args = parser.parse_args()

    with open(args.input, "rb") as f:
        body = f.read()

    if not body:
        print("mkarm64img: input is empty", file=sys.stderr)
        return 1
    if len(body) + HEADER_SIZE > MAX_IMAGE_SIZE:
        print("mkarm64img: input is larger than the 512 MiB image limit", file=sys.stderr)
        return 1
    if args.image_size < HEADER_SIZE + len(body):
        print("mkarm64img: --image-size %d is smaller than the %d-byte file"
              % (args.image_size, HEADER_SIZE + len(body)), file=sys.stderr)
        return 1
    if args.image_size > MAX_IMAGE_SIZE:
        print("mkarm64img: --image-size is larger than the 512 MiB image limit",
              file=sys.stderr)
        return 1

    header = build_header(len(body), args.image_size)
    assert len(header) == HEADER_SIZE

    with open(args.output, "wb") as f:
        f.write(header)
        f.write(body)

    print("arm64 image: header 64 bytes + kernel %d bytes = %d bytes, image_size %d"
          % (len(body), len(header) + len(body), args.image_size))
    return 0


if __name__ == "__main__":
    sys.exit(main())
