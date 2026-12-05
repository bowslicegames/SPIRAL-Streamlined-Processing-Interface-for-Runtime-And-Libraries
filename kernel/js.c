/* Spiral - JavaScript engine: numbers, values, objects, scopes and API
 *
 * See js.h for the supported surface and the deliberate limits.  The kernel
 * has no hardware floating point (-mgeneral-regs-only), so numbers are a
 * decimal float: value = mantissa * 10^exponent.  That keeps exact decimal
 * arithmetic for script-sized values and avoids a soft-float dependency.
 */
#include "js_impl.h"

/* The decimal number code needs a few 128-bit divisions (scaling a mantissa
 * by 10^18).  The kernel links without libgcc, so the two compiler helpers
 * are provided here with a plain shift/subtract long division.  The values
 * are small (18-digit mantissas), so the loop cost is irrelevant. */
static unsigned __int128 udiv128(unsigned __int128 n, unsigned __int128 d) {
    unsigned __int128 q = 0, r = 0;
    if (!d) return 0;
    for (int i = 127; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) { r -= d; q |= (unsigned __int128)1 << i; }
    }
    return q;
}

__int128 __divti3(__int128 a, __int128 b) {
    bool neg = false;
    unsigned __int128 ua, ub;
    if (a < 0) { ua = (unsigned __int128)(-(a + 1)) + 1; neg = !neg; }
    else ua = (unsigned __int128)a;
    if (b < 0) { ub = (unsigned __int128)(-(b + 1)) + 1; neg = !neg; }
    else ub = (unsigned __int128)b;
    unsigned __int128 q = udiv128(ua, ub);
    return neg ? -(__int128)q : (__int128)q;
}

__int128 __modti3(__int128 a, __int128 b) {
    return a - __divti3(a, b) * b;
}

/* --------------------------------------------------------------- numbers */

static int64_t p10i(int n) {
    int64_t v = 1;
    while (n-- > 0) v *= 10;
    return v;
}

static __int128 p10x(int n) {
    __int128 v = 1;
    while (n-- > 0) v *= 10;
    return v;
}

jnum js_num_nan(void) { jnum r = { 0, 0, 1 }; return r; }
jnum js_num_inf(int sign) { jnum r = { 0, 0, (uint8_t)(sign ? 3 : 2) }; return r; }
jnum js_num_zero(void) { jnum r = { 0, 0, 0 }; return r; }

jnum js_num_mk(int64_t m, int32_t e) {
    jnum r = { m, e, 0 };
    if (r.m == 0) { r.e = 0; return r; }
    while (r.m % 10 == 0) { r.m /= 10; r.e++; }
    while (r.m > 900000000000000000LL || r.m < -900000000000000000LL) {
        r.m /= 10;
        r.e++;
    }
    /* A mantissa with an absurd exponent is reported as an infinity rather
     * than silently wrapping; formatting then prints Infinity. */
    if (r.e > 308) return js_num_inf(r.m < 0);
    if (r.e < -400) return js_num_zero();
    return r;
}

jnum js_num_from_i64(int64_t v) { return js_num_mk(v, 0); }
bool js_num_is_nan(jnum a) { return a.sp == 1; }
bool js_num_is_inf(jnum a) { return a.sp >= 2; }
bool js_num_is_zero(jnum a) { return a.sp == 0 && a.m == 0; }
bool js_num_sign(jnum a) {
    if (a.sp == 3) return true;
    if (a.sp == 2) return false;
    return a.m < 0;
}

int js_num_cmp(jnum a, jnum b, bool *unordered) {
    if (unordered) *unordered = false;
    if (a.sp || b.sp) {
        if (a.sp == 1 || b.sp == 1) { if (unordered) *unordered = true; return 0; }
        if (a.sp == b.sp) return 0;
        if (a.sp == 2) return 1;
        if (a.sp == 3) return -1;
        return b.sp == 2 ? -1 : 1;
    }
    if (a.m == b.m && a.e == b.e) return 0;
    if (a.e > b.e + JNUM_DIGITS) return a.m < 0 ? -1 : 1;
    if (b.e > a.e + JNUM_DIGITS) return b.m < 0 ? 1 : -1;
    int32_t e = a.e < b.e ? a.e : b.e;
    __int128 av = (__int128)a.m * p10x(a.e - e);
    __int128 bv = (__int128)b.m * p10x(b.e - e);
    if (av < bv) return -1;
    if (av > bv) return 1;
    return 0;
}

