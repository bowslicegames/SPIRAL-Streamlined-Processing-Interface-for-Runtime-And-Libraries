/* Spiral stage-1 bootloader image.
 * A 32-bit Multiboot ELF so QEMU -kernel, GRUB and firmware can load it.
 * The 64-bit kernel is embedded as the .kernel64 blob.
 */
ENTRY(_start)

SECTIONS
{
    . = 0x00100000;

    .multiboot : {
        KEEP(*(.multiboot))
    }

    /* Multiboot 2 lives in the first 32 KiB of the image, beside the
     * Multiboot 1 header, so both loaders can find their header. */
    .multiboot2 : {
        KEEP(*(.multiboot2))
    }

    .mbcopy : {
        *(.mbcopy)
    }

    .text : ALIGN(16) {
        *(.text .text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(16) {
        *(.data .data.*)
        *(.kernel64)
    }

    .bss : ALIGN(4096) {
        *(COMMON)
        *(.bss .bss.*)
    }

    _stage1_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    ASSERT(_stage1_end < 0x00200000, "stage 1 must stay inside the low 2 MiB identity map")
}
