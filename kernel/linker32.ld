/* Spiral stage-1 bootloader image.
 * A 32-bit Multiboot ELF so QEMU -kernel, GRUB and firmware can load it.
 * The 64-bit kernel is embedded as the .kernel64 blob.
 *
 * Two program headers keep the code segment non-writable: the previous
 * single-segment layout made ld flag the image as having an RWX LOAD segment.
 * Firmware and GRUB only read these segments, so this is the loader contract
 * the stage-1 image actually needs.
 */
ENTRY(_start)

PHDRS
{
    stage1_text PT_LOAD FLAGS(5);   /* PF_R | PF_X */
    stage1_data PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

SECTIONS
{
    . = 0x00100000;

    .multiboot : {
        KEEP(*(.multiboot))
    } :stage1_text

    /* Multiboot 2 lives in the first 32 KiB of the image, beside the
     * Multiboot 1 header, so both loaders can find their header. */
    .multiboot2 : {
        KEEP(*(.multiboot2))
    } :stage1_text

    .text : ALIGN(16) {
        *(.text .text.*)
    } :stage1_text

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    } :stage1_text

    .data : ALIGN(16) {
        *(.data .data.*)
        *(.kernel64)
    } :stage1_data

    /* Boot-information copies are NOBITS and belong with the writable data. */
    .mbcopy : {
        *(.mbcopy)
    } :stage1_data

    .bss : ALIGN(4096) {
        *(COMMON)
        *(.bss .bss.*)
    } :stage1_data

    _stage1_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    /* boot32.S maps two 2 MiB pages at 0..4 MiB, so the stage-1 image and
     * its bss have the whole 1..4 MiB window, not just 1..2 MiB.  The
     * embedded kernel blob grows with the kernel, and the old 2 MiB limit
     * started rejecting images that the loader maps perfectly well. */
    ASSERT(_stage1_end < 0x00400000, "stage 1 must stay inside the low 4 MiB identity map")
}
