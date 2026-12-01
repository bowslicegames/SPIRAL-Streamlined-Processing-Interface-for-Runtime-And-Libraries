/* Minimal static ELF entry point: main(argc, argv) then exit(60). */
.section .text
.global _start
_start:
    xorq %rbp, %rbp
    movq (%rsp), %rdi
    leaq 8(%rsp), %rsi
    andq $-16, %rsp
    call main
    movl %eax, %edi
    movl $60, %eax
    syscall
1:  hlt
    jmp 1b

.section .note.GNU-stack,"",@progbits
