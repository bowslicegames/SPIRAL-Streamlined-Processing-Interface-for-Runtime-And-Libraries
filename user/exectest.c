/* execve(2) test: a failed exec must leave the caller running, a successful
 * one must replace the image and never return to the instruction after it.
 *
 * The kernel self-test runs this through /bin/exectest and checks for
 * EXEC-BEFORE, EXEC-ENOENT, EXEC-PID-KEPT, the /bin/hello output and the
 * absence of EXEC-FAILED.
 */
typedef unsigned long u64;

static inline long syscall6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

static long sys_write(int fd, const void *buf, u64 len) {
    return syscall6(1, fd, (long)buf, (long)len, 0, 0, 0);
}

static void say(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    sys_write(1, s, n);
}

static long sys_exit(int code) {
    return syscall6(60, code, 0, 0, 0, 0, 0);
}

static long sys_getpid(void) { return syscall6(39, 0, 0, 0, 0, 0, 0); }

static long sys_execve(const char *path, char *const argv[], char *const envp[]) {
    return syscall6(59, (long)path, (long)argv, (long)envp, 0, 0, 0);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    char *args[] = { (char *)"execed-name", (char *)"second-arg", 0 };
    long before = sys_getpid();

    say("EXEC-BEFORE\n");

    /* A path that does not exist must fail with ENOENT (2) and, critically,
     * must not have disturbed the running image. */
    long rc = sys_execve("/nonexistent-spiral", args, 0);
    if (rc == -2) {
        say("EXEC-ENOENT\n");
    } else {
        say("EXEC-UNEXPECTED-ERR\n");
        sys_exit(2);
    }

    /* A file that exists and is executable but is not ELF (the Mach-O test
     * payload) must be refused with ENOEXEC rather than mis-loaded. */
    rc = sys_execve("/bin/hello.macho", args, 0);
    if (rc != -8) {          /* ENOEXEC */
        say("EXEC-NOEXEC-MISSING\n");
        sys_exit(3);
    }

    say(sys_getpid() == before ? "EXEC-PID-KEPT\n" : "EXEC-PID-CHANGED\n");

    /* This one succeeds: /bin/hello runs with argc = 2 and argv[0] set to
     * "execed-name".  If control ever comes back here the test has failed. */
    sys_execve("/bin/hello", args, 0);

    say("EXEC-FAILED\n");
    sys_exit(1);
    return 1;
}