jnum js_num_add(jnum a, jnum b) {
    if (a.sp || b.sp) {
        if (a.sp == 1 || b.sp == 1) return js_num_nan();
        if (a.sp == 2) return b.sp == 3 ? js_num_nan() : a;
        if (a.sp == 3) return b.sp == 2 ? js_num_nan() : a;
        return a;
    }
    if (a.m == 0) return b;
    if (b.m == 0) return a;
    if (a.e - b.e > JNUM_DIGITS + 1) return a;
    if (b.e - a.e > JNUM_DIGITS + 1) return b;
    int32_t e = a.e < b.e ? a.e : b.e;
    __int128 v = (__int128)a.m * p10x(a.e - e) + (__int128)b.m * p10x(b.e - e);
    while (v > 900000000000000000LL || v < -900000000000000000LL) {
        v /= 10;
        e++;
    }
    return js_num_mk((int64_t)v, e);
}

jnum js_num_neg(jnum a) {
    jnum r = a;
    if (r.sp == 2) r.sp = 3;
    else if (r.sp == 3) r.sp = 2;
    else r.m = -r.m;
    return r;
}

jnum js_num_sub(jnum a, jnum b) { return js_num_add(a, js_num_neg(b)); }

jnum js_num_mul(jnum a, jnum b) {
    if (a.sp || b.sp) {
        if (a.sp == 1 || b.sp == 1) return js_num_nan();
        if (js_num_is_zero(a) || js_num_is_zero(b)) return js_num_nan();
        return js_num_inf(js_num_sign(a) != js_num_sign(b));
    }
    if (a.m == 0 || b.m == 0) return js_num_zero();
    int32_t e = a.e + b.e;
    __int128 v = (__int128)a.m * (__int128)b.m;
    while (v > 900000000000000000LL || v < -900000000000000000LL) {
        v /= 10;
        e++;
    }
    return js_num_mk((int64_t)v, e);
}

jnum js_num_div(jnum a, jnum b) {
    if (a.sp == 1 || b.sp == 1) return js_num_nan();
    if (b.sp) {
        if (a.sp) return js_num_nan();
        return js_num_zero();
    }
    if (b.m == 0) {
        if (a.m == 0) return js_num_nan();
        return js_num_inf(js_num_sign(a) != js_num_sign(b));
    }
    if (a.sp) return a;
    if (a.m == 0) return js_num_zero();
    __int128 num = (__int128)a.m * p10x(JNUM_DIGITS);
    __int128 q = num / b.m;
    int32_t e = a.e - b.e - JNUM_DIGITS;
    while (q > 900000000000000000LL || q < -900000000000000000LL) { q /= 10; e++; }
    return js_num_mk((int64_t)q, e);
}

bool js_num_trunc(jnum a, jnum *out) {
    if (!out) return false;
    if (a.sp) { *out = a; return false; }
    if (a.e >= 0) { *out = a; return true; }
    int d = -a.e;
    if (d > JNUM_DIGITS) { *out = js_num_zero(); return true; }
    *out = js_num_mk(a.m / p10i(d), 0);
    return true;
}

jnum js_num_mod(jnum a, jnum b) {
    if (a.sp || b.sp) return js_num_nan();
    if (b.m == 0) return js_num_nan();
    if (a.m == 0) return js_num_zero();
    if (a.e - b.e > JNUM_DIGITS) return a;
    int32_t e = a.e < b.e ? a.e : b.e;
    __int128 av = (__int128)a.m * p10x(a.e - e);
    __int128 bv = (__int128)b.m * p10x(b.e - e);
    if (bv == 0) return js_num_nan();
    return js_num_mk((int64_t)(av % bv), e);
}

jnum js_num_floor(jnum a) {
    if (a.sp) return a;
    if (a.e >= 0) return a;
    int d = -a.e;
    if (d > JNUM_DIGITS) return a.m < 0 ? js_num_from_i64(-1) : js_num_zero();
    int64_t p = p10i(d);
    int64_t q = a.m / p;
    if (a.m < 0 && a.m % p != 0) q--;
    return js_num_from_i64(q);
}

