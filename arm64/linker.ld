/* Spiral OS arm64 kernel image.
 *
 * QEMU virt loads the image at 0x40080000.  The first 64 bytes are the arm64
 * Image header written by tools/mkarm64img.py (a branch to _start, the image
 * size and the "ARM\x64" magic); executable code therefore starts at
 * 0x40080040.  The exception vector table needs 2 KiB alignment, so it lives in
 * its own output section instead of forcing the whole text segment to 2 KiB
 * alignment and moving _start away from the header's branch target.
 *
 * The whole image, including BSS, must stay inside the single 2 MiB block that
 * mmu_init() splits into 4 KiB pages.
 */
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FLAGS(5);   /* PF_R | PF_X */
    rodata PT_LOAD FLAGS(4);   /* PF_R        */
    data   PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

SECTIONS
{
    . = 0x40080040;

    .text : {
        _text_start = .;
        KEEP(*(.text.boot))
        *(.text .text.*)
    } :text

    .vectors : ALIGN(2048) {
        KEEP(*(.vectors))
    } :text

    . = ALIGN(4096);
    _text_end = .;

    .rodata : ALIGN(4096) {
        _rodata_start = .;
        *(.rodata .rodata.*)
        . = ALIGN(4096);
        _rodata_end = .;
    } :rodata

    .data : ALIGN(4096) {
        _data_start = .;
        *(.data .data.*)
    } :data

    .bss : ALIGN(4096) {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        . = ALIGN(4096);
        __bss_end = .;
    } :data

    _kernel_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    ASSERT(_kernel_end <= 0x40200000, "arm64 kernel image does not fit in its 2 MiB mapping")
}
