/* Spiral stage-1 bootloader (32-bit Multiboot 1 + Multiboot 2).
 *
 * The image carries both headers, so the same ELF boots under:
 *
 *   Multiboot 1  QEMU -kernel, GRUB's `multiboot`, BIOS and CSM loaders
 *   Multiboot 2  GRUB's `multiboot2`, including GRUB's UEFI build, whose
 *                framebuffer tag is the only display path on UEFI machines
 *
 * Firmware/GRUB/QEMU hand us 32-bit protected mode with paging off.  This
 * loader copies the boot information structure into its own low buffer (so
 * the 64-bit kernel can read it without mapping firmware memory), relocates
 * the embedded 64-bit kernel to its link address (16 MiB), builds the
 * bootstrap page tables, turns on PAE + long mode and jumps to the 64-bit
 * entry with the Multiboot registers intact.
 */
.set MB_MAGIC,      0x1BADB002
.set MB_FLAGS,      0x00000003
.set MB_CHECKSUM,   -(MB_MAGIC + MB_FLAGS)
.set MB1_BOOT_MAGIC, 0x2BADB002
.set MB2_BOOT_MAGIC, 0x36D76289
.set MB2_MAGIC,      0xE85250D6
.set MB1_COPY_SIZE,  128
.set MB2_COPY_MAX,   65536
.set KERNEL64_ADDR,  0x01000000

/* ------------------------------------------------------------------ headers */

.section .multiboot, "a"
.align 4
.long MB_MAGIC
.long MB_FLAGS
.long MB_CHECKSUM

.section .multiboot2, "a"
.align 8
mb2_start:
    .long MB2_MAGIC
    .long 0                         /* i386 protected-mode entry */
    .long mb2_end - mb2_start
    .long -(MB2_MAGIC + 0 + (mb2_end - mb2_start))

    /* Information request: loader name, memory map, framebuffer and both
     * ACPI RSDP tags.  Without this request GRUB supplies no framebuffer. */
    .align 8
    .short 1
    .short 0
    .long 28
    .long 1                         /* boot loader name      */
    .long 6                         /* memory map            */
    .long 8                         /* framebuffer           */
    .long 14                        /* ACPI old RSDP         */
    .long 15                        /* ACPI new XSDP         */

    /* 32-bit entry address (required for a 32-bit ELF). */
    .align 8
    .short 3
    .short 0
    .long 12
    .long _start

    .align 8
    .short 0
    .short 0
    .long 8
mb2_end:

/* Boot-information copies live in NOBITS storage, so they cost no bytes in
 * the image and are zeroed by the loader. */
.section .mbcopy, "aw", @nobits
.align 16
mb1_copy: .skip MB1_COPY_SIZE
mb2_copy: .skip MB2_COPY_MAX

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

    /* Multiboot 2: copy the complete tag tree.  Every string and array the
     * kernel reads is inline in the tags, so the copy is self-contained and
     * the kernel never has to touch firmware memory. */
    cmpl $MB2_BOOT_MAGIC, %eax
    jne .Lboot1_copy
    testl %ebx, %ebx
    jz .Lboot_copy_done
    movl (%ebx), %ecx
    testl %ecx, %ecx
    jz .Lboot_copy_done
    cmpl $MB2_COPY_MAX, %ecx
    jbe 1f
    movl $MB2_COPY_MAX, %ecx
1:  movl %ebx, %esi
    movl $mb2_copy, %edi
    rep movsb
    movl $mb2_copy, mb_info32

.Lboot1_copy:
    cmpl $MB1_BOOT_MAGIC, %eax
    jne .Lboot_copy_done
    testl %ebx, %ebx
    jz .Lboot_copy_done
    movl %ebx, %esi
    movl $mb1_copy, %edi
    movl $MB1_COPY_SIZE, %ecx
    rep movsb
    movl $mb1_copy, mb_info32

.Lboot_copy_done:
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
    orl  $7, %eax          /* P|RW|US: user pages live below */
    movl %eax, boot_pml4
    movl $boot_pd, %eax
    orl  $7, %eax
    movl %eax, boot_pdpt

    /* Identity map 0..2 MiB (VGA + low memory) and 16..64 MiB (kernel). */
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
