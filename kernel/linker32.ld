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
    } :stage1_data

    /* Boot-information copies are NOBITS and belong with the writable data. */
    .mbcopy : {
        *(.mbcopy)
    } :stage1_data

    .bss : ALIGN(4096) {
        *(COMMON)
        *(.bss .bss.*)
    } :stage1_data

    /* Everything the running stage 1 still touches after paging is enabled
     * (its stack, page tables, GDT and the multiboot copies) must be inside
     * the low 2 MiB identity map. */
    _stage1_ram_end = .;

    /* The 64-bit kernel blob is only read by the copy loop, which runs with
     * paging off, so it may extend past the identity map.  Keeping it last
     * lets the kernel grow without moving the live stage-1 data out of the
     * mapped window. */
    .kernel64 : ALIGN(16) {
        *(.kernel64)
    } :stage1_data

    _stage1_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    ASSERT(_stage1_ram_end < 0x00200000, "stage 1 runtime data must stay inside the low 2 MiB identity map")
}
