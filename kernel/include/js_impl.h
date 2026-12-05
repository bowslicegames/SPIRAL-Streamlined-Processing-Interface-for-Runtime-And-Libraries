/* Spiral - private JavaScript engine definitions
 *
 * Shared by js.c (numbers, values, objects, scopes), js_parse.c (lexer and
 * parser), js_exec.c (statements and expressions), js_builtins.c (standard
 * library) and js_test.c (the self-test vectors).
 */
#ifndef SPIRAL_JS_IMPL_H
#define SPIRAL_JS_IMPL_H

#include "js.h"

/* --------------------------------------------------------------- numbers */
/* value = m * 10^e; sp marks NaN/Infinity, which have no mantissa. */
typedef struct {
    int64_t m;
    int32_t e;
    uint8_t sp;
} jnum;

#define JNUM_DIGITS 18

jnum js_num_mk(int64_t m, int32_t e);
jnum js_num_from_i64(int64_t v);
jnum js_num_nan(void);
jnum js_num_inf(int sign);
jnum js_num_zero(void);
bool js_num_is_nan(jnum a);
bool js_num_is_inf(jnum a);
bool js_num_is_zero(jnum a);
bool js_num_sign(jnum a);
int  js_num_cmp(jnum a, jnum b, bool *unordered);
jnum js_num_add(jnum a, jnum b);
jnum js_num_sub(jnum a, jnum b);
jnum js_num_mul(jnum a, jnum b);
jnum js_num_div(jnum a, jnum b);
jnum js_num_mod(jnum a, jnum b);
jnum js_num_neg(jnum a);
jnum js_num_floor(jnum a);
jnum js_num_ceil(jnum a);
jnum js_num_round(jnum a);
jnum js_num_abs(jnum a);
jnum js_num_sqrt(jnum a);
jnum js_num_pow_int(jnum base, int64_t exp);
int64_t js_num_to_i64(jnum a);
bool js_num_is_int(jnum a);
bool js_num_trunc(jnum a, jnum *out);
void js_num_format(jnum a, char *buf, size_t cap);
bool js_num_parse(const char *s, const char **end, jnum *out);

/* ---------------------------------------------------------------- values */
typedef struct jobj jobj;
typedef struct jfunc jfunc;
typedef struct jscope jscope;
typedef struct jnode jnode;
typedef struct jstmt jstmt;
typedef struct jctx jctx;

typedef enum {
    JT_UNDEF = 0, JT_NULL, JT_BOOL, JT_NUM, JT_STR, JT_OBJ, JT_FUNC
} jtype;

typedef struct jval {
    jtype t;
    union {
        bool  b;
        jnum  n;
        char *s;
        jobj *o;
        jfunc *f;
    } u;
} jval;

typedef struct jprop {
    char *key;
    jval  val;
    struct jprop *next;
} jprop;

struct jobj {
    jprop *props;
    bool   array;
    int    length;
    int    cap;
    jval  *items;
};

typedef jval (*jbuiltin)(jctx *, jval, jval *, int);

struct jfunc {
    bool     builtin;
    jbuiltin fn;
    char    *name;
    char   **params;
    int      nparams;
    jstmt  **body;
    int      nbody;
    jscope  *env;
    jobj    *props;      /* statics on constructors, e.g. Object.keys */
};

typedef struct jvar {
    char *name;
    jval  val;
    struct jvar *next;
} jvar;

struct jscope {
    jscope *parent;
    jvar   *vars;
};

typedef struct jblock {
    struct jblock *next;
    size_t cap;
} jblock;

typedef struct {
    jblock *head;
    size_t bytes;
} jarena;

struct jctx {
    jarena  arena;
    char    err[224];
    int     errline;
    int     steps;
    int     depth;
    int     cur_line;
    stream_t *out;
    jscope *global;
    jval    last_value;
    bool    last_set;
    /* A thrown value travelling with the error string, so catch(e) receives
     * the value the script threw rather than its formatted message. */
    jval    pending_throw;
    bool    has_pending;
};

/* --------------------------------------------------------------- helpers */
void *js_alloc(jctx *c, size_t n);
void  js_arena_free(jctx *c);
char *js_strdup(jctx *c, const char *s);
char *js_strndup(jctx *c, const char *s, size_t n);
void  js_err(jctx *c, int line, const char *msg);
void  js_errf(jctx *c, int line, const char *fmt, ...);
bool  js_tick(jctx *c);
void  js_throw(jctx *c, int line, const char *msg);

jval js_undef(void);
jval js_null(void);
jval js_bool(bool b);
jval js_num(jnum n);
jval js_int(int64_t i);
jval js_str(char *s);
jval js_obj(jobj *o);
jval js_func(jfunc *f);

jobj *js_obj_new(jctx *c);
jobj *js_array_new(jctx *c, int cap);
void  js_array_grow(jctx *c, jobj *o, int want);
jval  js_array_get(jobj *o, int i);
void  js_array_set(jctx *c, jobj *o, int i, jval v);
void  js_array_push(jctx *c, jobj *o, jval v);
jprop *js_obj_find(jobj *o, const char *key);
jval  js_obj_get_own(jobj *o, const char *key);
void  js_obj_set(jctx *c, jobj *o, const char *key, jval v);
bool  js_obj_has(jobj *o, const char *key);
bool  js_key_index(const char *key, int *out);

jscope *js_scope_new(jctx *c, jscope *parent);
jvar   *js_scope_find(jscope *s, const char *name);
void    js_scope_def(jctx *c, jscope *s, const char *name, jval v);
void    js_global_set(jctx *c, const char *name, jval v);

/* ------------------------------------------------------------ AST types */
typedef enum {
    E_NUM, E_STR, E_BOOL, E_NULL, E_UNDEF, E_IDENT, E_THIS, E_ARRAY,
    E_OBJECT, E_FUNC, E_UNARY, E_BINARY, E_ASSIGN, E_TERNARY, E_CALL,
    E_MEMBER, E_INDEX, E_NEW, E_UPDATE, E_SEQ
} etype;

typedef enum {
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE, OP_SEQ, OP_SNE,
    OP_AND, OP_OR, OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR, OP_IN
} jop;

typedef enum {
    S_EXPR, S_VAR, S_IF, S_WHILE, S_DO, S_FOR, S_FORIN, S_RETURN,
    S_BREAK, S_CONTINUE, S_THROW, S_TRY, S_BLOCK, S_FUNC, S_EMPTY
} stype;

struct jnode {
    etype t;
    int   line;
    union {
        jnum num;
        char *str;
        bool  b;
        struct { char *name; } ident;
        struct { jnode **items; int n; } array;
        struct { char **keys; jnode **vals; int n; } object;
        struct { jfunc *fn; } func;
        struct { int op; jnode *a; } unary;
        struct { jop op; jnode *a, *b; } binary;
        struct { int op; jnode *target, *value; } assign;
        struct { jnode *cond, *then, *els; } ternary;
        struct { jnode *callee; jnode **args; int n; bool is_new; } call;
        struct { jnode *obj; char *name; } member;
        struct { jnode *obj, *index; } index;
        struct { jnode *target; int op; bool prefix; } update;
        struct { jnode **items; int n; } seq;
    } u;
};

struct jstmt {
    stype t;
    int   line;
    union {
        jnode *expr;
        struct { char **names; jnode **inits; int n; } var;
        struct { jnode *cond; jstmt *then, *els; } ifs;
        struct { jnode *cond; jstmt *body; } loop;
        struct { jstmt *init; jnode *cond, *step; jstmt *body; } fors;
        struct { char *name; jnode *obj; jstmt *body; } forin;
        struct { jnode *value; } ret;
        struct { jnode *value; } thr;
        struct { jstmt *tryb; char *catch_name; jstmt *catchb; jstmt *finallyb; } trys;
        struct { jstmt **items; int n; } block;
        struct { jfunc *fn; char *name; } func;
    } u;
};

enum { U_NOT = 100, U_NEG, U_POS, U_TYPEOF, U_VOID, U_DELETE };

/* --------------------------------------------------------------- parser */
typedef enum { TK_EOF, TK_NUM, TK_STR, TK_IDENT, TK_OP } tkind;

typedef struct {
    tkind k;
    jnum  num;
    char *s;
    char  op[4];
    int   line;
} jtok;

typedef struct {
    jctx *c;
    const char *src;
    const char *p;
    int  line;
    int  prev_line;
    jtok tok;
    bool failed;
    int  depth;      /* parser recursion guard */
} jparser;

bool js_parse(jctx *c, const char *src, jstmt ***out, int *out_n);
void js_lex(jparser *p);
bool js_tok_is(jparser *p, const char *op);
bool js_tok_kw(jparser *p, const char *kw);
bool js_accept(jparser *p, const char *op);
bool js_accept_kw(jparser *p, const char *kw);
void js_expect(jparser *p, const char *op);
char *js_ident(jparser *p);

/* ------------------------------------------------------------ execution */
typedef enum { C_NORMAL = 0, C_RETURN, C_BREAK, C_CONTINUE, C_THROW } jkind;

typedef struct {
    jkind kind;
    jval  v;
} jcomp;

bool   js_truthy(jval v);
jnum   js_to_number(jctx *c, jval v);
bool   js_to_bool(jctx *c, jval v);
char  *js_to_string(jctx *c, jval v);
jval   js_eval_node(jctx *c, jscope *s, jnode *n);
jval   js_get_prop(jctx *c, jval base, const char *key);
void   js_set_prop(jctx *c, jval base, const char *key, jval v);
jval   js_call_value(jctx *c, jval fn, jval thisv, jval *args, int argc, int line);
jval   js_construct(jctx *c, jval fn, jval *args, int argc, int line);
jval   js_builtin_get(jctx *c, jval base, const char *key, bool *found);
void   js_hoist(jctx *c, jscope *s, jstmt **items, int n);
jcomp  js_exec_block(jctx *c, jscope *s, jstmt **items, int n);
jcomp  js_exec_stmt(jctx *c, jscope *s, jstmt *st);
char  *js_array_join(jctx *c, jobj *o, const char *sep);
bool   js_strict_eq(jval a, jval b);

/* standard library */
void js_install_globals(jctx *c, jscope *global);

#endif /* SPIRAL_JS_IMPL_H */
