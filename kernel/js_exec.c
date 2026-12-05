/* Spiral - JavaScript evaluator: statements, expressions, calls, coercion */
#include "js_impl.h"

typedef struct {
    int  kind;      /* 0 variable, 1 property */
    jvar *var;
    jval  obj;
    char *key;
} jref;

static jcomp err_to_throw(jctx *c) {
    if (c->has_pending) {
        c->has_pending = false;
        c->err[0] = 0;
        jcomp r = { C_THROW, c->pending_throw };
        return r;
    }
    char msg[224];
    ksnprintf(msg, sizeof msg, "%s", c->err[0] ? c->err : "runtime error");
    c->err[0] = 0;
    jval v = js_str(js_strdup(c, msg));
    jcomp r = { C_THROW, v };
    return r;
}

bool js_truthy(jval v) {
    switch (v.t) {
    case JT_UNDEF:
    case JT_NULL: return false;
    case JT_BOOL: return v.u.b;
    case JT_NUM:  return !js_num_is_zero(v.u.n) && !js_num_is_nan(v.u.n);
    case JT_STR:  return v.u.s && v.u.s[0];
    default:      return true;
    }
}

jnum js_to_number(jctx *c, jval v) {
    switch (v.t) {
    case JT_UNDEF: return js_num_nan();
    case JT_NULL:  return js_num_zero();
    case JT_BOOL:  return js_num_from_i64(v.u.b ? 1 : 0);
    case JT_NUM:   return v.u.n;
    case JT_STR: {
        const char *s = v.u.s ? v.u.s : "";
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        if (!*s) return js_num_zero();
        const char *end = s;
        jnum n;
        if (!js_num_parse(s, &end, &n)) return js_num_nan();
        while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
        if (*end) return js_num_nan();
        return n;
    }
    default: {
        char *s = js_to_string(c, v);
        return js_to_number(c, js_str(s));
    }
    }
}

bool js_to_bool(jctx *c, jval v) {
    UNUSED(c);
    return js_truthy(v);
}

char *js_array_join(jctx *c, jobj *o, const char *sep) {
    if (!o || !o->array) return js_strdup(c, "");
    size_t cap = 32;
    for (int i = 0; i < o->length; i++) {
        if (o->items[i].t == JT_STR) cap += strlen(o->items[i].u.s);
        else cap += 24;
        cap += 1;
    }
    char *buf = js_alloc(c, cap + 1);
    if (!buf) return js_strdup(c, "");
    size_t at = 0;
    for (int i = 0; i < o->length; i++) {
        if (i) {
            size_t sl = strlen(sep);
            for (size_t k = 0; k < sl && at + 1 < cap; k++) buf[at++] = sep[k];
        }
        jval it = o->items[i];
        if (it.t == JT_UNDEF || it.t == JT_NULL) continue;
        char *s = js_to_string(c, it);
        if (!s) continue;
        size_t sl = strlen(s);
        for (size_t k = 0; k < sl && at + 1 < cap; k++) buf[at++] = s[k];
    }
    buf[at] = 0;
    return buf;
}

char *js_to_string(jctx *c, jval v) {
    switch (v.t) {
    case JT_UNDEF: return js_strdup(c, "undefined");
    case JT_NULL:  return js_strdup(c, "null");
    case JT_BOOL:  return js_strdup(c, v.u.b ? "true" : "false");
    case JT_NUM: {
        char buf[64];
        js_num_format(v.u.n, buf, sizeof buf);
        return js_strdup(c, buf);
    }
    case JT_STR:
        return v.u.s ? v.u.s : js_strdup(c, "");
    case JT_OBJ:
        if (v.u.o && v.u.o->array) return js_array_join(c, v.u.o, ",");
        return js_strdup(c, "[object Object]");
    case JT_FUNC: {
        const char *name = v.u.f && v.u.f->name ? v.u.f->name : "";
        size_t n = strlen(name) + 24;
        char *s = js_alloc(c, n);
        if (!s) return js_strdup(c, "function");
        ksnprintf(s, n, "function %s() { [native code] }", name);
        return s;
    }
    }
    return js_strdup(c, "undefined");
}

bool js_strict_eq(jval a, jval b) {
    if (a.t != b.t) return false;
    switch (a.t) {
    case JT_UNDEF:
    case JT_NULL: return true;
    case JT_BOOL: return a.u.b == b.u.b;
    case JT_NUM:
        if (js_num_is_nan(a.u.n) || js_num_is_nan(b.u.n)) return false;
        return js_num_cmp(a.u.n, b.u.n, NULL) == 0;
    case JT_STR: return !strcmp(a.u.s ? a.u.s : "", b.u.s ? b.u.s : "");
    case JT_OBJ: return a.u.o == b.u.o;
    case JT_FUNC: return a.u.f == b.u.f;
    }
    return false;
}

static bool loose_eq(jctx *c, jval a, jval b) {
    if (a.t == b.t) return js_strict_eq(a, b);
    if ((a.t == JT_NULL && b.t == JT_UNDEF) || (a.t == JT_UNDEF && b.t == JT_NULL))
        return true;
    if (a.t == JT_BOOL) return loose_eq(c, js_num(js_num_from_i64(a.u.b ? 1 : 0)), b);
    if (b.t == JT_BOOL) return loose_eq(c, a, js_num(js_num_from_i64(b.u.b ? 1 : 0)));
    if (a.t == JT_NUM && b.t == JT_STR) return loose_eq(c, a, js_num(js_to_number(c, b)));
    if (a.t == JT_STR && b.t == JT_NUM) return loose_eq(c, js_num(js_to_number(c, a)), b);
    if (a.t == JT_OBJ && b.t != JT_OBJ)
        return loose_eq(c, js_str(js_to_string(c, a)), b);
    if (a.t != JT_OBJ && b.t == JT_OBJ)
        return loose_eq(c, a, js_str(js_to_string(c, b)));
    return false;
}

static const char *type_name(jval v) {
    switch (v.t) {
    case JT_UNDEF: return "undefined";
    case JT_NULL: return "object";
    case JT_BOOL: return "boolean";
    case JT_NUM: return "number";
    case JT_STR: return "string";
    case JT_FUNC: return "function";
    case JT_OBJ: return "object";
    }
    return "undefined";
}

jval js_get_prop(jctx *c, jval base, const char *key) {
    if (!key) key = "";
    if (base.t == JT_UNDEF || base.t == JT_NULL) {
        js_errf(c, c->cur_line, "cannot read property '%s' of %s",
                key, base.t == JT_UNDEF ? "undefined" : "null");
        return js_undef();
    }
    if (base.t == JT_OBJ) {
        jobj *o = base.u.o;
        if (o && o->array) {
            if (!strcmp(key, "length")) return js_int(o->length);
            int idx;
            if (js_key_index(key, &idx)) return js_array_get(o, idx);
        }
        jprop *p = js_obj_find(o, key);
        if (p) return p->val;
        bool found = false;
        jval b = js_builtin_get(c, base, key, &found);
        if (found) return b;
        return js_undef();
    }
    if (base.t == JT_STR) {
        if (!strcmp(key, "length")) return js_int((int64_t)strlen(base.u.s ? base.u.s : ""));
        int idx;
        if (js_key_index(key, &idx)) {
            const char *s = base.u.s ? base.u.s : "";
            if (idx >= 0 && idx < (int)strlen(s)) {
                char *ch = js_alloc(c, 2);
                ch[0] = s[idx]; ch[1] = 0;
                return js_str(ch);
            }
            return js_undef();
        }
        bool found = false;
        jval b = js_builtin_get(c, base, key, &found);
        return found ? b : js_undef();
    }
    if (base.t == JT_NUM || base.t == JT_BOOL || base.t == JT_FUNC) {
        bool found = false;
        jval b = js_builtin_get(c, base, key, &found);
        return found ? b : js_undef();
    }
    return js_undef();
}

void js_set_prop(jctx *c, jval base, const char *key, jval v) {
    if (!key) return;
    if (base.t == JT_OBJ && base.u.o) {
        jobj *o = base.u.o;
        if (o->array) {
            if (!strcmp(key, "length")) {
                int n = (int)js_num_to_i64(js_to_number(c, v));
                if (n < 0 || n > 100000) {
                    js_err(c, c->cur_line, "invalid array length");
                    return;
                }
                if (n < o->length) o->length = n;
                else while (o->length < n) js_array_push(c, o, js_undef());
                return;
            }
            int idx;
            if (js_key_index(key, &idx)) { js_array_set(c, o, idx, v); return; }
        }
        js_obj_set(c, o, key, v);
        return;
    }
    if (base.t == JT_UNDEF || base.t == JT_NULL) {
        js_err(c, c->cur_line, "cannot set a property on null or undefined");
        return;
    }
    /* primitives are not writable in this engine */
}

static bool ref_resolve(jctx *c, jscope *s, jnode *n, jref *r, bool for_write) {
    memset(r, 0, sizeof *r);
    if (!n) return false;
    if (n->t == E_IDENT) {
        jvar *v = js_scope_find(s, n->u.ident.name);
        if (!v) {
            if (for_write) {
                js_scope_def(c, c->global, n->u.ident.name, js_undef());
                v = js_scope_find(c->global, n->u.ident.name);
            } else {
                js_errf(c, n->line, "%s is not defined", n->u.ident.name);
                return false;
            }
        }
        r->kind = 0;
        r->var = v;
        return true;
    }
    if (n->t == E_MEMBER || n->t == E_INDEX) {
        jval obj = n->t == E_MEMBER ? js_eval_node(c, s, n->u.member.obj)
                                    : js_eval_node(c, s, n->u.index.obj);
        if (c->err[0]) return false;
        char *key = n->t == E_MEMBER ? n->u.member.name
                                     : js_to_string(c, js_eval_node(c, s, n->u.index.index));
        if (c->err[0]) return false;
        r->kind = 1;
        r->obj = obj;
        r->key = key;
        return true;
    }
    js_err(c, n->line, "expression is not assignable");
    return false;
}

static jval ref_read(jctx *c, jref *r) {
    if (r->kind == 0) {
        if (!r->var) { js_err(c, c->cur_line, "unbound variable"); return js_undef(); }
        return r->var->val;
    }
    return js_get_prop(c, r->obj, r->key);
}

static void ref_write(jctx *c, jref *r, jval v) {
    if (r->kind == 0) {
        if (r->var) r->var->val = v;
        return;
    }
    js_set_prop(c, r->obj, r->key, v);
}

