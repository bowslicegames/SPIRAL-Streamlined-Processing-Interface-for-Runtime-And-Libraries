/* Spiral kernel - freestanding string and formatted output library */
#include "kernel.h"
#include "platform.h"

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d == s || n == 0) return dst;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        x++;
        y++;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (n == 0) return 0;
    return (unsigned char)*a - (unsigned char)*b;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++)) {}
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}

char *strcat(char *dst, const char *src) {
    char *d = dst + strlen(dst);
    while ((*d++ = *src++)) {}
    return dst;
}

char *strncat(char *dst, const char *src, size_t n) {
    char *d = dst + strlen(dst);
    while (n-- && *src) *d++ = *src++;
    *d = 0;
    return dst;
}

char *strchr(const char *s, int c) {
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return NULL;
    }
}

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    for (;; s++) {
        if (*s == (char)c) last = s;
        if (!*s) return (char *)last;
    }
}

char *strstr(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return (char *)hay;
    for (; *hay; hay++)
        if (!strncmp(hay, needle, n)) return (char *)hay;
    return NULL;
}

char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = kmalloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

char *strndup(const char *s, size_t n) {
    size_t len = strnlen(s, n);
    char *p = kmalloc(len + 1);
    if (!p) return NULL;
    memcpy(p, s, len);
    p[len] = 0;
    return p;
}

long strtol(const char *s, char **end, int base) {
    while (isspace((unsigned char)*s)) s++;
    bool neg = false;
    if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
    if (base == 0) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0') { base = 8; s++; }
        else base = 10;
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    unsigned long v = 0;
    bool any = false;
    for (;; s++) {
        int c = (unsigned char)*s, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
        any = true;
    }
    if (end) *end = any ? (char *)s : (char *)s - 0;
    return neg ? -(long)v : (long)v;
}

unsigned long strtoul(const char *s, char **end, int base) {
    while (isspace((unsigned char)*s)) s++;
    if (base == 0) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0') { base = 8; s++; }
        else base = 10;
    }
    unsigned long v = 0;
    for (;; s++) {
        int c = (unsigned char)*s, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
    }
    if (end) *end = (char *)s;
    return v;
}

int isdigit(int c) { return c >= '0' && c <= '9'; }
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isalnum(int c) { return isdigit(c) || isalpha(c); }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
int toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c; }
int tolower(int c) { return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c; }

/* ------------------------------------------------------------- formatted */

struct outbuf {
    char  *buf;
    size_t cap;
    size_t len;
};

static void o_char(struct outbuf *o, char c) {
    if (o->len + 1 < o->cap) o->buf[o->len] = c;
    o->len++;
}

static void o_repeat(struct outbuf *o, char c, int n) {
    while (n-- > 0) o_char(o, c);
}

static void o_str(struct outbuf *o, const char *s, int n) {
    for (int i = 0; i < n && s[i]; i++) o_char(o, s[i]);
}

static int utoa(unsigned long long v, unsigned base, bool upper, char *tmp) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char rev[32];
    int n = 0;
    if (v == 0) rev[n++] = '0';
    while (v) {
        rev[n++] = digits[v % base];
        v /= base;
    }
    for (int i = 0; i < n; i++) tmp[i] = rev[n - 1 - i];
    return n;
}

int kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    struct outbuf o = { buf, cap, 0 };

    while (*fmt) {
        if (*fmt != '%') {
            o_char(&o, *fmt++);
            continue;
        }
        fmt++;
        bool left = false, zero = false, plus = false, space = false, alt = false;
        for (;;) {
            if (*fmt == '-') { left = true; fmt++; }
            else if (*fmt == '0') { zero = true; fmt++; }
            else if (*fmt == '+') { plus = true; fmt++; }
            else if (*fmt == ' ') { space = true; fmt++; }
            else if (*fmt == '#') { alt = true; fmt++; }
            else break;
        }
        int width = 0;
        if (*fmt == '*') { width = va_arg(ap, int); fmt++; if (width < 0) { left = true; width = -width; } }
        else while (isdigit((unsigned char)*fmt)) { width = width * 10 + (*fmt - '0'); fmt++; }

        int prec = -1;
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (isdigit((unsigned char)*fmt)) { prec = prec * 10 + (*fmt - '0'); fmt++; }
        }

        int lenmod = 0; /* 0 = int, 1 = long, 2 = long long, 3 = size_t */
        for (;;) {
            if (*fmt == 'l') { lenmod++; fmt++; }
            else if (*fmt == 'z') { lenmod = 3; fmt++; }
            else if (*fmt == 'h') { fmt++; }
            else break;
        }

        char conv = *fmt ? *fmt++ : 0;
        char tmp[64];
        int n = 0;
        bool numeric = false, neg = false;
        char prefix0 = 0, prefix1 = 0;
        const char *str = NULL;

        switch (conv) {
        case '%':
            o_char(&o, '%');
            continue;
        case 'c': {
            char c = (char)va_arg(ap, int);
            if (width > 1 && !left) o_repeat(&o, ' ', width - 1);
            o_char(&o, c);
            if (width > 1 && left) o_repeat(&o, ' ', width - 1);
            continue;
        }
        case 's': {
            str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            int slen = (int)strlen(str);
            if (prec >= 0 && prec < slen) slen = prec;
            if (width > slen && !left) o_repeat(&o, ' ', width - slen);
            o_str(&o, str, slen);
            if (width > slen && left) o_repeat(&o, ' ', width - slen);
            continue;
        }
        case 'd':
        case 'i': {
            long long v;
            if (lenmod >= 2) v = va_arg(ap, long long);
            else if (lenmod == 1) v = va_arg(ap, long);
            else if (lenmod == 3) v = va_arg(ap, long); /* %zd */
            else v = va_arg(ap, int);
            unsigned long long uv;
            if (v < 0) { neg = true; uv = (unsigned long long)(-(v + 1)) + 1ull; }
            else uv = (unsigned long long)v;
            n = utoa(uv, 10, false, tmp);
            numeric = true;
            break;
        }
        case 'u': {
            unsigned long long uv;
            if (lenmod >= 2) uv = va_arg(ap, unsigned long long);
            else if (lenmod == 1) uv = va_arg(ap, unsigned long);
            else if (lenmod == 3) uv = va_arg(ap, size_t);
            else uv = va_arg(ap, unsigned int);
            n = utoa(uv, 10, false, tmp);
            numeric = true;
            break;
        }
        case 'x':
        case 'X': {
            unsigned long long uv;
            if (lenmod >= 2) uv = va_arg(ap, unsigned long long);
            else if (lenmod == 1) uv = va_arg(ap, unsigned long);
            else if (lenmod == 3) uv = va_arg(ap, size_t);
            else uv = va_arg(ap, unsigned int);
            if (alt && uv) { prefix0 = '0'; prefix1 = (conv == 'X') ? 'X' : 'x'; }
            n = utoa(uv, 16, conv == 'X', tmp);
            numeric = true;
            break;
        }
        case 'o': {
            unsigned long long uv;
            if (lenmod >= 2) uv = va_arg(ap, unsigned long long);
            else if (lenmod == 1) uv = va_arg(ap, unsigned long);
            else if (lenmod == 3) uv = va_arg(ap, size_t);
            else uv = va_arg(ap, unsigned int);
            n = utoa(uv, 8, false, tmp);
            numeric = true;
            break;
        }
        case 'p': {
            uintptr_t p = (uintptr_t)va_arg(ap, void *);
            prefix0 = '0'; prefix1 = 'x';
            n = utoa(p, 16, false, tmp);
            zero = true;
            width = 2 + 16;
            numeric = true;
            break;
        }
        default:
            o_char(&o, '%');
            if (conv) o_char(&o, conv);
            continue;
        }

        if (!numeric) continue;

        int body = n;
        if (neg) body++;
        else if (plus) body++;
        else if (space) body++;
        if (prefix0) body += 2;

        int pad = width > body ? width - body : 0;
        if (!left && !(zero && prec < 0)) o_repeat(&o, ' ', pad);

        if (neg) o_char(&o, '-');
        else if (plus) o_char(&o, '+');
        else if (space) o_char(&o, ' ');

        if (prefix0) { o_char(&o, prefix0); o_char(&o, prefix1); }

        if (zero && !left && prec < 0) o_repeat(&o, '0', pad);

        /* precision means minimum digits */
        if (prec > n) o_repeat(&o, '0', prec - n);
        o_str(&o, tmp, n);

        if (left) o_repeat(&o, ' ', pad);
    }

    if (cap) buf[o.len < cap ? o.len : cap - 1] = 0;
    return (int)o.len;
}

int ksnprintf(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

int kprintf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
        console_write(buf, len);
    }
    return n;
}

void kpanic(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    cpu_cli();
    console_puts("\n\033[1;41m KERNEL PANIC \033[0m ");
    console_puts(buf);
    console_puts("\nSystem halted. Reboot to continue.\n");
#ifdef SPIRAL_TEST_EXIT
    /* A self-test that panics is a failed test, not a machine to leave halted:
     * exit through the test port so the harness (and CI) fails at once with
     * this log instead of waiting for its timeout. */
    platform_test_exit(1);
#endif
    arch_halt_forever();
    __builtin_unreachable();
}

int strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return (unsigned char)x - (unsigned char)y;
        a++; b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = (a[i] >= 'A' && a[i] <= 'Z') ? (char)(a[i] + 32) : a[i];
        char y = (b[i] >= 'A' && b[i] <= 'Z') ? (char)(b[i] + 32) : b[i];
        if (x != y) return (unsigned char)x - (unsigned char)y;
        if (!x) return 0;
    }
    return 0;
}
