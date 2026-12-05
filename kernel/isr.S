/* Spiral interrupt entry stubs and ring-3 entry.
 *
 * Every stub normalises the stack to:
 *      [vector][error] [15 saved GPRs] [rip][cs][rflags][rsp][ss]
 * which is the regs_t layout the C dispatcher expects.
 */

.section .text
.code64

.macro ISR_NOERR num
.global isr_\num
isr_\num:
    pushq $0
    pushq $\num
    jmp isr_common
.endm

.macro ISR_ERR num
.global isr_\num
isr_\num:
    pushq $\num
    jmp isr_common
.endm

/* Vectors without a CPU-pushed error code. */
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

/* PIC vectors */
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 34
ISR_NOERR 35
ISR_NOERR 36
ISR_NOERR 37
ISR_NOERR 38
ISR_NOERR 39
ISR_NOERR 40
ISR_NOERR 41
ISR_NOERR 42
ISR_NOERR 43
ISR_NOERR 44
ISR_NOERR 45
ISR_NOERR 46
ISR_NOERR 47

/* int 0x80 syscall gate */
ISR_NOERR 128

/* inter-processor interrupt */
ISR_NOERR 240

isr_common:
    cld
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, %rdi
    call isr_dispatch

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp
    iretq

/* ------------------------------------------------------------- ring 3 */
/* void arch_enter_user(uint64_t entry, uint64_t user_rsp, uint64_t kernel_rsp) */
.global arch_enter_user
arch_enter_user:
    cli
    movq %rdx, %rsp          /* own stack: never clobber the caller's frame */
    movw $0x1b, %ax          /* user data selector (RPL 3) */
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs

    pushq $0x1b              /* ss     */
    pushq %rsi               /* rsp    */
    pushq $0x202             /* rflags (IF set) */
    pushq $0x23              /* cs (RPL 3) */
    pushq %rdi               /* rip    */

    xorl %eax, %eax
    xorl %ebx, %ebx
    xorl %ecx, %ecx
    xorl %edx, %edx
    xorl %esi, %esi
    xorl %edi, %edi
    xorl %ebp, %ebp
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    xorl %r10d, %r10d
    xorl %r11d, %r11d
    xorl %r12d, %r12d
    xorl %r13d, %r13d
    xorl %r14d, %r14d
    xorl %r15d, %r15d
    iretq

/* void arch_resume(regs_t *tf): restore a saved process frame and iret. */
.global arch_resume
arch_resume:
    movq %rdi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp
    iretq

/* --------------------------------------------------------- stub table */
.section .rodata
.align 8
.global isr_spurious
isr_spurious:
    iretq

.global isr_stub_table
isr_stub_table:
    .quad isr_0,  isr_1,  isr_2,  isr_3,  isr_4,  isr_5,  isr_6,  isr_7
    .quad isr_8,  isr_9,  isr_10, isr_11, isr_12, isr_13, isr_14, isr_15
    .quad isr_16, isr_17, isr_18, isr_19, isr_20, isr_21, isr_22, isr_23
    .quad isr_24, isr_25, isr_26, isr_27, isr_28, isr_29, isr_30, isr_31
    .quad isr_32, isr_33, isr_34, isr_35, isr_36, isr_37, isr_38, isr_39
    .quad isr_40, isr_41, isr_42, isr_43, isr_44, isr_45, isr_46, isr_47
    .quad isr_128
    .quad isr_240

/* Everything below is code again.  Without this the ring-3 entry, resume,
 * syscall and kernel-thread stubs were assembled into .rodata, which only
 * worked because the bootstrap map made every kernel page executable; the
 * W^X page tables now refuse to execute read-only data. */
.section .text


/* ------------------------------------------------------ SYSCALL instruction */
.global syscall_entry
syscall_entry:
    movq %r10, syscall_entry_r10(%rip)
    movq syscall_user_rsp_slot(%rip), %r10
    movq %rsp, (%r10)
    movq syscall_entry_r10(%rip), %r10
    movq syscall_stack_ptr(%rip), %rsp

    pushq %rax            /* syscall number / return value */
    pushq %rcx            /* user rip */
    pushq %r11            /* user rflags */
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, %rdi
    movq syscall_user_rsp_slot(%rip), %rax
    movq (%rax), %rsi
    cld
    call syscall_dispatch_frame

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popq %r10
    popq %r9
    popq %r8
    popq %rdx
    popq %rsi
    popq %rdi
    popq %r11
    popq %rcx
    popq %rax
    movq syscall_user_rsp_slot(%rip), %r10
    movq (%r10), %rsp
    sysretq

