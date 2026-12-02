/* Two processes keep different values in xmm0 across timer switches.  If the
 * scheduler does not save/restore SIMD state the parent eventually prints P9. */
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

int main(void) {
    long pid = syscall6(57, 0, 0, 0, 0, 0, 0);   /* fork */
    float value = pid == 0 ? 9.0f : 7.0f;
    __asm__ volatile("movss %0, %%xmm0" :: "m"(value) : "xmm0");
    for (int i = 0; i < 8000; i++) {
        if ((i & 127) == 0) {
            int v;
            __asm__ volatile("cvttss2si %%xmm0, %0" : "=r"(v));
            char mark[3] = { pid == 0 ? 'C' : 'P', (char)('0' + v), '\n' };
            syscall6(1, 1, (long)mark, sizeof mark, 0, 0, 0);
        }
    }
    return 0;
}
