/* Spiral OS arm64 - exception vectors.
 *
 * VBAR_EL1 points at arm64_vectors, a 2 KiB aligned table of sixteen entries,
 * each exactly 128 bytes.  A slot only stashes x0, puts the exception kind in
 * x0 and branches to the shared arm64_exception_entry; that routine saves the
 * interrupted registers, calls arm64_exception(kind, esr, elr, far, regs) and
 * returns with eret.  The save/restore sequence is deliberately outside the
 * table: it is far larger than 128 bytes, and putting it in a slot would make
 * the following entries land at the wrong offsets.
 */

.section .vectors, "ax"
.balign 2048
.global arm64_vectors
arm64_vectors:

/* kind: 0 = synchronous, 1 = IRQ, 2 = FIQ, 3 = SError */
.macro VENTRY label, kind
    .balign 128
\label:
    sub     sp, sp, #16
    str     x0, [sp]
    mov     x0, #\kind
    b       arm64_exception_entry
.endm

    VENTRY vec_cur_sp0_sync, 0
    VENTRY vec_cur_sp0_irq,  1
    VENTRY vec_cur_sp0_fiq,  2
    VENTRY vec_cur_sp0_serr, 3

    VENTRY vec_cur_spx_sync, 0
    VENTRY vec_cur_spx_irq,  1
    VENTRY vec_cur_spx_fiq,  2
    VENTRY vec_cur_spx_serr, 3

    VENTRY vec_lower_a64_sync, 0
    VENTRY vec_lower_a64_irq,  1
    VENTRY vec_lower_a64_fiq,  2
    VENTRY vec_lower_a64_serr, 3

    VENTRY vec_lower_a32_sync, 0
    VENTRY vec_lower_a32_irq,  1
    VENTRY vec_lower_a32_fiq,  2
    VENTRY vec_lower_a32_serr, 3

/* x0 = kind, [sp] = interrupted x0.  After the frame is allocated the stashed
 * value is at [sp + 256], so x0 can be restored into the register save area
 * while the kind is moved to x5 for the call. */
.balign 16
arm64_exception_entry:
    sub     sp, sp, #256
    /* Save every register except x0/x1 first; x9 is needed as a temporary to
     * recover the stashed x0, and its original value is saved at [sp, #64]. */
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    ldr     x9, [sp, #256]
    stp     x9, x1, [sp, #0]

    mov     x5, x0
    mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, far_el1
    mov     x0, x5
    mov     x4, sp
    bl      arm64_exception

    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    add     sp, sp, #256
    add     sp, sp, #16
    eret

.section .note.GNU-stack, "", @progbits
