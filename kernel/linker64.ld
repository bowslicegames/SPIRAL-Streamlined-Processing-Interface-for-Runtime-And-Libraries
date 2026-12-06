/* Spiral 64-bit kernel image.
 * Linked at 16 MiB, inside the identity window installed by stage 1.
 * User programs get the 4 MiB..2 GiB range, so they keep their native
 * Linux/Windows/Mach-O link addresses.
 *
 * Three program headers, one per permission class: executable code (R+X),
 * read-only data (R, NX) and writable data plus bss (RW, NX).  paging.c
 * splits the kernel's 2 MiB identity pages into 4 KiB pages and applies
 * exactly these permissions, so a wild kernel pointer cannot rewrite code or
 * execute the heap.
 */
ENTRY(_start64)

PHDRS
{
    text   PT_LOAD FLAGS(5);   /* PF_R | PF_X */
    rodata PT_LOAD FLAGS(4);   /* PF_R        */
    data   PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

SECTIONS
{
    . = 0x01000000;

    .text : ALIGN(4096) {
        _kernel_text_start = .;
        *(.text .text.*)
        . = ALIGN(4096);
        _kernel_text_end = .;
    } :text

    .rodata : ALIGN(4096) {
        _kernel_rodata_start = .;
        *(.rodata .rodata.*)
        /* The installed-disk boot chain is embedded read-only data.  Without
         * an explicit placement the linker makes them orphans and drops them
         * into .bss, where the boot zeroing erases them. */
        *(.bootmbr .bootmenu .bootshim)
        . = ALIGN(4096);
        _kernel_rodata_end = .;
    } :rodata

    .data : ALIGN(4096) {
        _kernel_data_start = .;
        *(.data .data.*)
    } :data

    /* The file image ends at the last byte with contents, not at the end of
     * .bss.  The installer writes this range to an installed disk. */
    _kernel_file_end = .;

    .bss : ALIGN(4096) {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        . = ALIGN(4096);
        __bss_end = .;
    } :data

    _kernel_data_end = .;
    _kernel64_start = 0x01000000;
    _kernel64_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }

    ASSERT(_kernel64_end <= 0x04000000, "kernel image exceeds the 16..64 MiB identity window")
}
