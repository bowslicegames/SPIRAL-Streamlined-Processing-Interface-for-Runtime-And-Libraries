/* Spiral OS arm64 - freestanding string and formatted output.
 *
 * The x86 kernel's string.c pulls in kernel.h, which is full of x86 port I/O
 * and interrupt definitions.  The arm64 bring-up therefore carries its own
 * small implementation rather than compiling the x86 header for a different
 * architecture.  The behaviour of the formatting subset is the same.
 */
#include "arm64.h"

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

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    while (n--) {
        if (*p == (unsigned char)c) return (void *)p;
        p++;
    }
    return NULL;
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

char *strchr(const char *s, int c) {
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return NULL;
    }
}

char *strstr(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return (char *)hay;
    for (; *hay; hay++)
        if (!strncmp(hay, needle, n)) return (char *)hay;
    return NULL;
}

/* ------------------------------------------------------------------ output */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} out_t;

static void out_ch(out_t *o, char c) {
    if (o->cap && o->len + 1 < o->cap) o->buf[o->len] = c;
    o->len++;
}

static void out_str(out_t *o, const char *s, size_t n) {
    while (n--) out_ch(o, *s++);
}

static void out_number(out_t *o, uint64_t value, unsigned base, bool upper,
                       int width, char pad, bool left, bool negative) {
    char tmp[32];
    int n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    do {
        tmp[n++] = digits[value % base];
        value /= base;
    } while (value);

    if (negative) tmp[n++] = '-';

    int padding = width > n ? width - n : 0;
    if (!left && pad == ' ') {
        while (padding--) out_ch(o, ' ');
    }
    if (negative) out_ch(o, '-');
    if (!left && pad == '0') {
        while (padding--) out_ch(o, '0');
    }
    while (n && tmp[n - 1] != '-') out_ch(o, tmp[--n]);
    if (left) {
        while (padding--) out_ch(o, ' ');
    }
}

int kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    out_t o = { buf, cap, 0 };

    while (*fmt) {
        if (*fmt != '%') {
            out_ch(&o, *fmt++);
            continue;
        }
        fmt++;

        bool left = false, zero = false;
        for (;;) {
            if (*fmt == '-') { left = true; fmt++; }
            else if (*fmt == '0') { zero = true; fmt++; }
            else break;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        int precision = -1;
        if (*fmt == '.') {
            fmt++;
            precision = 0;
            while (*fmt >= '0' && *fmt <= '9') {
                precision = precision * 10 + (*fmt - '0');
                fmt++;
            }
        }

        int length = 0; /* 0 int, 1 long, 2 long long, 3 size_t */
        if (*fmt == 'l') {
            length = 1;
            fmt++;
            if (*fmt == 'l') { length = 2; fmt++; }
        } else if (*fmt == 'z') {
            length = 3;
            fmt++;
        }

        char conv = *fmt ? *fmt++ : 0;
        char pad = zero ? '0' : ' ';

        switch (conv) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t n = precision >= 0 ? strnlen(s, (size_t)precision) : strlen(s);
            int padding = width > (int)n ? width - (int)n : 0;
            if (!left) while (padding--) out_ch(&o, ' ');
            out_str(&o, s, n);
            if (left) while (padding--) out_ch(&o, ' ');
            break;
        }
        case 'c':
            out_ch(&o, (char)va_arg(ap, int));
            break;
        case 'd':
        case 'i': {
            int64_t v;
            if (length == 2) v = va_arg(ap, long long);
            else if (length == 1) v = va_arg(ap, long);
            else if (length == 3) v = (int64_t)va_arg(ap, size_t);
            else v = va_arg(ap, int);
            bool negative = v < 0;
            uint64_t magnitude = negative ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
            out_number(&o, magnitude, 10, false, width, pad, left, negative);
            break;
        }
        case 'u': {
            uint64_t v;
            if (length == 2) v = va_arg(ap, unsigned long long);
            else if (length == 1) v = va_arg(ap, unsigned long);
            else if (length == 3) v = va_arg(ap, size_t);
            else v = va_arg(ap, unsigned int);
            out_number(&o, v, 10, false, width, pad, left, false);
            break;
        }
        case 'x':
        case 'X': {
            uint64_t v;
            if (length == 2) v = va_arg(ap, unsigned long long);
            else if (length == 1) v = va_arg(ap, unsigned long);
            else if (length == 3) v = va_arg(ap, size_t);
            else v = va_arg(ap, unsigned int);
            out_number(&o, v, 16, conv == 'X', width, pad, left, false);
            break;
        }
        case 'p': {
            uint64_t v = (uint64_t)(uintptr_t)va_arg(ap, void *);
            out_ch(&o, '0');
            out_ch(&o, 'x');
            out_number(&o, v, 16, false, width > 2 ? width - 2 : 16, '0', false, false);
            break;
        }
        case '%':
            out_ch(&o, '%');
            break;
        case 0:
            out_ch(&o, '%');
            break;
        default:
            out_ch(&o, '%');
            out_ch(&o, conv);
            break;
        }
    }

    if (o.cap) {
        size_t end = o.len < o.cap ? o.len : o.cap - 1;
        o.buf[end] = 0;
    }
    return (int)o.len;
}

int ksnprintf(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

void kputc(char c) {
    uart_putc(c);
}

void kputs(const char *s) {
    uart_puts(s);
}

int kprintf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    size_t written = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
    uart_write(buf, written);
    return n;
}

void kpanic(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    kprintf("\n\033[1;31m[PANIC]\033[0m %s\n", buf);
    kprintf("system halted.\n");
    arm64_halt();
}
