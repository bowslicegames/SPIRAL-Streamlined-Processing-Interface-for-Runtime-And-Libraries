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

    ASSERT(_stage1_end < 0x01000000, "stage 1 must stay below the 16 MiB kernel address")
}
