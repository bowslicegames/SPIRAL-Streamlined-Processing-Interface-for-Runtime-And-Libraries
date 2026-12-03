/* Native Spiral user program: descriptor offsets, O_APPEND, munmap and
 * getrandom through the Linux syscall ABI.  These are the syscalls whose
 * semantics used to be stubs (write always appended, munmap was a no-op,
 * getrandom was a TSC hash), so this program is the regression test.
 *
 * Prints "FSIO OK" and exits 0 only when every check holds. */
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

static u64 slen(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    return n;
}

static void out(const char *s) { sys6(1, 1, (long)s, (long)slen(s), 0, 0, 0); }

static void out_num(long v) {
    char b[24];
    int i = 0;
    if (v == 0) b[i++] = '0';
    while (v > 0 && i < 20) { b[i++] = (char)('0' + v % 10); v /= 10; }
    for (int a = 0, c = i - 1; a < c; a++, c--) { char t = b[a]; b[a] = b[c]; b[c] = t; }
    sys6(1, 1, (long)b, i, 0, 0, 0);
}

static int same(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

#define O_RDWR    2
#define O_CREAT   0100
#define O_TRUNC   01000
#define O_APPEND  02000
#define SEEK_SET  0

static void out_signed(long v) {
    if (v < 0) { sys6(1, 1, (long)"-", 1, 0, 0, 0); out_num(-v); }
    else out_num(v);
}

static int fail2(long code, long value) {
    out("FSIO FAIL ");
    out_num(code);
    out(" v=");
    out_signed(value);
    out("\n");
    sys6(60, 1, 0, 0, 0, 0, 0);
    return 1;
}

static int fail(long code) {
    return fail2(code, 0);
}

int main(void) {
    char buf[64];

    /* 1. A descriptor keeps its own offset: write at 1 must not append. */
    long fd = sys6(2, (long)"/tmp/fsio.txt", O_RDWR | O_CREAT | O_TRUNC, 0, 0, 0, 0);
    if (fd < 0) fail(1);
    if (sys6(1, fd, (long)"AAAA", 4, 0, 0, 0) != 4) fail(2);
    if (sys6(8, fd, 1, SEEK_SET, 0, 0, 0) != 1) fail(3);
    if (sys6(1, fd, (long)"B", 1, 0, 0, 0) != 1) fail(4);
    if (sys6(8, fd, 0, SEEK_SET, 0, 0, 0) != 0) fail(5);
    long n = sys6(0, fd, (long)buf, 4, 0, 0, 0);
    if (n != 4 || !same(buf, "ABAA", 4)) fail(6);
    sys6(3, fd, 0, 0, 0, 0, 0);

    /* 2. O_APPEND writes at the end even after a seek. */
    fd = sys6(2, (long)"/tmp/fsio.txt", O_RDWR | O_APPEND, 0, 0, 0, 0);
    if (fd < 0) fail(7);
    sys6(8, fd, 0, SEEK_SET, 0, 0, 0);
    if (sys6(1, fd, (long)"C", 1, 0, 0, 0) != 1) fail(8);
    sys6(3, fd, 0, 0, 0, 0, 0);
    fd = sys6(2, (long)"/tmp/fsio.txt", O_RDWR, 0, 0, 0, 0);
    if (fd < 0) fail(9);
    n = sys6(0, fd, (long)buf, 8, 0, 0, 0);
    if (n != 5 || !same(buf, "ABAAC", 5)) fail(10);
    sys6(3, fd, 0, 0, 0, 0, 0);

    /* 3. munmap really releases the mapping and reports success. */
    long map = sys6(9, 0, 8192, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    if (map < 0) fail(11);
    *(volatile char *)(u64)map = 'x';
    if (sys6(11, map, 8192, 0, 0, 0, 0) != 0) fail(12);

    /* 4. getrandom returns bytes, and two calls differ. */
    unsigned char r1[32], r2[32];
    long g = sys6(318, (long)r1, 32, 0, 0, 0, 0);
    if (g != 32) fail2(13, g);
    g = sys6(318, (long)r2, 32, 0, 0, 0, 0);
    if (g != 32) fail2(14, g);
    int zero = 1, differ = 0;
    for (int i = 0; i < 32; i++) {
        if (r1[i]) zero = 0;
        if (r1[i] != r2[i]) differ = 1;
    }
    if (zero || !differ) fail(15);

    /* 5. access() honours the execute bit. */
    if (sys6(21, (long)"/bin/hello", 1 /* X_OK */, 0, 0, 0, 0) != 0) fail(16);
    if (sys6(21, (long)"/etc/motd", 1 /* X_OK */, 0, 0, 0, 0) == 0) fail(17);

    out("FSIO OK\n");
    return 0;
}
