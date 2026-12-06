/* Spiral stage-3 boot shim (32-bit, linked at 1 MiB).
 *
 * Stage 2 has already copied the 64-bit kernel to its link address (16 MiB)
 * and enters here in 32-bit protected mode with the multiboot registers in
 * EAX/EBX.  This builds the same bootstrap page tables the ISO's stage 1
 * builds - 0..2 MiB for this shim, 16..64 MiB for the kernel - turns on PAE,
 * long mode and NX, and jumps to the kernel entry.
 *
 * It exists so the installed disk does not need the ISO's stage 1 (with its
 * Multiboot headers and embedded kernel blob) to be present on the disk.
 */
.set KERNEL64_ADDR, 0x01000000

.section .text
.code32
.globl _shim_start
_shim_start:
    cli
    movl %eax, saved_magic
    movl %ebx, saved_info
    movl $stack_top, %esp
    xorl %ebp, %ebp

    movl $boot_pml4, %edi
    xorl %eax, %eax
    movl $(3 * 1024), %ecx
    rep stosl

    movl $boot_pdpt, %eax
    orl  $7, %eax
    movl %eax, boot_pml4
    movl $boot_pd, %eax
    orl  $7, %eax
    movl %eax, boot_pdpt

    /* 0..2 MiB identity, then 16..64 MiB for the kernel. */
    movl $0x00000083, boot_pd
    movl $0x00200083, boot_pd + 8
    movl $8, %ecx
    movl $0x01000083, %eax
1:  movl %eax, boot_pd(,%ecx,8)
    addl $0x00200000, %eax
    incl %ecx
    cmpl $32, %ecx
    jl   1b

    movl %cr4, %eax
    orl  $0x20, %eax                   /* PAE */
    movl %eax, %cr4
    movl $boot_pml4, %eax
    movl %eax, %cr3

    movl $0xC0000080, %ecx
    rdmsr
    orl  $0x00000100, %eax             /* LME */
    orl  $0x00000800, %eax             /* NXE */
    wrmsr

    movl %cr0, %eax
    orl  $0x80000000, %eax             /* PG */
    movl %eax, %cr0

    lgdt gdt64_ptr
    movl saved_magic, %edi
    movl saved_info, %esi
    ljmp $0x08, $KERNEL64_ADDR

.section .data
.align 8
saved_magic: .long 0
saved_info:  .long 0
gdt64:
    .quad 0x0000000000000000
    .quad 0x00af9a000000ffff           /* 0x08: 64-bit code */
    .quad 0x00cf92000000ffff           /* 0x10: data */
gdt64_end:
gdt64_ptr:
    .word gdt64_end-gdt64-1
    .long gdt64

.section .bss
.align 16
stack_bottom:
    .skip 8192
stack_top:
.align 4096
boot_pml4: .skip 4096
boot_pdpt: .skip 4096
boot_pd:   .skip 4096