jnum js_num_ceil(jnum a) {
    if (a.sp) return a;
    if (a.e >= 0) return a;
    int d = -a.e;
    if (d > JNUM_DIGITS) return a.m > 0 ? js_num_from_i64(1) : js_num_zero();
    int64_t p = p10i(d);
    int64_t q = a.m / p;
    if (a.m > 0 && a.m % p != 0) q++;
    return js_num_from_i64(q);
}

jnum js_num_round(jnum a) {
    if (a.sp) return a;
    if (a.e >= 0) return a;
    return js_num_floor(js_num_add(a, js_num_mk(5, -1)));
}

jnum js_num_abs(jnum a) {
    if (a.sp == 3) a.sp = 2;
    else if (a.sp == 0 && a.m < 0) a.m = -a.m;
    return a;
}

int64_t js_num_to_i64(jnum a) {
    if (a.sp) return a.sp == 1 ? 0 : (a.sp == 2 ? INT64_MAX : INT64_MIN);
    if (a.e >= 0) {
        if (a.e > 18) return a.m < 0 ? INT64_MIN : INT64_MAX;
        __int128 v = (__int128)a.m * p10x(a.e);
        if (v > (__int128)INT64_MAX) return INT64_MAX;
        if (v < (__int128)INT64_MIN) return INT64_MIN;
        return (int64_t)v;
    }
    int d = -a.e;
    if (d > 19) return 0;
    return a.m / p10i(d);
}

bool js_num_is_int(jnum a) {
    if (a.sp) return false;
    if (a.e >= 0) return true;
    return a.m % p10i(-a.e) == 0;
}

jnum js_num_sqrt(jnum a) {
    if (a.sp) return a.sp == 2 ? a : js_num_nan();
    if (a.m < 0) return js_num_nan();
    if (a.m == 0) return js_num_zero();
    jnum x = js_num_mk(1, (a.e >= 0 ? a.e : a.e - 1) / 2);
    if (x.m == 0) x = js_num_from_i64(1);
    jnum two = js_num_from_i64(2);
    for (int i = 0; i < 40; i++) {
        jnum nx = js_num_div(js_num_add(x, js_num_div(a, x)), two);
        bool un = false;
        if (js_num_cmp(nx, x, &un) == 0 && !un) return nx;
        x = nx;
    }
    return x;
}

jnum js_num_pow_int(jnum base, int64_t exp) {
    if (exp == 0) return js_num_from_i64(1);
    bool neg = exp < 0;
    if (neg) exp = -exp;
    if (exp > 4096) return js_num_inf(false);
    jnum r = js_num_from_i64(1);
    jnum b = base;
    while (exp > 0) {
        if (exp & 1) r = js_num_mul(r, b);
        b = js_num_mul(b, b);
        exp >>= 1;
    }
    return neg ? js_num_div(js_num_from_i64(1), r) : r;
}

void js_num_format(jnum a, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (a.sp == 1) { ksnprintf(buf, cap, "NaN"); return; }
    if (a.sp == 2) { ksnprintf(buf, cap, "Infinity"); return; }
    if (a.sp == 3) { ksnprintf(buf, cap, "-Infinity"); return; }
    if (a.m == 0) { ksnprintf(buf, cap, "0"); return; }

    bool neg = a.m < 0;
    uint64_t mag = neg ? (uint64_t)(-a.m) : (uint64_t)a.m;
    char dig[24];
    int n = 0;
    while (mag > 0 && n < 23) { dig[n++] = (char)('0' + (mag % 10)); mag /= 10; }
    for (int i = 0; i < n / 2; i++) {
        char t = dig[i]; dig[i] = dig[n - 1 - i]; dig[n - 1 - i] = t;
    }

    int point = n + a.e;
    char out[64];
    int o = 0;
    if (neg) out[o++] = '-';

    if (a.e >= 0 && point <= 21) {
        for (int i = 0; i < n && o < 58; i++) out[o++] = dig[i];
        for (int i = 0; i < a.e && o < 58; i++) out[o++] = '0';
    } else if (point <= 0 && point > -6) {
        out[o++] = '0';
        out[o++] = '.';
        for (int i = 0; i < -point && o < 58; i++) out[o++] = '0';
        for (int i = 0; i < n && o < 58; i++) out[o++] = dig[i];
    } else if (point > 21 || point <= -6) {
        out[o++] = dig[0];
        if (n > 1) {
            out[o++] = '.';
            for (int i = 1; i < n && o < 54; i++) out[o++] = dig[i];
        }
        int exp = point - 1;
        out[o++] = 'e';
        if (exp >= 0) out[o++] = '+';
        else { out[o++] = '-'; exp = -exp; }
        char eb[8];
        int en = 0;
        if (exp == 0) eb[en++] = '0';
        while (exp > 0 && en < 7) { eb[en++] = (char)('0' + exp % 10); exp /= 10; }
        while (en > 0) out[o++] = eb[--en];
    } else {
        for (int i = 0; i < n && o < 58; i++) {
            if (i == point) out[o++] = '.';
            out[o++] = dig[i];
        }
    }
    out[o] = 0;
    ksnprintf(buf, cap, "%s", out);
}

