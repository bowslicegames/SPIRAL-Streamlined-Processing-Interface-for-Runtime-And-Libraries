/* Open /etc/motd, fork, and have both processes read through the inherited
 * descriptor.  A child that loses the descriptor prints no second character. */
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
    long fd = syscall6(257, -100, (long)"/etc/motd", 0, 0, 0, 0); /* openat */
    long pid = syscall6(57, 0, 0, 0, 0, 0, 0);                     /* fork */
    char c = 0;
    if (fd >= 0) syscall6(0, fd, (long)&c, 1, 0, 0, 0);
    char mark = pid == 0 ? 'C' : 'P';
    for (int i = 0; i < 8000; i++) {
        if ((i & 127) == 0) {
            syscall6(1, 1, (long)&mark, 1, 0, 0, 0);
            if (c) syscall6(1, 1, (long)&c, 1, 0, 0, 0);
        }
    }
    return 0;
}
