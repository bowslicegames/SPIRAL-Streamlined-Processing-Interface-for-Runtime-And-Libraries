/* Spiral stage-1 bootloader (32-bit Multiboot 1).
 *
 * Firmware/GRUB/QEMU hand us 32-bit protected mode with paging off.  This
 * loader relocates the embedded 64-bit kernel image to its link address
 * (16 MiB), builds the bootstrap page tables, turns on PAE + long mode and
 * jumps into the 64-bit entry point with the Multiboot registers intact.
 *
 * Keeping stage 1 a 32-bit ELF is what makes the image bootable by QEMU's
 * -kernel loader, GRUB, and any Multiboot-compliant firmware.
 */
.set MB_MAGIC,    0x1BADB002
.set MB_FLAGS,    0x00000003
.set MB_CHECKSUM, -(MB_MAGIC + MB_FLAGS)
.set KERNEL64_ADDR, 0x01000000

.section .multiboot, "a"
.align 4
.long MB_MAGIC
.long MB_FLAGS
.long MB_CHECKSUM

.section .bss
.align 16
stack_bottom:
    .skip 32768
stack_top:

.align 4096
boot_pml4: .skip 4096
boot_pdpt: .skip 4096
boot_pd:   .skip 4096

mb_magic32: .skip 4
mb_info32:  .skip 4

.section .data
.align 8
gdt64:
    .quad 0x0000000000000000      /* 0x00 null                */
    .quad 0x00af9a000000ffff      /* 0x08 kernel code         */
    .quad 0x00cf92000000ffff      /* 0x10 kernel data         */
    .quad 0x00cff2000000ffff      /* 0x18 user data (RPL 3)   */
    .quad 0x00affa000000ffff      /* 0x20 user code (RPL 3)   */
    .quad 0x0000000000000000      /* 0x28 TSS low  (patched)  */
    .quad 0x0000000000000000      /* 0x30 TSS high (patched)  */
gdt64_end:
.align 8
gdt64_ptr:
    .word gdt64_end - gdt64 - 1
    .long gdt64

.section .text
.code32
.global _start
_start:
    cli
    movl %eax, mb_magic32
    movl %ebx, mb_info32
    movl $stack_top, %esp
    xorl %ebp, %ebp

    /* Relocate the 64-bit kernel blob to its link address. */
    movl $_binary_kernel64_bin_start, %esi
    movl $_binary_kernel64_bin_end, %ecx
    subl %esi, %ecx
    movl $KERNEL64_ADDR, %edi
    rep movsb

    /* Zero the bootstrap page tables. */
    movl $boot_pml4, %edi
    xorl %eax, %eax
    movl $(3 * 1024), %ecx
    rep stosl

    /* PML4[0] -> PDPT, PDPT[0] -> PD */
    movl $boot_pdpt, %eax
    orl  $7, %eax          /* P|RW|US: user leaves live below */
    movl %eax, boot_pml4
    movl $boot_pd, %eax
    orl  $7, %eax
    movl %eax, boot_pdpt

    /* Identity map 0..2 MiB (VGA + low memory) and 16..64 MiB (kernel). */
    movl $0x00000083, boot_pd
    movl $0x00200083, boot_pd + 8
    movl $8, %ecx
    movl $0x01000083, %eax
1:
    movl %eax, boot_pd(,%ecx,8)
    addl $0x00200000, %eax
    incl %ecx
    cmpl $32, %ecx
    jl   1b

    movl %cr4, %eax
    orl  $0x20, %eax              /* PAE */
    movl %eax, %cr4

    movl $boot_pml4, %eax
    movl %eax, %cr3

    movl $0xC0000080, %ecx
    rdmsr
    orl  $0x00000100, %eax        /* LME */
    orl  $0x00000800, %eax        /* NXE */
    wrmsr

    movl %cr0, %eax
    orl  $0x80000000, %eax        /* PG */
    movl %eax, %cr0

    lgdt gdt64_ptr

    movl mb_magic32, %edi
    movl mb_info32, %esi
    ljmp $0x08, $KERNEL64_ADDR