bool js_num_parse(const char *s, const char **end, jnum *out) {
    if (!s || !out) return false;
    const char *p = s;
    bool neg = false;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        int64_t m = 0;
        int digits = 0;
        while (1) {
            int d;
            if (*p >= '0' && *p <= '9') d = *p - '0';
            else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
            else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
            else break;
            m = m * 16 + d;
            p++;
            digits++;
        }
        if (!digits) return false;
        *out = js_num_mk(neg ? -m : m, 0);
        if (end) *end = p;
        return true;
    }
    int64_t m = 0;
    int32_t e = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        m = m * 10 + (*p - '0');
        digits++;
        if (m > 900000000000000000LL) { m /= 10; e++; }
        p++;
    }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            m = m * 10 + (*p - '0');
            e--;
            digits++;
            if (m > 900000000000000000LL) m /= 10;
            p++;
        }
    }
    if (!digits) return false;
    if (*p == 'e' || *p == 'E') {
        const char *save = p;
        p++;
        bool esign = false;
        if (*p == '+' || *p == '-') { esign = (*p == '-'); p++; }
        if (*p >= '0' && *p <= '9') {
            int ex = 0;
            while (*p >= '0' && *p <= '9') { ex = ex * 10 + (*p - '0'); if (ex > 300) ex = 300; p++; }
            e += esign ? -ex : ex;
        } else {
            p = save;
        }
    }
    jnum r = js_num_mk(neg ? -m : m, e);
    if (r.e > 308) r = js_num_inf(neg);
    if (r.e < -400) r = js_num_zero();
    *out = r;
    if (end) *end = p;
    return true;
}

/* ---------------------------------------------------------------- arena */

/* A script gets a bounded arena.  When it is exhausted the context records
 * an out-of-memory error and every later evaluation unwinds; the scratch
 * block keeps the failing operation from dereferencing NULL in the middle of
 * a half-built object.  It is never handed out by a successful allocation. */
#define JS_ARENA_LIMIT (4u * 1024u * 1024u)
static uint8_t js_oom_scratch[16384];

void *js_alloc(jctx *c, size_t n) {
    if (!c) return NULL;
    if (n == 0) n = 1;
    n = (n + 15) & ~(size_t)15;
    if (c->err[0]) return js_oom_scratch;
    if (c->arena.bytes + n > JS_ARENA_LIMIT) {
        js_err(c, c->cur_line, "script memory limit exceeded");
        return js_oom_scratch;
    }
    jblock *b = kmalloc(sizeof(jblock) + n);
    if (!b) {
        js_err(c, c->cur_line, "out of memory");
        return js_oom_scratch;
    }
    b->next = c->arena.head;
    b->cap = n;
    c->arena.head = b;
    c->arena.bytes += n;
    void *p = b + 1;
    memset(p, 0, n);
    return p;
}

void js_arena_free(jctx *c) {
    jblock *b = c->arena.head;
    while (b) {
        jblock *next = b->next;
        kfree(b);
        b = next;
    }
    c->arena.head = NULL;
    c->arena.bytes = 0;
}

