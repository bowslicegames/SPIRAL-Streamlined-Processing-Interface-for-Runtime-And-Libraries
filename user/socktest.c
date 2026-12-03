/* A Linux ELF64 socket test: opens a TCP socket through the Spiral kernel's
 * Linux personality and fetches a page from the QEMU host's test server.
 * Built for `make test-net`; needs the host HTTP server on 10.0.2.2:18099.
 */
typedef unsigned long u64;
typedef unsigned short u16;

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
static long sys_close(int fd) { return syscall6(3, fd, 0, 0, 0, 0, 0); }
static long sys_socket(int domain, int type, int proto) {
    return syscall6(41, domain, type, proto, 0, 0, 0);
}
static long sys_connect(int fd, const void *addr, int len) {
    return syscall6(42, fd, (long)addr, len, 0, 0, 0);
}
static long sys_sendto(int fd, const void *buf, u64 len, const void *addr, int alen) {
    return syscall6(44, fd, (long)buf, (long)len, 0, (long)addr, alen);
}
static long sys_recvfrom(int fd, void *buf, u64 len) {
    return syscall6(45, fd, (long)buf, (long)len, 0, 0, 0);
}
static long sys_getsockname(int fd, void *addr, int *alen) {
    return syscall6(51, fd, (long)addr, (long)alen, 0, 0, 0);
}
static long sys_shutdown(int fd, int how) {
    return syscall6(48, fd, how, 0, 0, 0, 0);
}
static long sys_exit(int code) { return syscall6(60, code, 0, 0, 0, 0, 0); }

struct sockaddr_in {
    u16 family;
    u16 port;          /* network byte order */
    unsigned char addr[4];
    unsigned char zero[8];
};

static int append(char *buf, int n, const char *s) {
    while (*s && n < 900) buf[n++] = *s++;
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

static int contains(const char *hay, int n, const char *needle) {
    int m = 0;
    while (needle[m]) m++;
    for (int i = 0; i + m <= n; i++) {
        int j = 0;
        while (j < m && hay[i + j] == needle[j]) j++;
        if (j == m) return 1;
    }
    return 0;
}

int main(void) {
    char out[1024];
    int n = 0;
    struct sockaddr_in sa;
    sa.family = 2;
    sa.port = (u16)((18099 >> 8) | ((18099 & 0xff) << 8));
    sa.addr[0] = 10;
    sa.addr[1] = 0;
    sa.addr[2] = 2;
    sa.addr[3] = 2;
    for (int i = 0; i < 8; i++) sa.zero[i] = 0;

    long fd = sys_socket(2, 1, 0);
    if (fd < 0) {
        n = append(out, n, "socktest: socket() failed\n");
        sys_write(1, out, (u64)n);
        sys_exit(1);
    }
    n = append(out, n, "socktest: fd=");
    n = append_num(out, n, fd);
    n = append(out, n, " connect 10.0.2.2:18099 ... ");
    sys_write(1, out, (u64)n);
    n = 0;

    long rc = sys_connect((int)fd, &sa, (int)sizeof sa);
    n = append(out, n, rc == 0 ? "connected\n" : "connect failed\n");
    if (rc == 0) {
        struct sockaddr_in local;
        int llen = sizeof local;
        if (sys_getsockname((int)fd, &local, &llen) == 0) {
            n = append(out, n, "socktest: local port=");
            n = append_num(out, n, (local.port >> 8) | ((local.port & 0xff) << 8));
            n = append(out, n, "\n");
        }
        const char *req = "GET /hello.txt HTTP/1.0\r\nHost: 10.0.2.2\r\n\r\n";
        u64 req_len = 0;
        while (req[req_len]) req_len++;
        if (sys_sendto((int)fd, req, req_len, 0, 0) < 0) {
            n = append(out, n, "socktest: send failed\n");
            rc = -1;
        } else {
            char page[2048];
            long got = 0;
            int found = 0;
            /* TCP is a stream: a segment boundary can fall anywhere, so a
             * single recv may return only the response headers.  Read until
             * the body turns up or the HTTP/1.0 server closes. */
            for (int tries = 0; tries < 4 && got < (long)sizeof page - 1; tries++) {
                long k = sys_recvfrom((int)fd, page + got,
                                      sizeof page - 1 - (u64)got);
                if (k <= 0) break;
                got += k;
                if (contains(page, (int)got, "hello from the host")) {
                    found = 1;
                    break;
                }
            }
            if (got <= 0) {
                n = append(out, n, "socktest: recv failed\n");
                rc = -1;
            } else {
                page[got] = 0;
                n = append(out, n, "socktest: received ");
                n = append_num(out, n, got);
                n = append(out, n, " bytes\n");
                if (found) {
                    if (sys_shutdown((int)fd, 1) != 0) {
                        n = append(out, n, "socktest: shutdown failed\n");
                        rc = -1;
                    } else {
                        struct sockaddr_in again;
                        int alen2 = sizeof again;
                        if (sys_getsockname((int)fd, &again, &alen2) != 0) {
                            n = append(out, n, "socktest: fd closed by shutdown\n");
                            rc = -1;
                        } else {
                            n = append(out, n, "socktest: ok\n");
                        }
                    }
                } else {
                    n = append(out, n, "socktest: wrong body\n");
                    rc = -1;
                }
            }
        }
    } else {
        rc = -1;
    }
    sys_write(1, out, (u64)n);
    sys_close((int)fd);
    sys_exit(rc == 0 ? 0 : 1);
    return 0;
}
