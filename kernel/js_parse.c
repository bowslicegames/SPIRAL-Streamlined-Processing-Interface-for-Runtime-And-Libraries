/* Spiral - JavaScript lexer and parser */
#include "js_impl.h"

static bool ident_start(int ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' || ch == '$';
}
static bool ident_char(int ch) {
    return ident_start(ch) || (ch >= '0' && ch <= '9');
}
static bool js_space(int ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == 0x0B;
}

void js_lex(jparser *p) {
    memset(&p->tok, 0, sizeof p->tok);
    p->prev_line = p->line;
    for (;;) {
        while (js_space((unsigned char)*p->p)) p->p++;
        if (*p->p == '\n') { p->line++; p->p++; continue; }
        if (p->p[0] == '/' && p->p[1] == '/') {
            while (*p->p && *p->p != '\n') p->p++;
            continue;
        }
        if (p->p[0] == '/' && p->p[1] == '*') {
            p->p += 2;
            while (*p->p && !(p->p[0] == '*' && p->p[1] == '/')) {
                if (*p->p == '\n') p->line++;
                p->p++;
            }
            if (*p->p) p->p += 2;
            continue;
        }
        break;
    }
    p->tok.line = p->line;

    int ch = (unsigned char)*p->p;
    if (!ch) { p->tok.k = TK_EOF; return; }

    if (ident_start(ch)) {
        const char *s = p->p;
        while (ident_char((unsigned char)*p->p)) p->p++;
        p->tok.k = TK_IDENT;
        p->tok.s = js_strndup(p->c, s, (size_t)(p->p - s));
        return;
    }
    if ((ch >= '0' && ch <= '9') || (ch == '.' && p->p[1] >= '0' && p->p[1] <= '9')) {
        const char *end = p->p;
        jnum n;
        if (!js_num_parse(p->p, &end, &n)) {
            js_err(p->c, p->line, "malformed number");
            p->failed = true;
            n = js_num_nan();
        }
        p->p = end;
        p->tok.k = TK_NUM;
        p->tok.num = n;
        return;
    }
    if (ch == '"' || ch == '\'') {
        char quote = (char)ch;
        p->p++;
        char *buf = js_alloc(p->c, 4096);
        size_t n = 0;
        bool closed = false;
        while (*p->p) {
            if (*p->p == quote) { p->p++; closed = true; break; }
            int c2 = (unsigned char)*p->p++;
            if (c2 == '\\' && *p->p) {
                int e = (unsigned char)*p->p++;
                switch (e) {
                case 'n': c2 = '\n'; break;
                case 't': c2 = '\t'; break;
                case 'r': c2 = '\r'; break;
                case 'b': c2 = '\b'; break;
                case 'f': c2 = '\f'; break;
                case 'v': c2 = '\v'; break;
                case '0': c2 = 0; break;
                case 'x': {
                    int v = 0, k = 0;
                    while (k < 2 && *p->p) {
                        int d = *p->p;
                        if (d >= '0' && d <= '9') d -= '0';
                        else if (d >= 'a' && d <= 'f') d = d - 'a' + 10;
                        else if (d >= 'A' && d <= 'F') d = d - 'A' + 10;
                        else break;
                        v = v * 16 + d;
                        p->p++; k++;
                    }
                    c2 = v;
                    break;
                }
                case 'u': {
                    int v = 0, k = 0;
                    while (k < 4 && *p->p) {
                        int d = *p->p;
                        if (d >= '0' && d <= '9') d -= '0';
                        else if (d >= 'a' && d <= 'f') d = d - 'a' + 10;
                        else if (d >= 'A' && d <= 'F') d = d - 'A' + 10;
                        else break;
                        v = v * 16 + d;
                        p->p++; k++;
                    }
                    c2 = v < 0x80 ? v : '?';
                    break;
                }
                default: c2 = e; break;
                }
            } else if (c2 == '\n') {
                p->line++;
            }
            if (n + 1 < 4096) buf[n++] = (char)c2;
        }
        if (!closed) { js_err(p->c, p->line, "unterminated string"); p->failed = true; }
        buf[n] = 0;
        p->tok.k = TK_STR;
        p->tok.s = buf;
        return;
    }

    static const char *const ops3[] = { "===", "!==", "**=", "<<=", ">>=", "...", NULL };
    static const char *const ops2[] = { "==", "!=", "<=", ">=", "&&", "||", "++", "--",
                                        "+=", "-=", "*=", "/=", "%=", "<<", ">>", "**",
                                        "=>", "&=", "|=", "^=", NULL };
    for (int i = 0; ops3[i]; i++) {
        if (!strncmp(p->p, ops3[i], 3)) {
            p->tok.k = TK_OP;
            memcpy(p->tok.op, ops3[i], 3);
            p->p += 3;
            return;
        }
    }
    for (int i = 0; ops2[i]; i++) {
        if (!strncmp(p->p, ops2[i], 2)) {
            p->tok.k = TK_OP;
            p->tok.op[0] = p->p[0];
            p->tok.op[1] = p->p[1];
            p->p += 2;
            return;
        }
    }
    p->tok.k = TK_OP;
    p->tok.op[0] = (char)ch;
    p->p++;
}

