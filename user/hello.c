/* A real static Linux ELF64 program: no libc, raw x86_64 syscalls.
 * Spiral runs this in ring 3 through its Linux personality.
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
static long sys_exit(int code) {
    return syscall6(60, code, 0, 0, 0, 0, 0);
}
static long sys_getpid(void) { return syscall6(39, 0, 0, 0, 0, 0, 0); }
static long sys_getuid(void) { return syscall6(102, 0, 0, 0, 0, 0, 0); }
static long sys_brk(u64 addr) { return syscall6(12, (long)addr, 0, 0, 0, 0, 0); }
static long sys_mmap(u64 len) {
    return syscall6(9, 0, (long)len, 3, 0x22, -1, 0);
}

static int append(char *buf, int n, const char *s) {
    while (*s && n < 1000) buf[n++] = *s++;
    return n;
}

static int append_num(char *buf, int n, long v) {
    char tmp[24];
    int k = 0;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    if (!v) tmp[k++] = '0';
    while (v) { tmp[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) buf[n++] = tmp[--k];
    return n;
}

static int append_hex(char *buf, int n, u64 v) {
    const char *digits = "0123456789abcdef";
    buf[n++] = '0';
    buf[n++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4) buf[n++] = digits[(v >> shift) & 0xF];
    return n;
}

int main(int argc, char **argv) {
    char out[1024];
    int n = 0;

    n = append(out, n, "\033[36mhello from a real Linux ELF64 binary\033[0m\n");
    n = append(out, n, "  pid=");
    n = append_num(out, n, sys_getpid());
    n = append(out, n, " uid=");
    n = append_num(out, n, sys_getuid());
    n = append(out, n, " argc=");
    n = append_num(out, n, argc);
    n = append(out, n, "\n  argv[0]=");
    if (argc > 0) n = append(out, n, argv[0]);
    n = append(out, n, "\n  brk() = ");
    n = append_hex(out, n, (u64)sys_brk(0));
    n = append(out, n, "\n");

    long page = sys_mmap(4096);
    if (page > 0) {
        volatile char *p = (volatile char *)page;
        p[0] = 'C';
        p[4095] = 'Q';
        n = append(out, n, "  mmap(4 KiB) = ");
        n = append_hex(out, n, (u64)page);
        n = append(out, n, " (writable)\n");
    } else {
        n = append(out, n, "  mmap failed\n");
    }

    n = append(out, n, "  syscall ABI: int 0x80 and syscall both dispatch here\n");
    sys_write(1, out, (u64)n);
    sys_exit(0);
    return 0;
}
