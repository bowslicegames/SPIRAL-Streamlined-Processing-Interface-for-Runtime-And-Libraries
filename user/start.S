/* Minimal static ELF entry point: main(argc, argv) then exit(60).
 *
 * User programs are built with -fstack-protector-strong and a global canary,
 * because they have no libc and no TLS block.  _start seeds the guard from
 * getrandom(2) before main runs; if the syscall is unavailable the constant
 * below remains, which still catches a sequential overwrite.
 */
.section .data
.align 8
.global __stack_chk_guard
__stack_chk_guard:
    .quad 0x9E3779B97F4A7C00

.section .rodata
2:  .ascii "stack smashing detected\n"
    .set smashing_len, . - 2b

.section .text
.global _start
_start:
    xorq %rbp, %rbp
    /* getrandom(&__stack_chk_guard, 8, 0) */
    movl $318, %eax
    leaq __stack_chk_guard(%rip), %rdi
    movl $8, %esi
    xorl %edx, %edx
    syscall
    movq (%rsp), %rdi
    leaq 8(%rsp), %rsi
    andq $-16, %rsp
    call main
    movl %eax, %edi
    movl $60, %eax
    syscall
1:  hlt
    jmp 1b

/* Called by the compiler when a frame's canary was overwritten.  Report it on
 * stderr and exit 139 (128 + SIGSEGV), the same status a fault produces, so a
 * stack smash cannot be mistaken for success. */
.global __stack_chk_fail
__stack_chk_fail:
    movl $1, %eax               /* write */
    movl $2, %edi               /* stderr */
    leaq 2b(%rip), %rsi
    movl $smashing_len, %edx
    syscall
    movl $139, %edi
    movl $60, %eax              /* exit */
    syscall
3:  hlt
    jmp 3b

.section .note.GNU-stack,"",@progbits
