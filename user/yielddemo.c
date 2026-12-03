/* sched_yield (24) must really switch to another process and return 0 to the
 * caller.  A fork gives the second process: the child yields three times and
 * exits 7, the parent waits and checks the status.  This covers the saved
 * syscall frame path in kernel/proc.c that no other test touches. */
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

int main(void) {
    long pid = sys6(57, 0, 0, 0, 0, 0, 0);   /* fork */
    if (pid < 0) fail(1);

    if (pid == 0) {
        for (int i = 0; i < 3; i++)
            if (sys6(24, 0, 0, 0, 0, 0, 0) != 0) fail(2);
        sys6(60, 7, 0, 0, 0, 0, 0);          /* exit(7) */
    }

    int status = 0;
    long r = sys6(61, pid, (long)&status, 0, 0, 0, 0);   /* wait4 */
    /* wait4 reports POSIX WEXITSTATUS: the code is in bits 8-15. */
    if (r != pid || ((status >> 8) & 0xFF) != 7) fail(3);

    out("YIELD OK\n", 9);
    return 0;
}
