/* Fork one child.  Both processes spin in user mode and print a marker, so a
 * working timer scheduler must give each one CPU time before both exit. */
static long syscall6(long n, long a, long b, long c, long d, long e, long f) {
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(ret)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

static volatile int shared = 7;

int main(void) {
    long pid = syscall6(57, 0, 0, 0, 0, 0, 0);   /* fork */
    if (pid == 0) shared = 9;                     /* private page */
    char mark[3] = { pid == 0 ? 'C' : 'P', (char)('0' + shared), '\n' };
    for (int i = 0; i < 8000; i++) {
        if ((i & 127) == 0)
            syscall6(1, 1, (long)mark, sizeof mark, 0, 0, 0);
    }
    return 0;
}