bool js_tok_is(jparser *p, const char *op) {
    return p->tok.k == TK_OP && !strcmp(p->tok.op, op);
}
bool js_tok_kw(jparser *p, const char *kw) {
    return p->tok.k == TK_IDENT && p->tok.s && !strcmp(p->tok.s, kw);
}
bool js_accept(jparser *p, const char *op) {
    if (js_tok_is(p, op)) { js_lex(p); return true; }
    return false;
}
bool js_accept_kw(jparser *p, const char *kw) {
    if (js_tok_kw(p, kw)) { js_lex(p); return true; }
    return false;
}
void js_expect(jparser *p, const char *op) {
    if (!js_accept(p, op)) {
        js_errf(p->c, p->tok.line, "expected '%s'", op);
        p->failed = true;
    }
}
char *js_ident(jparser *p) {
    if (p->tok.k != TK_IDENT) {
        js_err(p->c, p->tok.line, "expected an identifier");
        p->failed = true;
        return js_strdup(p->c, "?");
    }
    char *s = p->tok.s;
    js_lex(p);
    return s;
}

/* --------------------------------------------------------------- parser */

static jnode *anode(jparser *p, etype t, int line);
static jstmt *astmt(jparser *p, stype t, int line);
static jnode *parse_assign_inner(jparser *p);
static jnode *parse_cond(jparser *p);
static jnode *parse_expr(jparser *p);
static jstmt *parse_stmt_inner(jparser *p);

static jnode *parse_assign(jparser *p) {
    /* Each nesting level costs about a dozen C frames (the precedence
     * ladder), so this limit is deliberately well below what the 128 KiB
     * boot stack could hold: an expression must fail as a parse error, not
     * as a stack overflow. */
    if (++p->depth > 48) {
        js_err(p->c, p->tok.line, "expression is nested too deeply");
        p->failed = true;
        p->depth--;
        return anode(p, E_UNDEF, p->tok.line);
    }
    jnode *n = parse_assign_inner(p);
    p->depth--;
    return n;
}

static jstmt *parse_stmt(jparser *p) {
    if (++p->depth > 48) {
        js_err(p->c, p->tok.line, "statement is nested too deeply");
        p->failed = true;
        p->depth--;
        return astmt(p, S_EMPTY, p->tok.line);
    }
    jstmt *s = parse_stmt_inner(p);
    p->depth--;
    return s;
}

static jnode *anode(jparser *p, etype t, int line) {
    jnode *n = js_alloc(p->c, sizeof *n);
    if (n) { n->t = t; n->line = line; }
    return n;
}

static jstmt *astmt(jparser *p, stype t, int line) {
    jstmt *s = js_alloc(p->c, sizeof *s);
    if (s) { s->t = t; s->line = line; }
    return s;
}

static jnode **node_vec(jparser *p, int n) {
    if (n <= 0) return NULL;
    return js_alloc(p->c, sizeof(jnode *) * (size_t)n);
}
static jstmt **stmt_vec(jparser *p, int n) {
    if (n <= 0) return NULL;
    return js_alloc(p->c, sizeof(jstmt *) * (size_t)n);
}
static char **name_vec(jparser *p, int n) {
    if (n <= 0) return NULL;
    return js_alloc(p->c, sizeof(char *) * (size_t)n);
}