char *js_strndup(jctx *c, const char *s, size_t n) {
    char *p = js_alloc(c, n + 1);
    if (!p) return NULL;
    if (c->err[0]) {
        /* the scratch block is shared; a failing script gets an empty string
         * instead of an overrun while it unwinds */
        p[0] = 0;
        return p;
    }
    if (s) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *js_strdup(jctx *c, const char *s) {
    return js_strndup(c, s, s ? strlen(s) : 0);
}

void js_err(jctx *c, int line, const char *msg) {
    if (c->err[0]) return;
    ksnprintf(c->err, sizeof c->err, "line %d: %s", line > 0 ? line : 1, msg);
    c->errline = line > 0 ? line : 1;
}

void js_errf(jctx *c, int line, const char *fmt, ...) {
    if (c->err[0]) return;
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    js_err(c, line, msg);
}

void js_throw(jctx *c, int line, const char *msg) {
    if (line > 0) c->cur_line = line;
    js_err(c, line > 0 ? line : c->cur_line, msg);
}

bool js_tick(jctx *c) {
    if (c->err[0]) return false;
    if (++c->steps > 200000) {
        js_err(c, c->cur_line, "execution limit exceeded (possible infinite loop)");
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- values */

jval js_undef(void) { jval v; memset(&v, 0, sizeof v); v.t = JT_UNDEF; return v; }
jval js_null(void) { jval v; memset(&v, 0, sizeof v); v.t = JT_NULL; return v; }
jval js_bool(bool b) { jval v; memset(&v, 0, sizeof v); v.t = JT_BOOL; v.u.b = b; return v; }
jval js_num(jnum n) { jval v; memset(&v, 0, sizeof v); v.t = JT_NUM; v.u.n = n; return v; }
jval js_int(int64_t i) { return js_num(js_num_from_i64(i)); }
jval js_str(char *s) { jval v; memset(&v, 0, sizeof v); v.t = JT_STR; v.u.s = s; return v; }
jval js_obj(jobj *o) { jval v; memset(&v, 0, sizeof v); v.t = JT_OBJ; v.u.o = o; return v; }
jval js_func(jfunc *f) { jval v; memset(&v, 0, sizeof v); v.t = JT_FUNC; v.u.f = f; return v; }

jobj *js_obj_new(jctx *c) { return js_alloc(c, sizeof(jobj)); }

jobj *js_array_new(jctx *c, int cap) {
    jobj *o = js_obj_new(c);
    if (!o) return NULL;
    o->array = true;
    o->cap = cap > 0 ? cap : 4;
    o->items = js_alloc(c, sizeof(jval) * (size_t)o->cap);
    if (c->err[0]) { o->cap = 0; o->items = NULL; }
    return o;
}

void js_array_grow(jctx *c, jobj *o, int want) {
    if (!o || !o->array || want <= o->cap || c->err[0]) return;
    int ncap = o->cap > 0 ? o->cap : 4;
    while (ncap < want) ncap *= 2;
    jval *items = js_alloc(c, sizeof(jval) * (size_t)ncap);
    if (!items || c->err[0]) return;
    for (int i = 0; i < o->length; i++) items[i] = o->items[i];
    o->items = items;
    o->cap = ncap;
}

jval js_array_get(jobj *o, int i) {
    if (!o || !o->array || i < 0 || i >= o->length) return js_undef();
    return o->items[i];
}

void js_array_set(jctx *c, jobj *o, int i, jval v) {
    if (!o || !o->array || i < 0 || !o->items || c->err[0]) return;
    if (i >= o->cap) js_array_grow(c, o, i + 1);
    if (!o->items || i >= o->cap) return;
    if (i >= o->length) {
        for (int k = o->length; k < i; k++) o->items[k] = js_undef();
        o->length = i + 1;
    }
    o->items[i] = v;
}

void js_array_push(jctx *c, jobj *o, jval v) {
    if (!o || !o->array) return;
    js_array_set(c, o, o->length, v);
}

jprop *js_obj_find(jobj *o, const char *key) {
    if (!o || !key) return NULL;
    for (jprop *p = o->props; p; p = p->next)
        if (!strcmp(p->key, key)) return p;
    return NULL;
}

jval js_obj_get_own(jobj *o, const char *key) {
    jprop *p = js_obj_find(o, key);
    return p ? p->val : js_undef();
}

bool js_obj_has(jobj *o, const char *key) { return js_obj_find(o, key) != NULL; }

void js_obj_set(jctx *c, jobj *o, const char *key, jval v) {
    if (!o || !key) return;
    jprop *p = js_obj_find(o, key);
    if (p) { p->val = v; return; }
    p = js_alloc(c, sizeof *p);
    if (!p) return;
    p->key = js_strdup(c, key);
    p->val = v;
    p->next = NULL;
    /* Keep insertion order: JSON and for-in expose the order the script
     * built the object in, which is observable behaviour. */
    jprop **tail = &o->props;
    while (*tail) tail = &(*tail)->next;
    *tail = p;
}

bool js_key_index(const char *key, int *out) {
    if (!key || !*key) return false;
    if (key[0] == '0' && key[1]) return false;
    int64_t v = 0;
    for (const char *p = key; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (*p - '0');
        if (v > 1000000) return false;
    }
    if (out) *out = (int)v;
    return true;
}

/* ---------------------------------------------------------------- scopes */

jscope *js_scope_new(jctx *c, jscope *parent) {
    jscope *s = js_alloc(c, sizeof *s);
    if (s) s->parent = parent;
    return s;
}

jvar *js_scope_find(jscope *s, const char *name) {
    for (; s; s = s->parent)
        for (jvar *v = s->vars; v; v = v->next)
            if (!strcmp(v->name, name)) return v;
    return NULL;
}

void js_scope_def(jctx *c, jscope *s, const char *name, jval val) {
    if (!s || !name) return;
    jvar *v = js_scope_find(s, name);
    if (v) { v->val = val; return; }
    v = js_alloc(c, sizeof *v);
    if (!v) return;
    v->name = js_strdup(c, name);
    v->val = val;
    v->next = s->vars;
    s->vars = v;
}

void js_global_set(jctx *c, const char *name, jval val) {
    if (!c->global) return;
    jvar *v = js_scope_find(c->global, name);
    if (v) { v->val = val; return; }
    js_scope_def(c, c->global, name, val);
}

/* ------------------------------------------------------------- public API */

int js_eval(const char *src, stream_t *out, char *err, size_t errcap) {
    jctx c;
    memset(&c, 0, sizeof c);
    c.out = out ? out : stream_null();
    c.cur_line = 1;

    jstmt **items = NULL;
    int n = 0;
    jscope *global = js_scope_new(&c, NULL);
    if (!global) {
        if (err && errcap) ksnprintf(err, errcap, "out of memory");
        return -ENOMEM;
    }
    c.global = global;
    js_install_globals(&c, global);

    if (!js_parse(&c, src, &items, &n) || c.err[0]) {
        if (err && errcap)
            ksnprintf(err, errcap, "%s", c.err[0] ? c.err : "parse error");
        js_arena_free(&c);
        return -EINVAL;
    }

    js_hoist(&c, global, items, n);
    /* Execute top-level statements here rather than through js_exec_block so
     * the value of the last expression statement is the script's result. */
    jcomp r = { C_NORMAL, js_undef() };
    for (int i = 0; i < n; i++) {
        r = js_exec_stmt(&c, global, items[i]);
        if (r.kind != C_NORMAL) break;
        if (items[i] && items[i]->t == S_EXPR) {
            c.last_value = r.v;
            c.last_set = true;
        }
    }
    if (r.kind == C_THROW && !c.err[0]) {
        char *s = js_to_string(&c, r.v);
        if (s && !strncmp(s, "line ", 5))
            ksnprintf(c.err, sizeof c.err, "%s", s);
        else
            js_err(&c, c.cur_line, s ? s : "uncaught exception");
    }
    if (c.err[0]) {
        if (err && errcap) ksnprintf(err, errcap, "%s", c.err);
        js_arena_free(&c);
        return -EINVAL;
    }
    if (c.last_set && c.last_value.t != JT_UNDEF) {
        char *s = js_to_string(&c, c.last_value);
        if (s && c.out) stream_printf(c.out, "%s\n", s);
    }
    js_arena_free(&c);
    return 0;
}

int js_run(const char *src, stream_t *out, char *err, size_t errcap) {
    return js_eval(src, out, err, errcap);
}