static jval apply_binary(jctx *c, jop op, jval a, jval b, int line) {
    switch (op) {
    case OP_ADD: {
        if (a.t == JT_STR || b.t == JT_STR) {
            char *sa = js_to_string(c, a);
            char *sb = js_to_string(c, b);
            size_t la = strlen(sa), lb = strlen(sb);
            char *s = js_alloc(c, la + lb + 1);
            if (!s) return js_undef();
            memcpy(s, sa, la);
            memcpy(s + la, sb, lb + 1);
            return js_str(s);
        }
        return js_num(js_num_add(js_to_number(c, a), js_to_number(c, b)));
    }
    case OP_SUB: return js_num(js_num_sub(js_to_number(c, a), js_to_number(c, b)));
    case OP_MUL: return js_num(js_num_mul(js_to_number(c, a), js_to_number(c, b)));
    case OP_DIV: return js_num(js_num_div(js_to_number(c, a), js_to_number(c, b)));
    case OP_MOD: return js_num(js_num_mod(js_to_number(c, a), js_to_number(c, b)));
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
        if (a.t == JT_STR && b.t == JT_STR) {
            int cmp = strcmp(a.u.s ? a.u.s : "", b.u.s ? b.u.s : "");
            bool r = op == OP_LT ? cmp < 0 : op == OP_LE ? cmp <= 0 :
                     op == OP_GT ? cmp > 0 : cmp >= 0;
            return js_bool(r);
        }
        bool un = false;
        int cmp = js_num_cmp(js_to_number(c, a), js_to_number(c, b), &un);
        if (un) return js_bool(false);
        bool r = op == OP_LT ? cmp < 0 : op == OP_LE ? cmp <= 0 :
                 op == OP_GT ? cmp > 0 : cmp >= 0;
        return js_bool(r);
    }
    case OP_EQ: return js_bool(loose_eq(c, a, b));
    case OP_NE: return js_bool(!loose_eq(c, a, b));
    case OP_SEQ: return js_bool(js_strict_eq(a, b));
    case OP_SNE: return js_bool(!js_strict_eq(a, b));
    case OP_IN: {
        if (b.t != JT_OBJ) { js_err(c, line, "'in' needs an object"); return js_bool(false); }
        char *k = js_to_string(c, a);
        if (b.u.o && b.u.o->array) {
            int idx;
            if (!strcmp(k, "length")) return js_bool(true);
            if (js_key_index(k, &idx)) return js_bool(idx >= 0 && idx < b.u.o->length);
        }
        return js_bool(js_obj_has(b.u.o, k));
    }
    default:
        js_err(c, line, "unsupported operator");
        return js_undef();
    }
}

jval js_call_value(jctx *c, jval fn, jval thisv, jval *args, int argc, int line) {
    if (fn.t != JT_FUNC || !fn.u.f) {
        js_errf(c, line, "value is not a function (it is %s)", type_name(fn));
        return js_undef();
    }
    jfunc *f = fn.u.f;
    if (f->builtin) {
        jval r = f->fn(c, thisv, args, argc);
        return r;
    }
    if (++c->depth > 120) {
        js_err(c, line, "too much recursion");
        c->depth--;
        return js_undef();
    }
    int saved = c->cur_line;
    c->cur_line = line;
    jscope *s = js_scope_new(c, f->env ? f->env : c->global);
    if (!s) { c->depth--; return js_undef(); }
    js_scope_def(c, s, "this", thisv);
    for (int i = 0; i < f->nparams; i++) {
        jval v = i < argc ? args[i] : js_undef();
        js_scope_def(c, s, f->params[i], v);
    }
    jobj *argv = js_array_new(c, argc > 0 ? argc : 1);
    if (argv) {
        for (int i = 0; i < argc; i++) js_array_push(c, argv, args[i]);
        js_scope_def(c, s, "arguments", js_obj(argv));
    }
    js_hoist(c, s, f->body, f->nbody);
    jcomp r = js_exec_block(c, s, f->body, f->nbody);
    c->depth--;
    c->cur_line = saved;
    if (r.kind == C_THROW) {
        if (!c->err[0]) {
            char *msg = js_to_string(c, r.v);
            c->pending_throw = r.v;
            c->has_pending = true;
            if (msg && !strncmp(msg, "line ", 5))
                ksnprintf(c->err, sizeof c->err, "%s", msg);
            else
                js_err(c, line, msg ? msg : "uncaught exception");
        }
        return js_undef();
    }
    if (r.kind == C_RETURN) return r.v;
    return js_undef();
}

jval js_construct(jctx *c, jval fn, jval *args, int argc, int line) {
    if (fn.t != JT_FUNC || !fn.u.f) {
        js_errf(c, line, "value is not a constructor (it is %s)", type_name(fn));
        return js_undef();
    }
    /* Built-in constructors produce their own value. */
    if (fn.u.f->builtin) {
        jval r = js_call_value(c, fn, js_undef(), args, argc, line);
        if (r.t == JT_OBJ || r.t == JT_FUNC) return r;
        return r;
    }
    jobj *o = js_obj_new(c);
    jval obj = js_obj(o);
    jval r = js_call_value(c, fn, obj, args, argc, line);
    if (c->err[0]) return js_undef();
    if (r.t == JT_OBJ || r.t == JT_FUNC) return r;
    return obj;
}

static jval eval_member(jctx *c, jscope *s, jnode *n) {
    jval base = js_eval_node(c, s, n->u.member.obj);
    if (c->err[0]) return js_undef();
    return js_get_prop(c, base, n->u.member.name);
}

static jval eval_index(jctx *c, jscope *s, jnode *n) {
    jval base = js_eval_node(c, s, n->u.index.obj);
    if (c->err[0]) return js_undef();
    jval key = js_eval_node(c, s, n->u.index.index);
    if (c->err[0]) return js_undef();
    char *k = js_to_string(c, key);
    return js_get_prop(c, base, k);
}

jval js_eval_node(jctx *c, jscope *s, jnode *n) {
    if (!n || c->err[0]) return js_undef();
    c->cur_line = n->line;
    if (!js_tick(c)) return js_undef();

    switch (n->t) {
    case E_NUM: return js_num(n->u.num);
    case E_STR: return js_str(n->u.str);
    case E_BOOL: return js_bool(n->u.b);
    case E_NULL: return js_null();
    case E_UNDEF: return js_undef();
    case E_IDENT: {
        jvar *v = js_scope_find(s, n->u.ident.name);
        if (!v) {
            js_errf(c, n->line, "%s is not defined", n->u.ident.name);
            return js_undef();
        }
        return v->val;
    }
    case E_THIS: {
        jvar *v = js_scope_find(s, "this");
        return v ? v->val : js_undef();
    }
    case E_ARRAY: {
        jobj *o = js_array_new(c, n->u.array.n > 0 ? n->u.array.n : 1);
        if (!o) return js_undef();
        for (int i = 0; i < n->u.array.n; i++) {
            jval v = js_eval_node(c, s, n->u.array.items[i]);
            if (c->err[0]) return js_undef();
            js_array_push(c, o, v);
        }
        return js_obj(o);
    }
    case E_OBJECT: {
        jobj *o = js_obj_new(c);
        if (!o) return js_undef();
        for (int i = 0; i < n->u.object.n; i++) {
            jval v = js_eval_node(c, s, n->u.object.vals[i]);
            if (c->err[0]) return js_undef();
            js_obj_set(c, o, n->u.object.keys[i], v);
        }
        return js_obj(o);
    }
    case E_FUNC: {
        jfunc *f = js_alloc(c, sizeof *f);
        if (!f) return js_undef();
        *f = *n->u.func.fn;
        f->env = s;
        return js_func(f);
    }
    case E_UNARY: {
        int op = n->u.unary.op;
        if (op == U_TYPEOF) {
            if (n->u.unary.a && n->u.unary.a->t == E_IDENT) {
                jvar *v = js_scope_find(s, n->u.unary.a->u.ident.name);
                return js_str(js_strdup(c, v ? type_name(v->val) : "undefined"));
            }
            jval v = js_eval_node(c, s, n->u.unary.a);
            if (c->err[0]) return js_undef();
            return js_str(js_strdup(c, type_name(v)));
        }
        if (op == U_DELETE) {
            jref r;
            if (n->u.unary.a && (n->u.unary.a->t == E_MEMBER || n->u.unary.a->t == E_INDEX)) {
                if (!ref_resolve(c, s, n->u.unary.a, &r, false)) return js_bool(false);
                if (r.kind == 1 && r.obj.t == JT_OBJ && r.obj.u.o) {
                    jprop **pp = &r.obj.u.o->props;
                    while (*pp) {
                        if (!strcmp((*pp)->key, r.key)) { *pp = (*pp)->next; return js_bool(true); }
                        pp = &(*pp)->next;
                    }
                }
                return js_bool(true);
            }
            js_eval_node(c, s, n->u.unary.a);
            return js_bool(true);
        }
        jval v = js_eval_node(c, s, n->u.unary.a);
        if (c->err[0]) return js_undef();
        if (op == U_NOT) return js_bool(!js_truthy(v));
        if (op == U_NEG) return js_num(js_num_neg(js_to_number(c, v)));
        if (op == U_POS) return js_num(js_to_number(c, v));
        if (op == U_VOID) return js_undef();
        js_err(c, n->line, "unsupported unary operator");
        return js_undef();
    }
    case E_BINARY: {
        if (n->u.binary.op == OP_AND) {
            jval a = js_eval_node(c, s, n->u.binary.a);
            if (c->err[0]) return js_undef();
            if (!js_truthy(a)) return a;
            return js_eval_node(c, s, n->u.binary.b);
        }
        if (n->u.binary.op == OP_OR) {
            jval a = js_eval_node(c, s, n->u.binary.a);
            if (c->err[0]) return js_undef();
            if (js_truthy(a)) return a;
            return js_eval_node(c, s, n->u.binary.b);
        }
        jval a = js_eval_node(c, s, n->u.binary.a);
        if (c->err[0]) return js_undef();
        jval b = js_eval_node(c, s, n->u.binary.b);
        if (c->err[0]) return js_undef();
        return apply_binary(c, n->u.binary.op, a, b, n->line);
    }
    case E_ASSIGN: {
        jref r;
        if (!ref_resolve(c, s, n->u.assign.target, &r, true)) return js_undef();
        jval v = js_eval_node(c, s, n->u.assign.value);
        if (c->err[0]) return js_undef();
        if (n->u.assign.op > 0) {
            jval old = ref_read(c, &r);
            if (c->err[0]) return js_undef();
            v = apply_binary(c, (jop)(n->u.assign.op - 1), old, v, n->line);
        }
        ref_write(c, &r, v);
        return v;
    }
    case E_TERNARY: {
        jval cond = js_eval_node(c, s, n->u.ternary.cond);
        if (c->err[0]) return js_undef();
        return js_eval_node(c, s, js_truthy(cond) ? n->u.ternary.then : n->u.ternary.els);
    }
    case E_CALL: {
        jval callee;
        jval thisv = js_undef();
        if (n->u.call.callee->t == E_MEMBER) {
            jval base = js_eval_node(c, s, n->u.call.callee->u.member.obj);
            if (c->err[0]) return js_undef();
            callee = js_get_prop(c, base, n->u.call.callee->u.member.name);
            thisv = base;
        } else if (n->u.call.callee->t == E_INDEX) {
            jval base = js_eval_node(c, s, n->u.call.callee->u.index.obj);
            if (c->err[0]) return js_undef();
            jval key = js_eval_node(c, s, n->u.call.callee->u.index.index);
            if (c->err[0]) return js_undef();
            char *k = js_to_string(c, key);
            callee = js_get_prop(c, base, k);
            thisv = base;
        } else {
            callee = js_eval_node(c, s, n->u.call.callee);
        }
        if (c->err[0]) return js_undef();
        jval stack_args[8];
        jval *args = n->u.call.n <= 8 ? stack_args : js_alloc(c, sizeof(jval) * (size_t)n->u.call.n);
        if (!args) return js_undef();
        for (int i = 0; i < n->u.call.n; i++) {
            args[i] = js_eval_node(c, s, n->u.call.args[i]);
            if (c->err[0]) return js_undef();
        }
        if (n->u.call.is_new) return js_construct(c, callee, args, n->u.call.n, n->line);
        return js_call_value(c, callee, thisv, args, n->u.call.n, n->line);
    }
    case E_MEMBER: return eval_member(c, s, n);
    case E_INDEX: return eval_index(c, s, n);
    case E_NEW: {
        jval callee = js_eval_node(c, s, n->u.call.callee);
        if (c->err[0]) return js_undef();
        return js_construct(c, callee, NULL, 0, n->line);
    }
    case E_UPDATE: {
        jref r;
        if (!ref_resolve(c, s, n->u.update.target, &r, true)) return js_undef();
        jval old = ref_read(c, &r);
        if (c->err[0]) return js_undef();
        jnum nv = js_num_add(js_to_number(c, old), js_num_from_i64(n->u.update.op));
        jval v = js_num(nv);
        ref_write(c, &r, v);
        return n->u.update.prefix ? v : old;
    }
    case E_SEQ: {
        jval v = js_undef();
        for (int i = 0; i < n->u.seq.n; i++) {
            v = js_eval_node(c, s, n->u.seq.items[i]);
            if (c->err[0]) return js_undef();
        }
        return v;
    }
    }
    return js_undef();
}

/* ------------------------------------------------------------ statements */

static bool scope_has_local(jscope *s, const char *name) {
    for (jvar *v = s ? s->vars : NULL; v; v = v->next)
        if (!strcmp(v->name, name)) return true;
    return false;
}

void js_hoist(jctx *c, jscope *s, jstmt **items, int n) {
    for (int i = 0; i < n; i++) {
        jstmt *st = items[i];
        if (!st) continue;
        if (st->t == S_VAR) {
            /* var declarations exist from the start of the function, with the
             * value undefined until their statement runs. */
            for (int k = 0; k < st->u.var.n; k++)
                if (!scope_has_local(s, st->u.var.names[k]))
                    js_scope_def(c, s, st->u.var.names[k], js_undef());
        } else if (st->t == S_FUNC && st->u.func.name) {
            jfunc *f = js_alloc(c, sizeof *f);
            if (!f) continue;
            *f = *st->u.func.fn;
            f->env = s;
            js_scope_def(c, s, st->u.func.name, js_func(f));
        } else if (st->t == S_BLOCK) {
            js_hoist(c, s, st->u.block.items, st->u.block.n);
        }
    }
}

jcomp js_exec_block(jctx *c, jscope *s, jstmt **items, int n) {
    jcomp r = { C_NORMAL, js_undef() };
    for (int i = 0; i < n; i++) {
        if (!items[i]) continue;
        r = js_exec_stmt(c, s, items[i]);
        if (r.kind != C_NORMAL) return r;
        if (c->err[0]) return err_to_throw(c);
    }
    return r;
}

jcomp js_exec_stmt(jctx *c, jscope *s, jstmt *st) {
    jcomp ok = { C_NORMAL, js_undef() };
    if (!st) return ok;
    c->cur_line = st->line;
    if (!js_tick(c)) return err_to_throw(c);

    switch (st->t) {
    case S_EMPTY:
    case S_FUNC:
        return ok;
    case S_EXPR: {
        jval v = js_eval_node(c, s, st->u.expr);
        if (c->err[0]) return err_to_throw(c);
        ok.v = v;
        return ok;
    }
    case S_VAR: {
        for (int i = 0; i < st->u.var.n; i++) {
            jval v = st->u.var.inits[i] ? js_eval_node(c, s, st->u.var.inits[i]) : js_undef();
            if (c->err[0]) return err_to_throw(c);
            /* function-scoped: the nearest function scope is `s` because
             * blocks never create a scope */
            js_scope_def(c, s, st->u.var.names[i], v);
        }
        return ok;
    }
    case S_BLOCK:
        return js_exec_block(c, s, st->u.block.items, st->u.block.n);
    case S_IF: {
        jval cond = js_eval_node(c, s, st->u.ifs.cond);
        if (c->err[0]) return err_to_throw(c);
        if (js_truthy(cond)) return js_exec_stmt(c, s, st->u.ifs.then);
        if (st->u.ifs.els) return js_exec_stmt(c, s, st->u.ifs.els);
        return ok;
    }
    case S_WHILE: {
        for (;;) {
            jval cond = js_eval_node(c, s, st->u.loop.cond);
            if (c->err[0]) return err_to_throw(c);
            if (!js_truthy(cond)) break;
            jcomp r = js_exec_stmt(c, s, st->u.loop.body);
            if (r.kind == C_BREAK) break;
            if (r.kind == C_CONTINUE) continue;
            if (r.kind != C_NORMAL) return r;
        }
        return ok;
    }
    case S_DO: {
        for (;;) {
            jcomp r = js_exec_stmt(c, s, st->u.loop.body);
            if (r.kind == C_BREAK) break;
            if (r.kind != C_NORMAL && r.kind != C_CONTINUE) return r;
            jval cond = js_eval_node(c, s, st->u.loop.cond);
            if (c->err[0]) return err_to_throw(c);
            if (!js_truthy(cond)) break;
        }
        return ok;
    }
    case S_FOR: {
        if (st->u.fors.init) {
            jcomp r = js_exec_stmt(c, s, st->u.fors.init);
            if (r.kind != C_NORMAL) return r;
        }
        for (;;) {
            if (st->u.fors.cond) {
                jval cond = js_eval_node(c, s, st->u.fors.cond);
                if (c->err[0]) return err_to_throw(c);
                if (!js_truthy(cond)) break;
            }
            jcomp r = js_exec_stmt(c, s, st->u.fors.body);
            if (r.kind == C_BREAK) break;
            if (r.kind != C_NORMAL && r.kind != C_CONTINUE) return r;
            if (st->u.fors.step) {
                js_eval_node(c, s, st->u.fors.step);
                if (c->err[0]) return err_to_throw(c);
            }
        }
        return ok;
    }
    case S_FORIN: {
        jval obj = js_eval_node(c, s, st->u.forin.obj);
        if (c->err[0]) return err_to_throw(c);
        if (obj.t == JT_OBJ && obj.u.o) {
            jobj *o = obj.u.o;
            if (o->array) {
                for (int i = 0; i < o->length; i++) {
                    char key[24];
                    ksnprintf(key, sizeof key, "%d", i);
                    js_scope_def(c, s, st->u.forin.name, js_str(js_strdup(c, key)));
                    jcomp r = js_exec_stmt(c, s, st->u.forin.body);
                    if (r.kind == C_BREAK) break;
                    if (r.kind == C_CONTINUE) continue;
                    if (r.kind != C_NORMAL) return r;
                }
            } else {
                for (jprop *p = o->props; p; p = p->next) {
                    js_scope_def(c, s, st->u.forin.name, js_str(p->key));
                    jcomp r = js_exec_stmt(c, s, st->u.forin.body);
                    if (r.kind == C_BREAK) break;
                    if (r.kind == C_CONTINUE) continue;
                    if (r.kind != C_NORMAL) return r;
                }
            }
        }
        return ok;
    }
    case S_RETURN: {
        jcomp r;
        r.kind = C_RETURN;
        r.v = st->u.ret.value ? js_eval_node(c, s, st->u.ret.value) : js_undef();
        if (c->err[0]) return err_to_throw(c);
        return r;
    }
    case S_BREAK: { jcomp r = { C_BREAK, js_undef() }; return r; }
    case S_CONTINUE: { jcomp r = { C_CONTINUE, js_undef() }; return r; }
    case S_THROW: {
        jval v = js_eval_node(c, s, st->u.thr.value);
        if (c->err[0]) return err_to_throw(c);
        jcomp r = { C_THROW, v };
        return r;
    }
    case S_TRY: {
        jcomp r = js_exec_stmt(c, s, st->u.trys.tryb);
        if (r.kind == C_THROW && st->u.trys.catchb) {
            jscope *cs = s;
            js_scope_def(c, cs, st->u.trys.catch_name, r.v);
            r = js_exec_stmt(c, cs, st->u.trys.catchb);
        }
        if (st->u.trys.finallyb) {
            jcomp f = js_exec_stmt(c, s, st->u.trys.finallyb);
            if (f.kind != C_NORMAL) return f;
        }
        return r;
    }
    }
    return ok;
}
