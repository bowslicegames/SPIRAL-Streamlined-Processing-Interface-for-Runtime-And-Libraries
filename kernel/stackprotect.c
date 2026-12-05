/* Spiral - stack canaries for kernel code
 *
 * The kernel is built with -fstack-protector-strong and
 * -mstack-protector-guard=global, so a protected function loads its canary
 * from this symbol instead of %fs:0x28.  Spiral does not maintain a per-CPU
 * TLS block in kernel mode, so a global guard is the honest choice: one load,
 * no hidden segment state, and it works on the bootstrap CPU and (later) on
 * application processors without a per-CPU offset.
 *
 * The guard is seeded at the top of kmain(), before the first protected
 * frame.  CPUID feature flags are not available until arch_init(), so early
 * boot uses arch_random_u64()'s TSC-mixed fallback; the guard lives in
 * supervisor-only .bss and is never exposed to user mode.  Its low byte is
 * zero, as in glibc, so a string copy that stops at NUL cannot reproduce it
 * byte for byte.
 */
#include "kernel.h"

uintptr_t __stack_chk_guard;
static bool canary_ready;

bool stackprotect_ready(void) { return canary_ready; }

uintptr_t stackprotect_guard(void) { return __stack_chk_guard; }

/* The prologue of this function runs before the guard it installs, so its own
 * frame must not compare a zero canary against the new value on return. */
__attribute__((no_stack_protector))
void stackprotect_init(void) {
    uint64_t g = arch_random_u64();
    g &= ~(uint64_t)0xFF;
    if (!g) g = 0x9E3779B97F4A7C00ULL;   /* never leave an all-zero canary */
    __stack_chk_guard = (uintptr_t)g;
    __asm__ volatile("" ::: "memory");   /* publish the guard before the flag */
    canary_ready = true;
}

/* Called by the compiler when a frame's canary no longer matches the global
 * one.  This is never a recoverable condition: the frame has already been
 * overwritten, so continuing would run on corrupted state.  The panic path
 * prints the failure on the serial console before halting. */
__attribute__((no_stack_protector, noreturn))
void __stack_chk_fail(void) {
    kpanic("stack canary corrupted: a buffer overran its kernel stack frame");
}
