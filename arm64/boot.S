/* Spiral OS arm64 - entry point.
 *
 * QEMU's virt machine enters with the device tree blob address in x0.  The
 * image is loaded at 0x40080000 and the 64-byte arm64 Image header's first
 * instruction branches here, at 0x40080040 (see tools/mkarm64img.py).
 */

.section .text.boot, "ax"
.global _start
_start:
    /* QEMU may enter at EL2 (virtualization=on); drop to EL1 so the rest of
     * the kernel has one exception level to reason about. */
    mrs     x5, CurrentEL
    and     x5, x5, #0xc
    cmp     x5, #0x8
    b.ne    1f

    mov     x5, #0x80000000          /* HCR_EL2.RW: EL1 is AArch64 */
    msr     hcr_el2, x5
    mrs     x5, cnthctl_el2          /* allow EL1 access to the physical timer */
    orr     x5, x5, #0x3
    msr     cnthctl_el2, x5
    msr     cntvoff_el2, xzr
    mov     x5, #0x3c5               /* EL1h, DAIF masked */
    msr     spsr_el2, x5
    adr     x5, 1f
    msr     elr_el2, x5
    eret

1:
    /* Clear BSS before using the stack, which lives at the end of BSS. */
    ldr     x5, =__bss_start
    ldr     x6, =__bss_end
2:  cmp     x5, x6
    b.hs    3f
    str     xzr, [x5], #8
    b       2b
3:
    ldr     x5, =_stack_top
    mov     sp, x5

    /* No FP/SIMD in the kernel: trap it instead of silently using it. */
    msr     cpacr_el1, xzr
    isb

    /* x0 still holds the device tree pointer from the boot loader. */
    bl      arm64_main

4:  wfi
    b       4b

.section .note.GNU-stack, "", @progbits

.section .bss
.balign 16
.global _stack_bottom
_stack_bottom:
    .skip 65536
.global _stack_top
_stack_top:
