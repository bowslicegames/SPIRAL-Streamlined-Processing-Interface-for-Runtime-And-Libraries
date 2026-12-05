/* Spiral - JavaScript standard library (ES5 subset) */
#include "js_impl.h"

char *js_array_join(jctx *c, jobj *o, const char *sep);
bool js_strict_eq(jval a, jval b);

static jval arg(jval *args, int argc, int i) {
    return i < argc ? args[i] : js_undef();
}

static jval mkfn(jctx *c, const char *name, jbuiltin fn) {
    jfunc *f = js_alloc(c, sizeof *f);
    if (!f) return js_undef();
    f->builtin = true;
    f->fn = fn;
    f->name = js_strdup(c, name);
    return js_func(f);
}

static jobj *this_array(jctx *c, jval t) {
    if (t.t != JT_OBJ || !t.u.o || !t.u.o->array) {
        js_err(c, c->cur_line, "array method called on a non-array");
        return NULL;
    }
    return t.u.o;
}

static char *this_string(jctx *c, jval t) {
    if (t.t != JT_STR) {
        js_err(c, c->cur_line, "string method called on a non-string");
        return NULL;
    }
    return t.u.s ? t.u.s : "";
}

/* ------------------------------------------------------------- array */

static jval arr_push(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    for (int i = 0; i < argc; i++) js_array_push(c, o, args[i]);
    return js_int(o->length);
}

static jval arr_pop(jctx *c, jval t, jval *args, int argc) {
    UNUSED(args); UNUSED(argc);
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    if (o->length == 0) return js_undef();
    jval v = o->items[o->length - 1];
    o->length--;
    return v;
}

static jval arr_join(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    char *sep = argc > 0 && args[0].t != JT_UNDEF ? js_to_string(c, args[0]) : js_strdup(c, ",");
    return js_str(js_array_join(c, o, sep ? sep : ","));
}

static jval arr_indexof(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    int start = argc > 1 ? (int)js_num_to_i64(js_to_number(c, args[1])) : 0;
    if (start < 0) start += o->length;
    if (start < 0) start = 0;
    for (int i = start; i < o->length; i++)
        if (js_strict_eq(o->items[i], arg(args, argc, 0))) return js_int(i);
    return js_int(-1);
}

static jval arr_slice(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    int len = o->length;
    int start = argc > 0 ? (int)js_num_to_i64(js_to_number(c, args[0])) : 0;
    int end = argc > 1 && args[1].t != JT_UNDEF ? (int)js_num_to_i64(js_to_number(c, args[1])) : len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end < start) end = start;
    jobj *r = js_array_new(c, end - start > 0 ? end - start : 1);
    for (int i = start; i < end; i++) js_array_push(c, r, o->items[i]);
    return js_obj(r);
}

static jval arr_splice(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    int len = o->length;
    int start = argc > 0 ? (int)js_num_to_i64(js_to_number(c, args[0])) : 0;
    if (start < 0) start += len;
    if (start < 0) start = 0;
    if (start > len) start = len;
    int del = argc > 1 ? (int)js_num_to_i64(js_to_number(c, args[1])) : len - start;
    if (del < 0) del = 0;
    if (start + del > len) del = len - start;
    int ins = argc > 2 ? argc - 2 : 0;
    jobj *removed = js_array_new(c, del > 0 ? del : 1);
    for (int i = 0; i < del; i++) js_array_push(c, removed, o->items[start + i]);
    int nlen = len - del + ins;
    jobj *out = js_array_new(c, nlen > 0 ? nlen : 1);
    for (int i = 0; i < start; i++) js_array_push(c, out, o->items[i]);
    for (int i = 0; i < ins; i++) js_array_push(c, out, args[2 + i]);
    for (int i = start + del; i < len; i++) js_array_push(c, out, o->items[i]);
    o->items = out->items;
    o->length = out->length;
    o->cap = out->cap;
    return js_obj(removed);
}

static jval arr_foreach(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    jval cb = arg(args, argc, 0);
    for (int i = 0; i < o->length; i++) {
        jval a[3] = { o->items[i], js_int(i), js_obj(o) };
        js_call_value(c, cb, js_undef(), a, 3, c->cur_line);
        if (c->err[0]) return js_undef();
    }
    return js_undef();
}

static jval arr_map(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    jval cb = arg(args, argc, 0);
    jobj *r = js_array_new(c, o->length > 0 ? o->length : 1);
    for (int i = 0; i < o->length; i++) {
        jval a[3] = { o->items[i], js_int(i), js_obj(o) };
        jval v = js_call_value(c, cb, js_undef(), a, 3, c->cur_line);
        if (c->err[0]) return js_undef();
        js_array_push(c, r, v);
    }
    return js_obj(r);
}

static jval arr_filter(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    jval cb = arg(args, argc, 0);
    jobj *r = js_array_new(c, 4);
    for (int i = 0; i < o->length; i++) {
        jval a[3] = { o->items[i], js_int(i), js_obj(o) };
        jval v = js_call_value(c, cb, js_undef(), a, 3, c->cur_line);
        if (c->err[0]) return js_undef();
        if (js_truthy(v)) js_array_push(c, r, o->items[i]);
    }
    return js_obj(r);
}

static jval arr_reduce(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    jval cb = arg(args, argc, 0);
    int i = 0;
    jval acc;
    if (argc > 1) {
        acc = args[1];
    } else {
        if (o->length == 0) {
            js_err(c, c->cur_line, "reduce of an empty array with no initial value");
            return js_undef();
        }
        acc = o->items[0];
        i = 1;
    }
    for (; i < o->length; i++) {
        jval a[4] = { acc, o->items[i], js_int(i), js_obj(o) };
        acc = js_call_value(c, cb, js_undef(), a, 4, c->cur_line);
        if (c->err[0]) return js_undef();
    }
    return acc;
}

static int sort_cmp(jctx *c, jval cmp, jval a, jval b) {
    if (cmp.t == JT_FUNC) {
        jval args[2] = { a, b };
        jval r = js_call_value(c, cmp, js_undef(), args, 2, c->cur_line);
        if (c->err[0]) return 0;
        jnum n = js_to_number(c, r);
        bool un = false;
        int cmpv = js_num_cmp(n, js_num_zero(), &un);
        return un ? 0 : cmpv;
    }
    char *sa = js_to_string(c, a);
    char *sb = js_to_string(c, b);
    return strcmp(sa ? sa : "", sb ? sb : "");
}

static jval arr_sort(jctx *c, jval t, jval *args, int argc) {
    jobj *o = this_array(c, t);
    if (!o) return js_undef();
    jval cmp = arg(args, argc, 0);
    for (int i = 1; i < o->length; i++) {
        jval key = o->items[i];
        int j = i - 1;
        while (j >= 0 && sort_cmp(c, cmp, o->items[j], key) > 0) {
            if (c->err[0]) return js_undef();
            o->items[j + 1] = o->items[j];
            j--;
        }
        o->items[j + 1] = key;
    }
    return js_obj(o);
}

/* ------------------------------------------------------------- string */

static jval str_charat(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    int i = (int)js_num_to_i64(js_to_number(c, arg(args, argc, 0)));
    if (i < 0 || i >= (int)strlen(s)) return js_str(js_strdup(c, ""));
    char *r = js_alloc(c, 2);
    r[0] = s[i];
    r[1] = 0;
    return js_str(r);
}

static jval str_indexof(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    char *needle = js_to_string(c, arg(args, argc, 0));
    int from = argc > 1 ? (int)js_num_to_i64(js_to_number(c, args[1])) : 0;
    int len = (int)strlen(s);
    if (from < 0) from = 0;
    for (int i = from; i <= len; i++) {
        int k = 0;
        while (needle[k] && i + k < len && s[i + k] == needle[k]) k++;
        if (!needle[k]) return js_int(i);
    }
    return js_int(-1);
}

static jval str_substr(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    int len = (int)strlen(s);
    int start = argc > 0 ? (int)js_num_to_i64(js_to_number(c, args[0])) : 0;
    int end = argc > 1 ? (int)js_num_to_i64(js_to_number(c, args[1])) : len;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if (start > len) start = len;
    if (end > len) end = len;
    if (start > end) { int tmp = start; start = end; end = tmp; }
    return js_str(js_strndup(c, s + start, (size_t)(end - start)));
}

static jval str_slice(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    int len = (int)strlen(s);
    int start = argc > 0 ? (int)js_num_to_i64(js_to_number(c, args[0])) : 0;
    int end = argc > 1 && args[1].t != JT_UNDEF ? (int)js_num_to_i64(js_to_number(c, args[1])) : len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end < start) end = start;
    return js_str(js_strndup(c, s + start, (size_t)(end - start)));
}

static jval str_split(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    jobj *r = js_array_new(c, 4);
    if (argc == 0 || args[0].t == JT_UNDEF) {
        js_array_push(c, r, js_str(js_strdup(c, s)));
        return js_obj(r);
    }
    char *sep = js_to_string(c, args[0]);
    size_t sl = strlen(sep);
    if (!sl) {
        for (const char *p = s; *p; p++) {
            char *one = js_alloc(c, 2);
            one[0] = *p; one[1] = 0;
            js_array_push(c, r, js_str(one));
        }
        return js_obj(r);
    }
    const char *p = s;
    for (;;) {
        const char *hit = strstr(p, sep);
        size_t n = hit ? (size_t)(hit - p) : strlen(p);
        js_array_push(c, r, js_str(js_strndup(c, p, n)));
        if (!hit) break;
        p = hit + sl;
    }
    return js_obj(r);
}

static jval str_replace(jctx *c, jval t, jval *args, int argc) {
    char *s = this_string(c, t);
    if (!s) return js_undef();
    char *needle = js_to_string(c, arg(args, argc, 0));
    char *repl = js_to_string(c, arg(args, argc, 1));
    char *hit = strstr(s, needle);
    if (!hit || !*needle) return js_str(js_strdup(c, s));
    size_t pre = (size_t)(hit - s);
    size_t nl = strlen(needle), rl = strlen(repl), sl = strlen(s);
    char *out = js_alloc(c, pre + rl + (sl - pre - nl) + 1);
    memcpy(out, s, pre);
    memcpy(out + pre, repl, rl);
    strcpy(out + pre + rl, hit + nl);
    return js_str(out);
}

static jval str_case(jctx *c, jval t, jval *args, int argc, bool upper) {
    UNUSED(args); UNUSED(argc);
    char *s = this_string(c, t);
    if (!s) return js_undef();
    char *r = js_strdup(c, s);
    for (char *p = r; *p; p++) {
        if (upper && *p >= 'a' && *p <= 'z') *p -= 32;
        if (!upper && *p >= 'A' && *p <= 'Z') *p += 32;
    }
    return js_str(r);
}

static jval str_upper(jctx *c, jval t, jval *args, int argc) { return str_case(c, t, args, argc, true); }
static jval str_lower(jctx *c, jval t, jval *args, int argc) { return str_case(c, t, args, argc, false); }

static jval str_trim(jctx *c, jval t, jval *args, int argc) {
    UNUSED(args); UNUSED(argc);
    char *s = this_string(c, t);
    if (!s) return js_undef();
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    return js_str(js_strndup(c, s, n));
}

/* ------------------------------------------------------------- number */

static jval num_tostring(jctx *c, jval t, jval *args, int argc) {
    UNUSED(args); UNUSED(argc);
    return js_str(js_to_string(c, t));
}

/* ------------------------------------------------------------ dispatch */

static struct {
    const char *name;
    jbuiltin fn;
} array_methods[] = {
    { "push", arr_push }, { "pop", arr_pop },
    { "join", arr_join }, { "indexOf", arr_indexof },
    { "slice", arr_slice }, { "splice", arr_splice }, { "forEach", arr_foreach },
    { "map", arr_map }, { "filter", arr_filter }, { "reduce", arr_reduce },
    { "sort", arr_sort },
};

static struct {
    const char *name;
    jbuiltin fn;
} string_methods[] = {
    { "charAt", str_charat },
    { "indexOf", str_indexof }, { "substring", str_substr }, { "slice", str_slice },
    { "split", str_split }, { "replace", str_replace }, { "toUpperCase", str_upper },
    { "toLowerCase", str_lower }, { "trim", str_trim }, { "toString", num_tostring },
};

static jval fn_call(jctx *c, jval t, jval *a, int n) {
    return js_call_value(c, t, n > 0 ? a[0] : js_undef(),
                         n > 1 ? a + 1 : NULL, n > 1 ? n - 1 : 0, c->cur_line);
}

static jval fn_apply(jctx *c, jval t, jval *a, int n) {
    jval thisv = n > 0 ? a[0] : js_undef();
    if (n < 2 || a[1].t == JT_UNDEF || a[1].t == JT_NULL)
        return js_call_value(c, t, thisv, NULL, 0, c->cur_line);
    if (a[1].t != JT_OBJ || !a[1].u.o || !a[1].u.o->array) {
        js_err(c, c->cur_line, "apply needs an array of arguments");
        return js_undef();
    }
    jobj *arr = a[1].u.o;
    return js_call_value(c, t, thisv, arr->items, arr->length, c->cur_line);
}

jval js_builtin_get(jctx *c, jval base, const char *key, bool *found) {
    if (found) *found = false;
    if (!key) return js_undef();
    if (base.t == JT_FUNC && base.u.f && base.u.f->props) {
        jprop *p = js_obj_find(base.u.f->props, key);
        if (p) { if (found) *found = true; return p->val; }
    }
    if (base.t == JT_OBJ && base.u.o && base.u.o->array) {
        for (size_t i = 0; i < ARRAY_LEN(array_methods); i++)
            if (!strcmp(key, array_methods[i].name)) {
                if (found) *found = true;
                return mkfn(c, array_methods[i].name, array_methods[i].fn);
            }
    }
    if (base.t == JT_STR) {
        for (size_t i = 0; i < ARRAY_LEN(string_methods); i++)
            if (!strcmp(key, string_methods[i].name)) {
                if (found) *found = true;
                return mkfn(c, string_methods[i].name, string_methods[i].fn);
            }
    }
    if (base.t == JT_NUM) {
        if (!strcmp(key, "toString")) { if (found) *found = true; return mkfn(c, "toString", num_tostring); }
    }
    if (base.t == JT_OBJ && !(base.u.o && base.u.o->array)) {
        if (!strcmp(key, "toString")) { if (found) *found = true; return mkfn(c, "toString", num_tostring); }
    }
    if (base.t == JT_FUNC) {
        if (!strcmp(key, "call")) { if (found) *found = true; return mkfn(c, "call", fn_call); }
        if (!strcmp(key, "apply")) { if (found) *found = true; return mkfn(c, "apply", fn_apply); }
        if (!strcmp(key, "name")) {
            if (found) *found = true;
            return js_str(js_strdup(c, base.u.f && base.u.f->name ? base.u.f->name : ""));
        }
        if (!strcmp(key, "length")) {
            if (found) *found = true;
            return js_int(base.u.f ? base.u.f->nparams : 0);
        }
    }
    return js_undef();
}

/* ------------------------------------------------------- global objects */

static jval math_floor(jctx *c, jval t, jval *a, int n) { UNUSED(t); return js_num(js_num_floor(js_to_number(c, arg(a, n, 0)))); }
static jval math_ceil(jctx *c, jval t, jval *a, int n) { UNUSED(t); return js_num(js_num_ceil(js_to_number(c, arg(a, n, 0)))); }
static jval math_round(jctx *c, jval t, jval *a, int n) { UNUSED(t); return js_num(js_num_round(js_to_number(c, arg(a, n, 0)))); }
static jval math_abs(jctx *c, jval t, jval *a, int n) { UNUSED(t); return js_num(js_num_abs(js_to_number(c, arg(a, n, 0)))); }

static jval math_minmax(jctx *c, jval *a, int n, bool want_max) {
    if (n == 0) return js_num(want_max ? js_num_inf(false) : js_num_inf(true));
    jnum best = js_to_number(c, a[0]);
    for (int i = 1; i < n; i++) {
        jnum v = js_to_number(c, a[i]);
        bool un = false;
        int cmp = js_num_cmp(v, best, &un);
        if (un) { best = js_num_nan(); break; }
        if (want_max ? cmp > 0 : cmp < 0) best = v;
    }
    return js_num(best);
}
static jval math_min(jctx *c, jval t, jval *a, int n) { UNUSED(t); return math_minmax(c, a, n, false); }
static jval math_max(jctx *c, jval t, jval *a, int n) { UNUSED(t); return math_minmax(c, a, n, true); }

static jval math_pow(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    jnum base = js_to_number(c, arg(a, n, 0));
    jnum exp = js_to_number(c, arg(a, n, 1));
    if (!js_num_is_int(exp)) return js_num(js_num_nan());
    return js_num(js_num_pow_int(base, js_num_to_i64(exp)));
}

static jval math_sqrt(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    return js_num(js_num_sqrt(js_to_number(c, arg(a, n, 0))));
}

static jval math_random(jctx *c, jval t, jval *a, int n) {
    UNUSED(c); UNUSED(t); UNUSED(a); UNUSED(n);
    uint64_t r = arch_random_u64() % 1000000000ULL;
    return js_num(js_num_mk((int64_t)r, -9));
}

/* ---------------------------------------------------------------- JSON */

typedef struct {
    char  *p;
    size_t len;
    size_t cap;
} jbuf;

static void buf_init(jctx *c, jbuf *b, size_t cap) {
    b->p = js_alloc(c, cap);
    b->len = 0;
    b->cap = b->p ? cap : 0;
    if (b->p) b->p[0] = 0;
}

static void buf_putc(jctx *c, jbuf *b, char ch) {
    if (b->len + 2 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 128;
        char *np = js_alloc(c, ncap);
        if (!np) return;
        memcpy(np, b->p, b->len + 1);
        b->p = np;
        b->cap = ncap;
    }
    b->p[b->len++] = ch;
    b->p[b->len] = 0;
}

static void buf_puts(jctx *c, jbuf *b, const char *s) {
    while (s && *s) buf_putc(c, b, *s++);
}

static void json_string(jctx *c, jbuf *b, const char *s) {
    buf_putc(c, b, '"');
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { buf_putc(c, b, '\\'); buf_putc(c, b, (char)ch); }
        else if (ch == '\n') buf_puts(c, b, "\\n");
        else if (ch == '\r') buf_puts(c, b, "\\r");
        else if (ch == '\t') buf_puts(c, b, "\\t");
        else if (ch < 0x20) {
            char tmp[8];
            ksnprintf(tmp, sizeof tmp, "\\u%04x", ch);
            buf_puts(c, b, tmp);
        } else buf_putc(c, b, (char)ch);
    }
    buf_putc(c, b, '"');
}

static bool json_write(jctx *c, jbuf *b, jval v, int depth);

static bool json_write_array(jctx *c, jbuf *b, jobj *o, int depth) {
    buf_putc(c, b, '[');
    for (int i = 0; i < o->length; i++) {
        if (i) buf_putc(c, b, ',');
        if (!json_write(c, b, o->items[i], depth + 1)) buf_puts(c, b, "null");
    }
    buf_putc(c, b, ']');
    return true;
}

static bool json_write_object(jctx *c, jbuf *b, jobj *o, int depth) {
    buf_putc(c, b, '{');
    bool first = true;
    for (jprop *p = o->props; p; p = p->next) {
        if (p->val.t == JT_UNDEF || p->val.t == JT_FUNC) continue;
        if (!first) buf_putc(c, b, ',');
        first = false;
        json_string(c, b, p->key);
        buf_putc(c, b, ':');
        if (!json_write(c, b, p->val, depth + 1)) buf_puts(c, b, "null");
    }
    buf_putc(c, b, '}');
    return true;
}

static bool json_write(jctx *c, jbuf *b, jval v, int depth) {
    if (depth > 40) { js_err(c, c->cur_line, "JSON nesting is too deep"); return false; }
    switch (v.t) {
    case JT_UNDEF: case JT_FUNC: return false;
    case JT_NULL: buf_puts(c, b, "null"); return true;
    case JT_BOOL: buf_puts(c, b, v.u.b ? "true" : "false"); return true;
    case JT_NUM: {
        if (js_num_is_nan(v.u.n) || js_num_is_inf(v.u.n)) { buf_puts(c, b, "null"); return true; }
        char tmp[64];
        js_num_format(v.u.n, tmp, sizeof tmp);
        buf_puts(c, b, tmp);
        return true;
    }
    case JT_STR: json_string(c, b, v.u.s); return true;
    case JT_OBJ:
        if (!v.u.o) { buf_puts(c, b, "null"); return true; }
        if (v.u.o->array) return json_write_array(c, b, v.u.o, depth);
        return json_write_object(c, b, v.u.o, depth);
    }
    return false;
}

static jval json_stringify(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    jbuf b;
    buf_init(c, &b, 128);
    if (!b.p) return js_undef();
    if (!json_write(c, &b, arg(a, n, 0), 0)) {
        if (c->err[0]) return js_undef();
        return js_undef();
    }
    return js_str(b.p);
}

typedef struct {
    const char *s;
    int i;
} jparse;

static void json_ws(jparse *p) {
    while (p->s[p->i] == ' ' || p->s[p->i] == '\t' ||
           p->s[p->i] == '\n' || p->s[p->i] == '\r') p->i++;
}

static bool json_value(jctx *c, jparse *p, jval *out, int depth);

static bool json_string_val(jctx *c, jparse *p, jval *out) {
    if (p->s[p->i] != '"') return false;
    p->i++;
    char *buf = js_alloc(c, strlen(p->s) + 1);
    size_t n = 0;
    while (p->s[p->i] && p->s[p->i] != '"') {
        char ch = p->s[p->i++];
        if (ch == '\\') {
            char e = p->s[p->i++];
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'u': {
                int v = 0, k = 0;
                while (k < 4 && p->s[p->i]) {
                    int d = p->s[p->i];
                    if (d >= '0' && d <= '9') d -= '0';
                    else if (d >= 'a' && d <= 'f') d = d - 'a' + 10;
                    else if (d >= 'A' && d <= 'F') d = d - 'A' + 10;
                    else break;
                    v = v * 16 + d;
                    p->i++; k++;
                }
                ch = v < 0x80 ? (char)v : '?';
                break;
            }
            default: ch = e; break;
            }
        }
        buf[n++] = ch;
    }
    if (p->s[p->i] != '"') { js_err(c, c->cur_line, "JSON string is unterminated"); return false; }
    p->i++;
    buf[n] = 0;
    *out = js_str(buf);
    return true;
}

static bool json_value(jctx *c, jparse *p, jval *out, int depth) {
    if (depth > 40) { js_err(c, c->cur_line, "JSON nesting is too deep"); return false; }
    json_ws(p);
    char ch = p->s[p->i];
    if (ch == '"') return json_string_val(c, p, out);
    if (ch == '{') {
        p->i++;
        jobj *o = js_obj_new(c);
        json_ws(p);
        if (p->s[p->i] == '}') { p->i++; *out = js_obj(o); return true; }
        for (;;) {
            json_ws(p);
            jval key;
            if (!json_string_val(c, p, &key)) return false;
            json_ws(p);
            if (p->s[p->i] != ':') { js_err(c, c->cur_line, "JSON object needs ':'"); return false; }
            p->i++;
            jval v;
            if (!json_value(c, p, &v, depth + 1)) return false;
            js_obj_set(c, o, key.u.s, v);
            json_ws(p);
            if (p->s[p->i] == ',') { p->i++; continue; }
            if (p->s[p->i] == '}') { p->i++; break; }
            js_err(c, c->cur_line, "JSON object needs ',' or '}'");
            return false;
        }
        *out = js_obj(o);
        return true;
    }
    if (ch == '[') {
        p->i++;
        jobj *o = js_array_new(c, 4);
        json_ws(p);
        if (p->s[p->i] == ']') { p->i++; *out = js_obj(o); return true; }
        for (;;) {
            jval v;
            if (!json_value(c, p, &v, depth + 1)) return false;
            js_array_push(c, o, v);
            json_ws(p);
            if (p->s[p->i] == ',') { p->i++; continue; }
            if (p->s[p->i] == ']') { p->i++; break; }
            js_err(c, c->cur_line, "JSON array needs ',' or ']'");
            return false;
        }
        *out = js_obj(o);
        return true;
    }
    if (!strncmp(p->s + p->i, "true", 4)) { p->i += 4; *out = js_bool(true); return true; }
    if (!strncmp(p->s + p->i, "false", 5)) { p->i += 5; *out = js_bool(false); return true; }
    if (!strncmp(p->s + p->i, "null", 4)) { p->i += 4; *out = js_null(); return true; }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        const char *end = NULL;
        jnum n;
        if (!js_num_parse(p->s + p->i, &end, &n)) return false;
        p->i = (int)(end - p->s);
        *out = js_num(n);
        return true;
    }
    js_err(c, c->cur_line, "invalid JSON value");
    return false;
}

static jval json_parse_fn(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    jval src = arg(a, n, 0);
    if (src.t != JT_STR) { js_err(c, c->cur_line, "JSON.parse needs a string"); return js_undef(); }
    jparse p = { src.u.s, 0 };
    jval v;
    if (!json_value(c, &p, &v, 0)) return js_undef();
    json_ws(&p);
    if (p.s[p.i]) { js_err(c, c->cur_line, "trailing characters after JSON"); return js_undef(); }
    return v;
}

/* ------------------------------------------------------------- globals */

static jval console_log(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    for (int i = 0; i < n; i++) {
        if (i) stream_printf(c->out, " ");
        stream_printf(c->out, "%s", js_to_string(c, a[i]));
    }
    stream_printf(c->out, "\n");
    return js_undef();
}

static jval global_parseint(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    char *s = js_to_string(c, arg(a, n, 0));
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    bool neg = false;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    int radix = n > 1 ? (int)js_num_to_i64(js_to_number(c, a[1])) : 10;
    if (radix == 0) radix = 10;
    if (radix < 2 || radix > 36) radix = 10;
    if (!strncmp(p, "0x", 2) || !strncmp(p, "0X", 2)) { radix = 16; p += 2; }
    int64_t v = 0;
    int digits = 0;
    while (*p) {
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') d = *p - 'A' + 10;
        else break;
        if (d >= radix) break;
        v = v * radix + d;
        digits++;
        p++;
    }
    if (!digits) return js_num(js_num_nan());
    return js_int(neg ? -v : v);
}

static jval global_parsefloat(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    char *s = js_to_string(c, arg(a, n, 0));
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    const char *end = NULL;
    jnum v;
    if (!js_num_parse(s, &end, &v)) return js_num(js_num_nan());
    return js_num(v);
}

static jval global_isnan(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    return js_bool(js_num_is_nan(js_to_number(c, arg(a, n, 0))));
}

static jval global_number(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    return js_num(js_to_number(c, arg(a, n, 0)));
}

static jval global_string(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    if (n == 0) return js_str(js_strdup(c, ""));
    return js_str(js_to_string(c, a[0]));
}

static jval global_boolean(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    return js_bool(n > 0 && js_truthy(a[0]));
}

static jval global_object(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    if (n > 0 && a[0].t == JT_OBJ) return a[0];
    jobj *o = js_obj_new(c);
    return js_obj(o);
}

static jval global_array(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    if (n == 1 && a[0].t == JT_NUM) {
        int64_t len = js_num_to_i64(a[0].u.n);
        if (len < 0 || len > 100000) { js_err(c, c->cur_line, "invalid array length"); return js_undef(); }
        jobj *o = js_array_new(c, (int)len > 0 ? (int)len : 1);
        for (int i = 0; i < len; i++) js_array_push(c, o, js_undef());
        return js_obj(o);
    }
    jobj *o = js_array_new(c, n > 0 ? n : 1);
    for (int i = 0; i < n; i++) js_array_push(c, o, a[i]);
    return js_obj(o);
}

static jval object_keys(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    jobj *r = js_array_new(c, 4);
    jval v = arg(a, n, 0);
    if (v.t == JT_OBJ && v.u.o) {
        jobj *o = v.u.o;
        if (o->array) {
            for (int i = 0; i < o->length; i++) {
                char key[24];
                ksnprintf(key, sizeof key, "%d", i);
                js_array_push(c, r, js_str(js_strdup(c, key)));
            }
        } else {
            for (jprop *p = o->props; p; p = p->next)
                js_array_push(c, r, js_str(p->key));
        }
    }
    return js_obj(r);
}

static jval global_isarray(jctx *c, jval t, jval *a, int n) {
    UNUSED(t);
    jval v = arg(a, n, 0);
    return js_bool(v.t == JT_OBJ && v.u.o && v.u.o->array);
}

static jval date_now(jctx *c, jval t, jval *a, int n) {
    UNUSED(c); UNUSED(t); UNUSED(a); UNUSED(n);
    return js_int((int64_t)arch_ticks_ms());
}

static jval mkctor(jctx *c, const char *name, jbuiltin fn) {
    jfunc *f = js_alloc(c, sizeof *f);
    if (!f) return js_undef();
    f->builtin = true;
    f->fn = fn;
    f->name = js_strdup(c, name);
    return js_func(f);
}

void js_install_globals(jctx *c, jscope *g) {
    js_scope_def(c, g, "undefined", js_undef());
    js_scope_def(c, g, "NaN", js_num(js_num_nan()));
    js_scope_def(c, g, "Infinity", js_num(js_num_inf(false)));

    jobj *math = js_obj_new(c);
    js_obj_set(c, math, "floor", mkfn(c, "floor", math_floor));
    js_obj_set(c, math, "ceil", mkfn(c, "ceil", math_ceil));
    js_obj_set(c, math, "round", mkfn(c, "round", math_round));
    js_obj_set(c, math, "abs", mkfn(c, "abs", math_abs));
    js_obj_set(c, math, "min", mkfn(c, "min", math_min));
    js_obj_set(c, math, "max", mkfn(c, "max", math_max));
    js_obj_set(c, math, "pow", mkfn(c, "pow", math_pow));
    js_obj_set(c, math, "sqrt", mkfn(c, "sqrt", math_sqrt));
    js_obj_set(c, math, "random", mkfn(c, "random", math_random));
    jnum pi;
    js_num_parse("3.141592653589793238", NULL, &pi);
    js_obj_set(c, math, "PI", js_num(pi));
    js_scope_def(c, g, "Math", js_obj(math));

    jobj *json = js_obj_new(c);
    js_obj_set(c, json, "stringify", mkfn(c, "stringify", json_stringify));
    js_obj_set(c, json, "parse", mkfn(c, "parse", json_parse_fn));
    js_scope_def(c, g, "JSON", js_obj(json));

    jobj *console = js_obj_new(c);
    js_obj_set(c, console, "log", mkfn(c, "log", console_log));
    js_scope_def(c, g, "console", js_obj(console));

    jobj *date = js_obj_new(c);
    js_obj_set(c, date, "now", mkfn(c, "now", date_now));
    js_scope_def(c, g, "Date", js_obj(date));

    jval Objectv = mkctor(c, "Object", global_object);
    if (Objectv.t == JT_FUNC) {
        jobj *st = js_obj_new(c);
        js_obj_set(c, st, "keys", mkfn(c, "keys", object_keys));
        Objectv.u.f->props = st;
    }
    js_scope_def(c, g, "Object", Objectv);

    jval Arrayv = mkctor(c, "Array", global_array);
    if (Arrayv.t == JT_FUNC) {
        jobj *st = js_obj_new(c);
        js_obj_set(c, st, "isArray", mkfn(c, "isArray", global_isarray));
        Arrayv.u.f->props = st;
    }
    js_scope_def(c, g, "Array", Arrayv);
    js_scope_def(c, g, "String", mkctor(c, "String", global_string));
    js_scope_def(c, g, "Number", mkctor(c, "Number", global_number));
    js_scope_def(c, g, "Boolean", mkctor(c, "Boolean", global_boolean));

    js_scope_def(c, g, "parseInt", mkfn(c, "parseInt", global_parseint));
    js_scope_def(c, g, "parseFloat", mkfn(c, "parseFloat", global_parsefloat));
    js_scope_def(c, g, "isNaN", mkfn(c, "isNaN", global_isnan));
}
