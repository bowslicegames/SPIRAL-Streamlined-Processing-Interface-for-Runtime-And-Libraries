/* The child exits 7; the parent must block in wait4, receive status 7 and then
 * continue.  A missing wait4 leaves W0 instead of W7. */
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
    long pid = syscall6(57, 0, 0, 0, 0, 0, 0); /* fork */
    if (pid == 0) {
        syscall6(1, 1, (long)"C", 1, 0, 0, 0);
        return 7;
    }
    int status = 0;
    long got = syscall6(61, -1, (long)&status, 0, 0, 0, 0); /* wait4 */
    char mark[3] = { 'W', (char)('0' + ((status >> 8) & 0xF)), '\n' };
    syscall6(1, 1, (long)mark, sizeof mark, 0, 0, 0);
    return got > 0 ? 0 : 1;
}
