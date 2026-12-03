/* sched_yield (24) must really run another process before returning 0.
 *
 * The parent forks a child that writes a marker into the shared ramfs and
 * exits, then yields.  If sched_yield were a no-op the child would still be
 * READY when the parent reads the file, so the marker would be missing;
 * only a real switch inside the yield lets the child run and write it.
 */
typedef unsigned long u64;

static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return ret;
}

static void out(const char *s, long n) { sys6(1, 1, (long)s, n, 0, 0, 0); }

static void fail(long code) {
    out("YIELD FAIL\n", 11);
    sys6(60, code, 0, 0, 0, 0, 0);
}

#define O_RDWR    2
#define O_CREAT   0100
#define O_TRUNC   01000

int main(void) {
    long pid = sys6(57, 0, 0, 0, 0, 0, 0);   /* fork */
    if (pid < 0) fail(1);

    if (pid == 0) {
        /* The child is READY, not running: it only runs if the parent
         * yields to it. */
        long fd = sys6(2, (long)"/yield.tmp", O_RDWR | O_CREAT | O_TRUNC, 0, 0, 0, 0);
        if (fd < 0) fail(2);
        if (sys6(1, fd, (long)"1", 1, 0, 0, 0) != 1) fail(3);
        sys6(3, fd, 0, 0, 0, 0, 0);
        sys6(60, 3, 0, 0, 0, 0, 0);          /* exit(3) */
    }

    sys6(24, 0, 0, 0, 0, 0, 0);              /* the actual switch */

    long fd = sys6(2, (long)"/yield.tmp", O_RDWR, 0, 0, 0, 0);
    if (fd < 0) fail(4);
    char c = 0;
    long n = sys6(0, fd, (long)&c, 1, 0, 0, 0);
    sys6(3, fd, 0, 0, 0, 0, 0);
    if (n != 1 || c != '1') fail(5);

    out("YIELD OK\n", 9);
    return 0;
}
