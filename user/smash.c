/* Deliberate stack smash: proves the user-space canary is live.
 *
 * The stores go through inline assembly so the compiler cannot exploit the
 * out-of-bounds write (it otherwise turns the undefined loop into an endless
 * one and removes the canary check).  _start seeds __stack_chk_guard from
 * getrandom(2); main's epilogue must therefore call __stack_chk_fail, which
 * writes "stack smashing detected" to stderr and exits 139.
 */
int main(int argc, char **argv) {
    volatile char buf[16];
    (void)argv;
    /* 34 writes reach the canary at offset 24 without touching the return
     * address at offset 40, so the failure is the canary check, not a fault. */
    int n = argc ? 34 : 64;
    for (int i = 0; i < n; i++)
        __asm__ volatile("movb $0x78, (%0)"
                         :: "r"((volatile char *)buf + i) : "memory");
    return buf[0];
}
