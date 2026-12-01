/* Spiral 64-bit kernel image.
 * Linked at 16 MiB, inside the identity window installed by stage 1.
 * User programs get the 4 MiB..2 GiB range, so they keep their native
 * Linux/Windows/Mach-O link addresses.
 */
ENTRY(_start64)

SECTIONS
{
    . = 0x01000000;

    .text : ALIGN(4096) {
        *(.text .text.*)
    }

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(4096) {
        *(.data .data.*)
    }

    .bss : ALIGN(4096) {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        . = ALIGN(4096);
        __bss_end = .;
    }

    _kernel64_start = 0x01000000;
    _kernel64_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    ASSERT(_kernel64_end <= 0x04000000, "kernel image exceeds the 16..64 MiB identity window")
}