static jstmt **parse_block(jparser *p, int *count) {
    *count = 0;
    if (!js_accept(p, "{")) {
        js_err(p->c, p->tok.line, "expected '{'");
        p->failed = true;
        return NULL;
    }
    int cap = 8, n = 0;
    jstmt **items = stmt_vec(p, cap);
    while (!p->failed && p->tok.k != TK_EOF && !js_tok_is(p, "}")) {
        if (n >= cap) {
            int ncap = cap * 2;
            jstmt **more = stmt_vec(p, ncap);
            if (!more) break;
            for (int i = 0; i < n; i++) more[i] = items[i];
            items = more;
            cap = ncap;
        }
        items[n++] = parse_stmt(p);
    }
    js_expect(p, "}");
    *count = n;
    return items;
}

static void consume_semicolon(jparser *p) {
    if (js_accept(p, ";")) return;
    if (p->tok.k == TK_EOF || js_tok_is(p, "}")) return;
    if (p->tok.line > p->prev_line) return;      /* automatic semicolon */
    js_errf(p->c, p->tok.line, "expected ';' before '%s'",
            p->tok.k == TK_IDENT ? p->tok.s : p->tok.op);
    p->failed = true;
}

static jfunc *parse_function(jparser *p, char **out_name) {
    int line = p->tok.line;
    jfunc *fn = js_alloc(p->c, sizeof *fn);
    if (!fn) return NULL;
    char *name = NULL;
    if (p->tok.k == TK_IDENT) name = js_ident(p);
    if (out_name) *out_name = name;
    fn->name = name ? name : js_strdup(p->c, "[anonymous]");
    js_expect(p, "(");
    int cap = 8, n = 0;
    char **params = name_vec(p, cap);
    while (!p->failed && !js_tok_is(p, ")")) {
        if (p->tok.k != TK_IDENT) {
            js_err(p->c, p->tok.line, "expected a parameter name");
            p->failed = true;
            break;
        }
        if (n >= cap) {
            int ncap = cap * 2;
            char **more = name_vec(p, ncap);
            if (!more) break;
            for (int i = 0; i < n; i++) more[i] = params[i];
            params = more;
            cap = ncap;
        }
        params[n++] = js_ident(p);
        if (!js_accept(p, ",")) break;
    }
    js_expect(p, ")");
    fn->params = params;
    fn->nparams = n;
    if (js_accept(p, "{")) {
        int bcap = 8, bn = 0;
        jstmt **body = stmt_vec(p, bcap);
        while (!p->failed && p->tok.k != TK_EOF && !js_tok_is(p, "}")) {
            if (bn >= bcap) {
                int ncap = bcap * 2;
                jstmt **more = stmt_vec(p, ncap);
                if (!more) break;
                for (int i = 0; i < bn; i++) more[i] = body[i];
                body = more;
                bcap = ncap;
            }
            body[bn++] = parse_stmt(p);
        }
        js_expect(p, "}");
        fn->body = body;
        fn->nbody = bn;
    } else {
        js_err(p->c, line, "expected a function body");
        p->failed = true;
    }
    return fn;
}

static void parse_args(jparser *p, jnode ***out_args, int *out_n) {
    int cap = 4, n = 0;
    jnode **args = node_vec(p, cap);
    while (!p->failed && !js_tok_is(p, ")")) {
        if (n >= cap) {
            int ncap = cap * 2;
            jnode **more = node_vec(p, ncap);
            if (!more) break;
            for (int i = 0; i < n; i++) more[i] = args[i];
            args = more;
            cap = ncap;
        }
        args[n++] = parse_assign(p);
        if (!js_accept(p, ",")) break;
    }
    js_expect(p, ")");
    *out_args = args;
    *out_n = n;
}

static jnode *parse_primary(jparser *p) {
    int line = p->tok.line;
    if (p->tok.k == TK_NUM) {
        jnode *n = anode(p, E_NUM, line);
        if (n) n->u.num = p->tok.num;
        js_lex(p);
        return n;
    }
    if (p->tok.k == TK_STR) {
        jnode *n = anode(p, E_STR, line);
        if (n) n->u.str = p->tok.s;
        js_lex(p);
        return n;
    }
    if (js_tok_kw(p, "true") || js_tok_kw(p, "false")) {
        bool b = js_tok_kw(p, "true");
        js_lex(p);
        jnode *n = anode(p, E_BOOL, line);
        if (n) n->u.b = b;
        return n;
    }
    if (js_tok_kw(p, "null")) { js_lex(p); return anode(p, E_NULL, line); }
    if (js_tok_kw(p, "undefined")) { js_lex(p); return anode(p, E_UNDEF, line); }
    if (js_tok_kw(p, "this")) { js_lex(p); return anode(p, E_THIS, line); }
    if (js_tok_kw(p, "function")) {
        js_lex(p);
        char *name = NULL;
        jfunc *fn = parse_function(p, &name);
        jnode *n = anode(p, E_FUNC, line);
        if (n) n->u.func.fn = fn;
        return n;
    }
    if (js_tok_is(p, "(")) {
        js_lex(p);
        jnode *e = parse_expr(p);
        js_expect(p, ")");
        return e;
    }
    if (js_tok_is(p, "[")) {
        js_lex(p);
        int cap = 4, n = 0;
        jnode **items = node_vec(p, cap);
        while (!p->failed && !js_tok_is(p, "]")) {
            if (n >= cap) {
                int ncap = cap * 2;
                jnode **more = node_vec(p, ncap);
                if (!more) break;
                for (int i = 0; i < n; i++) more[i] = items[i];
                items = more;
                cap = ncap;
            }
            if (js_tok_is(p, ",")) {
                items[n++] = anode(p, E_UNDEF, p->tok.line);
                js_lex(p);
                continue;
            }
            items[n++] = parse_assign(p);
            if (!js_accept(p, ",")) break;
        }
        js_expect(p, "]");
        jnode *node = anode(p, E_ARRAY, line);
        if (node) { node->u.array.items = items; node->u.array.n = n; }
        return node;
    }
    if (js_tok_is(p, "{")) {
        js_lex(p);
        int cap = 4, n = 0;
        char **keys = name_vec(p, cap);
        jnode **vals = node_vec(p, cap);
        while (!p->failed && !js_tok_is(p, "}")) {
            char *key;
            int kline = p->tok.line;
            if (p->tok.k == TK_IDENT) key = js_ident(p);
            else if (p->tok.k == TK_STR) { key = p->tok.s; js_lex(p); }
            else if (p->tok.k == TK_NUM) {
                char nb[40];
                js_num_format(p->tok.num, nb, sizeof nb);
                key = js_strdup(p->c, nb);
                js_lex(p);
            } else {
                js_err(p->c, kline, "expected an object key");
                p->failed = true;
                break;
            }
            if (!js_accept(p, ":")) {
                js_err(p->c, p->tok.line, "expected ':' after an object key");
                p->failed = true;
                break;
            }
            if (n >= cap) {
                int ncap = cap * 2;
                char **k2 = name_vec(p, ncap);
                jnode **v2 = node_vec(p, ncap);
                if (!k2 || !v2) break;
                for (int i = 0; i < n; i++) { k2[i] = keys[i]; v2[i] = vals[i]; }
                keys = k2; vals = v2; cap = ncap;
            }
            keys[n] = key;
            vals[n] = parse_assign(p);
            n++;
            if (!js_accept(p, ",")) break;
        }
        js_expect(p, "}");
        jnode *node = anode(p, E_OBJECT, line);
        if (node) { node->u.object.keys = keys; node->u.object.vals = vals; node->u.object.n = n; }
        return node;
    }
    if (p->tok.k == TK_IDENT) {
        char *name = js_ident(p);
        jnode *n = anode(p, E_IDENT, line);
        if (n) n->u.ident.name = name;
        return n;
    }
    js_errf(p->c, line, "unexpected token '%s'",
            p->tok.k == TK_OP ? p->tok.op : (p->tok.s ? p->tok.s : "end of input"));
    p->failed = true;
    if (p->tok.k != TK_EOF) js_lex(p);
    return anode(p, E_UNDEF, line);
}

static jnode *parse_postfix(jparser *p) {
    jnode *e = parse_primary(p);
    for (;;) {
        int line = p->tok.line;
        if (js_tok_is(p, "(")) {
            js_lex(p);
            jnode **args = NULL;
            int n = 0;
            parse_args(p, &args, &n);
            jnode *call = anode(p, E_CALL, line);
            if (call) { call->u.call.callee = e; call->u.call.args = args; call->u.call.n = n; }
            e = call;
        } else if (js_tok_is(p, ".")) {
            js_lex(p);
            char *name = js_ident(p);
            jnode *m = anode(p, E_MEMBER, line);
            if (m) { m->u.member.obj = e; m->u.member.name = name; }
            e = m;
        } else if (js_tok_is(p, "[")) {
            js_lex(p);
            jnode *idx = parse_expr(p);
            js_expect(p, "]");
            jnode *m = anode(p, E_INDEX, line);
            if (m) { m->u.index.obj = e; m->u.index.index = idx; }
            e = m;
        } else if (js_tok_is(p, "++") || js_tok_is(p, "--")) {
            bool inc = js_tok_is(p, "++");
            if (p->tok.line > p->prev_line) break;
            js_lex(p);
            jnode *u = anode(p, E_UPDATE, line);
            if (u) { u->u.update.target = e; u->u.update.op = inc ? 1 : -1;
                     u->u.update.prefix = false; }
            e = u;
        } else {
            break;
        }
    }
    return e;
}

static jnode *parse_unary(jparser *p) {
    int line = p->tok.line;
    int uop = 0;
    if (js_tok_is(p, "!")) uop = U_NOT;
    else if (js_tok_is(p, "-")) uop = U_NEG;
    else if (js_tok_is(p, "+")) uop = U_POS;
    else if (js_tok_kw(p, "typeof")) uop = U_TYPEOF;
    else if (js_tok_kw(p, "void")) uop = U_VOID;
    else if (js_tok_kw(p, "delete")) uop = U_DELETE;
    if (uop) {
        js_lex(p);
        jnode *n = anode(p, E_UNARY, line);
        if (n) { n->u.unary.op = uop; n->u.unary.a = parse_unary(p); }
        return n;
    }
    if (js_tok_is(p, "++") || js_tok_is(p, "--")) {
        bool inc = js_tok_is(p, "++");
        js_lex(p);
        jnode *n = anode(p, E_UPDATE, line);
        if (n) { n->u.update.target = parse_unary(p); n->u.update.op = inc ? 1 : -1;
                 n->u.update.prefix = true; }
        return n;
    }
    if (js_tok_kw(p, "new")) {
        js_lex(p);
        jnode *callee = parse_unary(p);
        if (callee && callee->t == E_CALL) { callee->u.call.is_new = true; return callee; }
        jnode *n = anode(p, E_NEW, line);
        if (n) n->u.call.callee = callee;
        return n;
    }
    return parse_postfix(p);
}

static jnode *mkbin(jparser *p, jop op, jnode *a, jnode *b, int line) {
    jnode *n = anode(p, E_BINARY, line);
    if (n) { n->u.binary.op = op; n->u.binary.a = a; n->u.binary.b = b; }
    return n;
}

static jnode *parse_mul(jparser *p) {
    jnode *e = parse_unary(p);
    while (!p->failed && (js_tok_is(p, "*") || js_tok_is(p, "/") || js_tok_is(p, "%"))) {
        jop op = js_tok_is(p, "*") ? OP_MUL : (js_tok_is(p, "/") ? OP_DIV : OP_MOD);
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, op, e, parse_unary(p), line);
    }
    return e;
}

static jnode *parse_add(jparser *p) {
    jnode *e = parse_mul(p);
    while (!p->failed && (js_tok_is(p, "+") || js_tok_is(p, "-"))) {
        jop op = js_tok_is(p, "+") ? OP_ADD : OP_SUB;
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, op, e, parse_mul(p), line);
    }
    return e;
}

static jnode *parse_rel(jparser *p) {
    jnode *e = parse_add(p);
    while (!p->failed && (js_tok_is(p, "<") || js_tok_is(p, "<=") ||
                          js_tok_is(p, ">") || js_tok_is(p, ">="))) {
        jop op = js_tok_is(p, "<") ? OP_LT : js_tok_is(p, "<=") ? OP_LE :
                 js_tok_is(p, ">") ? OP_GT : OP_GE;
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, op, e, parse_add(p), line);
    }
    return e;
}

static jnode *parse_eq(jparser *p) {
    jnode *e = parse_rel(p);
    while (!p->failed && (js_tok_is(p, "==") || js_tok_is(p, "!=") ||
                          js_tok_is(p, "===") || js_tok_is(p, "!=="))) {
        jop op = js_tok_is(p, "==") ? OP_EQ : js_tok_is(p, "!=") ? OP_NE :
                 js_tok_is(p, "===") ? OP_SEQ : OP_SNE;
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, op, e, parse_rel(p), line);
    }
    return e;
}

static jnode *parse_and(jparser *p) {
    jnode *e = parse_eq(p);
    while (!p->failed && js_tok_is(p, "&&")) {
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, OP_AND, e, parse_eq(p), line);
    }
    return e;
}

static jnode *parse_or(jparser *p) {
    jnode *e = parse_and(p);
    while (!p->failed && js_tok_is(p, "||")) {
        int line = p->tok.line;
        js_lex(p);
        e = mkbin(p, OP_OR, e, parse_and(p), line);
    }
    return e;
}

static jnode *parse_cond(jparser *p) {
    jnode *c = parse_or(p);
    if (!p->failed && js_tok_is(p, "?")) {
        int line = p->tok.line;
        js_lex(p);
        jnode *a = parse_assign(p);
        js_expect(p, ":");
        jnode *b = parse_assign(p);
        jnode *n = anode(p, E_TERNARY, line);
        if (n) { n->u.ternary.cond = c; n->u.ternary.then = a; n->u.ternary.els = b; }
        return n;
    }
    return c;
}

static int assign_op(jparser *p) {
    /* 0 is plain assignment; a compound operator stores its binary op + 1
     * because OP_ADD is zero in the jop enum. */
    if (js_tok_is(p, "=")) return 0;
    if (js_tok_is(p, "+=")) return OP_ADD + 1;
    if (js_tok_is(p, "-=")) return OP_SUB + 1;
    if (js_tok_is(p, "*=")) return OP_MUL + 1;
    if (js_tok_is(p, "/=")) return OP_DIV + 1;
    if (js_tok_is(p, "%=")) return OP_MOD + 1;
    return -1;
}

static jnode *parse_assign_inner(jparser *p) {
    jnode *left = parse_cond(p);
    if (p->failed) return left;
    int op = assign_op(p);
    if (op >= 0) {
        int line = p->tok.line;
        if (left->t != E_IDENT && left->t != E_MEMBER && left->t != E_INDEX) {
            js_err(p->c, line, "invalid assignment target");
            p->failed = true;
        }
        js_lex(p);
        jnode *right = parse_assign(p);
        jnode *n = anode(p, E_ASSIGN, line);
        if (n) { n->u.assign.op = op; n->u.assign.target = left; n->u.assign.value = right; }
        return n;
    }
    return left;
}

static jnode *parse_expr(jparser *p) {
    jnode *e = parse_assign(p);
    while (!p->failed && js_tok_is(p, ",")) {
        int line = p->tok.line;
        js_lex(p);
        jnode *next = parse_assign(p);
        jnode *n = anode(p, E_SEQ, line);
        if (n) {
            jnode **items = node_vec(p, 2);
            items[0] = e; items[1] = next;
            n->u.seq.items = items;
            n->u.seq.n = 2;
        }
        e = n;
    }
    return e;
}

static jstmt *parse_var_decl(jparser *p) {
    int line = p->tok.line;
    js_lex(p);   /* var / let / const */
    int cap = 4, n = 0;
    char **names = name_vec(p, cap);
    jnode **inits = node_vec(p, cap);
    while (!p->failed && p->tok.k == TK_IDENT) {
        if (n >= cap) {
            int ncap = cap * 2;
            char **n2 = name_vec(p, ncap);
            jnode **i2 = node_vec(p, ncap);
            if (!n2 || !i2) break;
            for (int i = 0; i < n; i++) { n2[i] = names[i]; i2[i] = inits[i]; }
            names = n2; inits = i2; cap = ncap;
        }
        names[n] = js_ident(p);
        inits[n] = NULL;
        if (js_accept(p, "=")) inits[n] = parse_assign(p);
        n++;
        if (!js_accept(p, ",")) break;
    }
    if (n == 0) { js_err(p->c, line, "expected a variable name"); p->failed = true; }
    jstmt *s = astmt(p, S_VAR, line);
    if (s) { s->u.var.names = names; s->u.var.inits = inits; s->u.var.n = n; }
    return s;
}

static jstmt *parse_for(jparser *p) {
    int line = p->tok.line;
    js_lex(p);
    js_expect(p, "(");
    if (p->failed) return astmt(p, S_EMPTY, line);

    jstmt *init = NULL;
    bool decl = js_tok_kw(p, "var") || js_tok_kw(p, "let") || js_tok_kw(p, "const");
    if (decl) {
        init = parse_var_decl(p);
        if (!p->failed && js_tok_kw(p, "in")) {
            js_lex(p);
            jnode *obj = parse_expr(p);
            js_expect(p, ")");
            jstmt *body = parse_stmt(p);
            jstmt *s = astmt(p, S_FORIN, line);
            if (s) {
                s->u.forin.name = init->u.var.n ? init->u.var.names[0] : js_strdup(p->c, "?");
                s->u.forin.obj = obj;
                s->u.forin.body = body;
            }
            return s;
        }
    } else if (!js_tok_is(p, ";")) {
        jnode *e = parse_expr(p);
        if (!p->failed && js_tok_kw(p, "in")) {
            if (e->t != E_IDENT) {
                js_err(p->c, line, "for-in needs a variable name on the left");
                p->failed = true;
            }
            js_lex(p);
            jnode *obj = parse_expr(p);
            js_expect(p, ")");
            jstmt *body = parse_stmt(p);
            jstmt *s = astmt(p, S_FORIN, line);
            if (s) {
                s->u.forin.name = e->t == E_IDENT ? e->u.ident.name : js_strdup(p->c, "?");
                s->u.forin.obj = obj;
                s->u.forin.body = body;
            }
            return s;
        }
        jstmt *es = astmt(p, S_EXPR, line);
        if (es) es->u.expr = e;
        init = es;
    }

    js_expect(p, ";");
    jnode *cond = NULL;
    if (!js_tok_is(p, ";")) cond = parse_expr(p);
    js_expect(p, ";");
    jnode *step = NULL;
    if (!js_tok_is(p, ")")) step = parse_expr(p);
    js_expect(p, ")");
    jstmt *body = parse_stmt(p);
    jstmt *s = astmt(p, S_FOR, line);
    if (s) { s->u.fors.init = init; s->u.fors.cond = cond;
             s->u.fors.step = step; s->u.fors.body = body; }
    return s;
}

static jstmt *parse_stmt_inner(jparser *p) {
    int line = p->tok.line;
    if (p->failed) return astmt(p, S_EMPTY, line);

    if (js_accept(p, ";")) return astmt(p, S_EMPTY, line);
    if (js_tok_is(p, "{")) {
        int n = 0;
        jstmt **items = parse_block(p, &n);
        jstmt *s = astmt(p, S_BLOCK, line);
        if (s) { s->u.block.items = items; s->u.block.n = n; }
        return s;
    }
    if (js_tok_kw(p, "var") || js_tok_kw(p, "let") || js_tok_kw(p, "const")) {
        jstmt *s = parse_var_decl(p);
        consume_semicolon(p);
        return s;
    }
    if (js_tok_kw(p, "function")) {
        js_lex(p);
        char *name = NULL;
        jfunc *fn = parse_function(p, &name);
        jstmt *s = astmt(p, S_FUNC, line);
        if (s) { s->u.func.fn = fn; s->u.func.name = name; }
        return s;
    }
    if (js_tok_kw(p, "if")) {
        js_lex(p);
        js_expect(p, "(");
        jnode *cond = parse_expr(p);
        js_expect(p, ")");
        jstmt *then = parse_stmt(p);
        jstmt *els = NULL;
        if (js_accept_kw(p, "else")) els = parse_stmt(p);
        jstmt *s = astmt(p, S_IF, line);
        if (s) { s->u.ifs.cond = cond; s->u.ifs.then = then; s->u.ifs.els = els; }
        return s;
    }
    if (js_tok_kw(p, "while")) {
        js_lex(p);
        js_expect(p, "(");
        jnode *cond = parse_expr(p);
        js_expect(p, ")");
        jstmt *body = parse_stmt(p);
        jstmt *s = astmt(p, S_WHILE, line);
        if (s) { s->u.loop.cond = cond; s->u.loop.body = body; }
        return s;
    }
    if (js_tok_kw(p, "do")) {
        js_lex(p);
        jstmt *body = parse_stmt(p);
        if (!js_accept_kw(p, "while")) {
            js_err(p->c, p->tok.line, "expected 'while' after a do body");
            p->failed = true;
        }
        js_expect(p, "(");
        jnode *cond = parse_expr(p);
        js_expect(p, ")");
        consume_semicolon(p);
        jstmt *s = astmt(p, S_DO, line);
        if (s) { s->u.loop.cond = cond; s->u.loop.body = body; }
        return s;
    }
    if (js_tok_kw(p, "for")) return parse_for(p);
    if (js_tok_kw(p, "return")) {
        js_lex(p);
        jnode *v = NULL;
        if (!js_tok_is(p, ";") && !js_tok_is(p, "}") && p->tok.k != TK_EOF &&
            p->tok.line == p->prev_line)
            v = parse_expr(p);
        consume_semicolon(p);
        jstmt *s = astmt(p, S_RETURN, line);
        if (s) s->u.ret.value = v;
        return s;
    }
    if (js_tok_kw(p, "break") || js_tok_kw(p, "continue")) {
        bool is_break = js_tok_kw(p, "break");
        js_lex(p);
        if (p->tok.k == TK_IDENT) js_lex(p);   /* labels are accepted and ignored */
        consume_semicolon(p);
        return astmt(p, is_break ? S_BREAK : S_CONTINUE, line);
    }
    if (js_tok_kw(p, "throw")) {
        js_lex(p);
        jnode *v = parse_expr(p);
        consume_semicolon(p);
        jstmt *s = astmt(p, S_THROW, line);
        if (s) s->u.thr.value = v;
        return s;
    }
    if (js_tok_kw(p, "try")) {
        js_lex(p);
        int tn = 0;
        jstmt **titems = parse_block(p, &tn);
        jstmt *tryb = astmt(p, S_BLOCK, line);
        if (tryb) { tryb->u.block.items = titems; tryb->u.block.n = tn; }
        char *cname = NULL;
        jstmt *catchb = NULL, *finb = NULL;
        if (js_accept_kw(p, "catch")) {
            js_expect(p, "(");
            cname = js_ident(p);
            js_expect(p, ")");
            int cn = 0;
            jstmt **citems = parse_block(p, &cn);
            catchb = astmt(p, S_BLOCK, line);
            if (catchb) { catchb->u.block.items = citems; catchb->u.block.n = cn; }
        }
        if (js_accept_kw(p, "finally")) {
            int fn = 0;
            jstmt **fitems = parse_block(p, &fn);
            finb = astmt(p, S_BLOCK, line);
            if (finb) { finb->u.block.items = fitems; finb->u.block.n = fn; }
        }
        if (!cname && !finb) {
            js_err(p->c, line, "try needs catch or finally");
            p->failed = true;
        }
        jstmt *s = astmt(p, S_TRY, line);
        if (s) { s->u.trys.tryb = tryb; s->u.trys.catch_name = cname;
                 s->u.trys.catchb = catchb; s->u.trys.finallyb = finb; }
        return s;
    }
    if (js_tok_kw(p, "switch") || js_tok_kw(p, "class") || js_tok_kw(p, "with")) {
        js_errf(p->c, line, "'%s' is not supported by this engine", p->tok.s);
        p->failed = true;
        return astmt(p, S_EMPTY, line);
    }

    jnode *e = parse_expr(p);
    consume_semicolon(p);
    jstmt *s = astmt(p, S_EXPR, line);
    if (s) s->u.expr = e;
    return s;
}

bool js_parse(jctx *c, const char *src, jstmt ***out, int *out_n) {
    jparser p;
    memset(&p, 0, sizeof p);
    p.c = c;
    p.src = src ? src : "";
    p.p = p.src;
    p.line = 1;
    js_lex(&p);

    int cap = 16, n = 0;
    jstmt **items = js_alloc(c, sizeof(jstmt *) * (size_t)cap);
    while (!p.failed && p.tok.k != TK_EOF) {
        if (c->err[0]) break;
        if (n >= cap) {
            int ncap = cap * 2;
            jstmt **more = js_alloc(c, sizeof(jstmt *) * (size_t)ncap);
            if (!more) { js_err(c, p.line, "out of memory"); break; }
            for (int i = 0; i < n; i++) more[i] = items[i];
            items = more;
            cap = ncap;
        }
        items[n++] = parse_stmt(&p);
    }
    if (c->err[0]) p.failed = true;
    if (out) *out = items;
    if (out_n) *out_n = n;
    return !p.failed;
}