/* ---------------------------------------------------- kernel threads */
/* Entered by cpu_longland() for a new kernel thread.  rbx carries the
 * function and r12 its argument (set by kthread_create). */
.global kthread_entry
kthread_entry:
    movq %rbx, %rdi
    movq %r12, %rsi
    call kthread_body
    call kthread_exit
    hlt

/* ------------------------------------------------------- kernel context */
/* int cpu_saveland(kernel_ctx_t *ctx) */
.global cpu_saveland
cpu_saveland:
    movq (%rsp), %rax        /* resume RIP, kept in the context itself so a */
    movq %rax, 56(%rdi)      /* later call push cannot clobber it           */
    leaq 8(%rsp), %rax       /* stack as it is right after ret              */
    movq %rax, 0(%rdi)
    movq %rbx, 8(%rdi)
    movq %rbp, 16(%rdi)
    movq %r12, 24(%rdi)
    movq %r13, 32(%rdi)
    movq %r14, 40(%rdi)
    movq %r15, 48(%rdi)
    xorl %eax, %eax
    ret

/* void cpu_longland(kernel_ctx_t *ctx) */
.global cpu_longland
cpu_longland:
    movq 56(%rdi), %rcx
    movq 0(%rdi), %rsp
    movq 8(%rdi), %rbx
    movq 16(%rdi), %rbp
    movq 24(%rdi), %r12
    movq 32(%rdi), %r13
    movq 40(%rdi), %r14
    movq 48(%rdi), %r15
    movl $1, %eax
    jmp *%rcx

.section .bss
.align 8
syscall_entry_r10:
    .skip 8

.section .note.GNU-stack,"",@progbits

/* ------------------------------------------------------------ AP startup */
/* Real-mode entry copied to 0x8000 by smp_boot().  The SIPI vector selects
 * 0x8000 and the AP starts with CS base 0x8000, IP 0.  Absolute operands are
 * fixed low-memory addresses; the two far jumps are patched after the copy,
 * because the blob is linked at its kernel address but runs at 0x8000. */
.section .text.smp_tramp,"ax"
.code16
.global smp_tramp_start
smp_tramp_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    .byte 0x0f, 0x01, 0x16           /* lgdt [0x8F80], 16-bit disp */
    .word 0x8F80
    movl %cr0, %eax
    orl  $0x00000001, %eax           /* PE */
    movl %eax, %cr0
    .byte 0x66, 0xEA                 /* ljmp $0x08, pm32 */
.global smp_patch_pm32
smp_patch_pm32:
    .long 0
    .word 0x08

.code32
.global smp_pm32
smp_pm32:
    movl $0x7000, %esp               /* low-memory stack until paging is on */
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movl %cr4, %eax
    orl  $0x00000020, %eax           /* PAE */
    movl %eax, %cr4
    movl 0x00008F00, %eax            /* kernel PML4 */
    movl %eax, %cr3
    movl $0xC0000080, %ecx
    rdmsr
    xorl %edx, %edx
    orl  $0x00000100, %eax           /* LME */
    wrmsr
    movl %cr0, %eax
    orl  $0x80000000, %eax           /* PG: long mode active */
    movl %eax, %cr0
    movl 0x00008F08, %esp            /* this CPU's kernel stack */
    movl 0x00008F10, %edi            /* CPU index */
    movl 0x00008F18, %ebx            /* C entry */
    .byte 0xEA                       /* ljmp $0x18, lm64 */
.global smp_patch_lm64
smp_patch_lm64:
    .long 0
    .word 0x18

.code64
.global smp_lm64
smp_lm64:
    movl $0xC0000080, %ecx
    rdmsr
    orl  $0x00000800, %eax           /* NXE now that long mode is active */
    wrmsr
    movw $0x20, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movl %ebx, %eax
    call *%rax
1:  cli
    hlt
    jmp 1b
.global smp_tramp_end
smp_tramp_end:
