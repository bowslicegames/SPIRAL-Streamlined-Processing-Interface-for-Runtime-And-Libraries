/* Credential and file-permission test.  Starts as root, proves the root
 * context works, drops to uid 1000 and proves privilege cannot come back and
 * that mode bits are enforced by the real open(2) path.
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
static long sys_open(const char *path, long flags) {
    return syscall6(2, (long)path, flags, 0, 0, 0, 0);
}
static long sys_close(int fd) { return syscall6(3, fd, 0, 0, 0, 0, 0); }
static long sys_read(int fd, void *buf, u64 len) {
    return syscall6(0, fd, (long)buf, (long)len, 0, 0, 0);
}
static long sys_exit(int code) { return syscall6(60, code, 0, 0, 0, 0, 0); }
static long sys_getuid(void) { return syscall6(102, 0, 0, 0, 0, 0, 0); }
static long sys_geteuid(void) { return syscall6(107, 0, 0, 0, 0, 0, 0); }
static long sys_setuid(long uid) { return syscall6(105, uid, 0, 0, 0, 0, 0); }
static long sys_chmod(const char *path, long mode) {
    return syscall6(90, (long)path, mode, 0, 0, 0, 0);
}
static long sys_access(const char *path, long mode) {
    return syscall6(21, (long)path, mode, 0, 0, 0, 0);
}

static int fail_step;

static long must_open(const char *path, long flags) {
    long fd = sys_open(path, flags);
    if (fd < 0 && !fail_step) fail_step = 10 + (int)flags;
    return fd;
}

int main(void) {
    char buf[8];

    if (sys_getuid() != 0 || sys_geteuid() != 0) {
        say("CRED-FAIL:not-root\n");
        sys_exit(1);
    }
    say("CRED-ROOT\n");

    /* Root may read and write a 0600 file. */
    long fd = must_open("/tmp/secret", 0);
    if (fd < 0) { say("CRED-FAIL:root-read\n"); sys_exit(2); }
    if (sys_read(fd, buf, 4) != 4) { say("CRED-FAIL:root-read-data\n"); sys_exit(3); }
    sys_close((int)fd);

    fd = must_open("/tmp/secret", 1);
    if (fd < 0) { say("CRED-FAIL:root-write\n"); sys_exit(4); }
    sys_close((int)fd);

    /* Drop to an unprivileged uid.  This is a one-way door. */
    if (sys_setuid(1000) != 0 || sys_getuid() != 1000 || sys_geteuid() != 1000) {
        say("CRED-FAIL:setuid\n");
        sys_exit(5);
    }
    say("CRED-DROPPED\n");

    if (sys_setuid(0) >= 0) {
        say("CRED-FAIL:regained-root\n");
        sys_exit(6);
    }

    if (sys_open("/tmp/secret", 0) >= 0) {
        say("CRED-FAIL:read-secret\n");
        sys_exit(7);
    }
    if (sys_open("/tmp/secret", 1) >= 0) {
        say("CRED-FAIL:write-secret\n");
        sys_exit(8);
    }
    if (sys_chmod("/tmp/secret", 0666) >= 0) {
        say("CRED-FAIL:chmod-secret\n");
        sys_exit(9);
    }

    /* World-readable files must still be readable after the drop. */
    fd = sys_open("/tmp/world", 0);
    if (fd < 0) { say("CRED-FAIL:world-read\n"); sys_exit(10); }
    if (sys_read(fd, buf, 4) != 4) { say("CRED-FAIL:world-data\n"); sys_exit(11); }
    sys_close((int)fd);
    if (sys_access("/tmp/world", 4) != 0) { say("CRED-FAIL:access\n"); sys_exit(12); }
    if (sys_access("/tmp/secret", 4) >= 0) { say("CRED-FAIL:access-secret\n"); sys_exit(13); }

    if (fail_step) {
        say("CRED-FAIL:open\n");
        sys_exit(14);
    }
    say("CRED-OK\n");
    sys_exit(0);
    return 0;
}
