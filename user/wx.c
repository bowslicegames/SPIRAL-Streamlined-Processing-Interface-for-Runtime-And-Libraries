/* Ask for a writable+executable anonymous mapping.  Spiral enforces W^X on
 * user PTEs, so the mapping must come back read+execute and the write below
 * must raise SIGSEGV instead of silently creating executable code.
 */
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

static long slen(const char *s) {
    long n = 0;
    while (s[n]) n++;
    return n;
}

int main(void) {
    long base = syscall6(9, 0, 4096, 7, 0x22, -1, 0); /* RWX, MAP_PRIVATE|ANON */
    if (base < 0) return 2;
    volatile unsigned char *p = (volatile unsigned char *)base;
    p[0] = 0xC3; /* ret: must fault because the page is R-X, not RWX */
    const char *bad = "W^X test: WRITE TO EXECUTABLE PAGE SUCCEEDED\n";
    syscall6(1, 1, (long)bad, slen(bad), 0, 0, 0);
    return 1;
}
