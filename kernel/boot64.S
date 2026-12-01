/* Spiral stage-2 entry: already in 64-bit long mode with kernel mappings
 * installed by the stage-1 loader.  Zero the kernel BSS, set up a stack and
 * hand control to kmain(multiboot_magic, multiboot_info).
 */

.section .text
.code64
.global _start64
_start64:
    cli
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs

    movq $stack_top64, %rsp
    xorq %rbp, %rbp

    movl %edi, %r8d
    movl %esi, %r9d

    leaq __bss_start(%rip), %rdi
    leaq __bss_end(%rip), %rcx
    subq %rdi, %rcx
    xorl %eax, %eax
    rep stosb

    movl %r8d, %edi
    movl %r9d, %esi
    call kmain

.global arch_halt_forever
arch_halt_forever:
    cli
2:  hlt
    jmp 2b

/* void arch_load_gdt(void *gdtr); rdi = 10-byte GDTR operand */
.global arch_load_gdt
arch_load_gdt:
    lgdt (%rdi)
    pushq $0x08
    leaq 1f(%rip), %rax
    pushq %rax
    lretq
1:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    ret

.section .note.GNU-stack,"",@progbits

.section .bss
.align 16
stack_bottom64:
    .skip 131072
stack_top64:
