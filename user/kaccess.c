/* Deliberately read kernel memory from ring 3.  The supervisor-only mapping
 * must raise a page fault, kill only this process, and leave the kernel and
 * shell alive.
 */
static long syscall3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return ret;
}

static long sys_write(const char *s, long len) {
    return syscall3(1, 1, (long)s, len);
}

static long slen(const char *s) {
    long n = 0;
    while (s[n]) n++;
    return n;
}

int main(void) {
    const char *msg = "kernel-access test: reading 0x01000000 from ring 3 ...\n";
    sys_write(msg, slen(msg));
    volatile unsigned long *p = (volatile unsigned long *)0x01000000UL;
    unsigned long value = *p;
    (void)value;
    const char *bad = "kernel-access test: READ SUCCEEDED (isolation failure)\n";
    sys_write(bad, slen(bad));
    return 1;
}
