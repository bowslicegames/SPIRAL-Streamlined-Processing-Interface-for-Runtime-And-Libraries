/* Spiral - HTML parsing and DOM construction
 *
 * The parser is a single forward scan over the document with a small open
 * element stack.  It implements the parts of HTML5 that ordinary pages
 * depend on:
 *
 *   - tags with unquoted, single- and double-quoted attributes
 *   - comments, doctypes, bogus markup
 *   - raw-text elements (script/style/textarea/title) whose contents are
 *     not markup
 *   - implied <html>/<head>/<body>, implied <tbody>/<tr> around table cells
 *   - implied end tags for p, li, dt, dd, option, optgroup and cells
 *   - stray end tags are ignored, mis-nested formatting closes to the
 *     nearest matching element
 *   - character references (named, decimal, hex) decoded to UTF-8
 *
 * Storage is a fixed arena inside dom_doc.  A hostile document can slow the
 * parser down but cannot make it allocate, recurse without bound or write
 * past its buffers; the limits set doc->truncated and are reported.
 */
#include "dom.h"

#define TAG_MAX 40

typedef struct {
    dom_doc  *doc;
    const char *s;
    size_t    len, pos;
    dom_node *stack[DOM_MAX_DEPTH];
    int       depth;
    dom_node *html, *head, *body;
    bool      body_started;
    bool      exhausted;
} parser_t;

/* --------------------------------------------------------------- helpers */

static bool ci_eq_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
        if (!x) return true;
    }
    return true;
}

static void lower_copy(char *dst, const char *src, size_t n, size_t cap) {
    size_t i = 0;
    for (; i + 1 < cap && i < n; i++) {
        char c = src[i];
        dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    dst[i] = 0;
}

static bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool str_is_ws(const char *s) {
    if (!s) return true;
    for (; *s; s++) if (!is_ws(*s)) return false;
    return true;
}

static void *arena_alloc(dom_doc *doc, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (n > DOM_ARENA_SIZE || doc->arena_used + n > DOM_ARENA_SIZE) {
        doc->truncated = true;
        return NULL;
    }
    void *p = doc->arena + doc->arena_used;
    doc->arena_used += n;
    return p;
}

static char *arena_copy(dom_doc *doc, const char *src, size_t n) {
    char *p = arena_alloc(doc, n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, src, n);
    p[n] = 0;
    return p;
}

static dom_node *new_node(dom_doc *doc, dom_type type) {
    if (doc->nnodes >= DOM_MAX_NODES) {
        doc->truncated = true;
        return NULL;
    }
    dom_node *n = &doc->nodes[doc->nnodes++];
    memset(n, 0, sizeof *n);
    n->type = type;
    return n;
}

/* --------------------------------------------------------- UTF-8 output */

static size_t utf8_put(char *out, uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

/* ------------------------------------------------------- character refs */

typedef struct { const char *name; uint16_t cp; } named_ent;

/* Latin-1 plus the punctuation that shows up in real page text.  Unknown
 * references are left as written, which is what a browser does. */
static const named_ent entities[] = {
    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
    { "nbsp", 0xA0 }, { "iexcl", 0xA1 }, { "cent", 0xA2 }, { "pound", 0xA3 },
    { "curren", 0xA4 }, { "yen", 0xA5 }, { "brvbar", 0xA6 }, { "sect", 0xA7 },
    { "uml", 0xA8 }, { "copy", 0xA9 }, { "ordf", 0xAA }, { "laquo", 0xAB },
    { "not", 0xAC }, { "shy", 0xAD }, { "reg", 0xAE }, { "macr", 0xAF },
    { "deg", 0xB0 }, { "plusmn", 0xB1 }, { "sup2", 0xB2 }, { "sup3", 0xB3 },
    { "acute", 0xB4 }, { "micro", 0xB5 }, { "para", 0xB6 }, { "middot", 0xB7 },
    { "cedil", 0xB8 }, { "sup1", 0xB9 }, { "ordm", 0xBA }, { "raquo", 0xBB },
    { "frac14", 0xBC }, { "frac12", 0xBD }, { "frac34", 0xBE }, { "iquest", 0xBF },
    { "Agrave", 0xC0 }, { "Aacute", 0xC1 }, { "Acirc", 0xC2 }, { "Atilde", 0xC3 },
    { "Auml", 0xC4 }, { "Aring", 0xC5 }, { "AElig", 0xC6 }, { "Ccedil", 0xC7 },
    { "Egrave", 0xC8 }, { "Eacute", 0xC9 }, { "Ecirc", 0xCA }, { "Euml", 0xCB },
    { "Igrave", 0xCC }, { "Iacute", 0xCD }, { "Icirc", 0xCE }, { "Iuml", 0xCF },
    { "ETH", 0xD0 }, { "Ntilde", 0xD1 }, { "Ograve", 0xD2 }, { "Oacute", 0xD3 },
    { "Ocirc", 0xD4 }, { "Otilde", 0xD5 }, { "Ouml", 0xD6 }, { "times", 0xD7 },
    { "Oslash", 0xD8 }, { "Ugrave", 0xD9 }, { "Uacute", 0xDA }, { "Ucirc", 0xDB },
    { "Uuml", 0xDC }, { "Yacute", 0xDD }, { "THORN", 0xDE }, { "szlig", 0xDF },
    { "agrave", 0xE0 }, { "aacute", 0xE1 }, { "acirc", 0xE2 }, { "atilde", 0xE3 },
    { "auml", 0xE4 }, { "aring", 0xE5 }, { "aelig", 0xE6 }, { "ccedil", 0xE7 },
    { "egrave", 0xE8 }, { "eacute", 0xE9 }, { "ecirc", 0xEA }, { "euml", 0xEB },
    { "igrave", 0xEC }, { "iacute", 0xED }, { "icirc", 0xEE }, { "iuml", 0xEF },
    { "eth", 0xF0 }, { "ntilde", 0xF1 }, { "ograve", 0xF2 }, { "oacute", 0xF3 },
    { "ocirc", 0xF4 }, { "otilde", 0xF5 }, { "ouml", 0xF6 }, { "divide", 0xF7 },
    { "oslash", 0xF8 }, { "ugrave", 0xF9 }, { "uacute", 0xFA }, { "ucirc", 0xFB },
    { "uuml", 0xFC }, { "yacute", 0xFD }, { "thorn", 0xFE }, { "yuml", 0xFF },
    { "ndash", 0x2013 }, { "mdash", 0x2014 }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 },
    { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "bull", 0x2022 }, { "hellip", 0x2026 },
    { "prime", 0x2032 }, { "permil", 0x2030 }, { "euro", 0x20AC }, { "trade", 0x2122 },
    { "larr", 0x2190 }, { "uarr", 0x2191 }, { "rarr", 0x2192 }, { "darr", 0x2193 },
    { "harr", 0x2194 }, { "check", 0x2713 }, { "cross", 0x2717 }, { "star", 0x2605 },
    { "ensp", 0x2002 }, { "emsp", 0x2003 }, { "thinsp", 0x2009 }, { "zwnj", 0x200C },
    { "zwj", 0x200D }, { "lrm", 0x200E }, { "rlm", 0x200F }, { "dagger", 0x2020 },
    { "Dagger", 0x2021 }, { "loz", 0x25CA }, { "spades", 0x2660 }, { "clubs", 0x2663 },
    { "hearts", 0x2665 }, { "diams", 0x2666 }, { "oline", 0x203E }, { "frasl", 0x2044 },
    { "weierp", 0x2118 }, { "image", 0x2111 }, { "real", 0x211C }, { "alefsym", 0x2135 },
    { "crarr", 0x21B5 }, { "forall", 0x2200 }, { "part", 0x2202 }, { "exist", 0x2203 },
    { "empty", 0x2205 }, { "nabla", 0x2207 }, { "isin", 0x2208 }, { "notin", 0x2209 },
    { "ni", 0x220B }, { "prod", 0x220F }, { "sum", 0x2211 }, { "minus", 0x2212 },
    { "lowast", 0x2217 }, { "radic", 0x221A }, { "prop", 0x221D }, { "infin", 0x221E },
    { "ang", 0x2220 }, { "and", 0x2227 }, { "or", 0x2228 }, { "cap", 0x2229 },
    { "cup", 0x222A }, { "int", 0x222B }, { "there4", 0x2234 }, { "sim", 0x223C },
    { "cong", 0x2245 }, { "asymp", 0x2248 }, { "ne", 0x2260 }, { "equiv", 0x2261 },
    { "le", 0x2264 }, { "ge", 0x2265 }, { "sub", 0x2282 }, { "sup", 0x2283 },
    { "nsub", 0x2284 }, { "sube", 0x2286 }, { "supe", 0x2287 }, { "oplus", 0x2295 },
    { "otimes", 0x2297 }, { "perp", 0x22A5 }, { "sdot", 0x22C5 }, { "lceil", 0x2308 },
    { "rceil", 0x2309 }, { "lfloor", 0x230A }, { "rfloor", 0x230B }, { "lang", 0x2329 },
    { "rang", 0x232A },
};

static bool entity_lookup(const char *name, size_t n, uint32_t *cp) {
    for (size_t i = 0; i < ARRAY_LEN(entities); i++) {
        if (strlen(entities[i].name) == n && !strncmp(entities[i].name, name, n)) {
            *cp = entities[i].cp;
            return true;
        }
    }
    return false;
}

static bool legacy_named(const char *name, size_t n, uint32_t *cp) {
    static const char *const legacy[] = { "amp", "lt", "gt", "quot", "nbsp", "copy", "reg" };
    for (size_t i = 0; i < ARRAY_LEN(legacy); i++)
        if (strlen(legacy[i]) == n && !strncmp(legacy[i], name, n)) {
            *cp = 0;
            if (n == 3 && !strncmp(name, "amp", 3)) *cp = '&';
            else if (n == 2 && !strncmp(name, "lt", 2)) *cp = '<';
            else if (n == 2 && !strncmp(name, "gt", 2)) *cp = '>';
            else if (n == 4 && !strncmp(name, "quot", 4)) *cp = '"';
            else if (n == 4 && !strncmp(name, "nbsp", 4)) *cp = 0xA0;
            else if (n == 4 && !strncmp(name, "copy", 4)) *cp = 0xA9;
            else if (n == 3 && !strncmp(name, "reg", 3)) *cp = 0xAE;
            return *cp != 0;
        }
    return false;
}

/* Measure how a run of text expands after decoding, and optionally write the
 * decoded bytes.  CRLF and lone CR become LF, NUL bytes are dropped. */
static size_t decode_run(const char *s, size_t len, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        char tmp[8];
        size_t n = 1;
        if (c == 0) continue;
        if (c == '\r') {
            if (i + 1 < len && s[i + 1] == '\n') i++;
            c = '\n';
        }
        if (c == '&') {
            size_t j = i + 1;
            uint32_t cp = 0;
            bool ok = false;
            if (j < len && s[j] == '#') {
                j++;
                bool hex = false;
                if (j < len && (s[j] == 'x' || s[j] == 'X')) { hex = true; j++; }
                uint32_t v = 0;
                size_t digits = 0;
                while (j < len && digits < 8) {
                    int d;
                    char ch = s[j];
                    if (ch >= '0' && ch <= '9') d = ch - '0';
                    else if (hex && ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
                    else if (hex && ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
                    else break;
                    v = v * (hex ? 16u : 10u) + (uint32_t)d;
                    j++;
                    digits++;
                }
                if (digits && j < len && s[j] == ';') {
                    if (v == 0 || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) v = 0xFFFD;
                    cp = v;
                    j++;
                    ok = true;
                }
            } else {
                size_t k = j;
                while (k < len && k - j < 12 && isalnum((unsigned char)s[k])) k++;
                if (k > j) {
                    if (k < len && s[k] == ';' && entity_lookup(s + j, k - j, &cp)) {
                        ok = true;
                        j = k + 1;
                    } else if (legacy_named(s + j, k - j, &cp)) {
                        ok = true;
                        j = k;   /* HTML legacy references omit the semicolon */
                    }
                }
            }
            if (ok) {
                if (cp == 0xAD) { /* soft hyphen: invisible, keep layout stable */ i = j - 1; continue; }
                if (cp == 0x200C || cp == 0x200D) { i = j - 1; continue; }
                n = utf8_put(tmp, cp);
                if (n == 0) { i = j - 1; continue; }
                if (out) {
                    if (o + n <= cap) memcpy(out + o, tmp, n);
                }
                o += n;
                i = j - 1;
                continue;
            }
            /* Unknown reference: literal '&'. */
        }
        if (out) {
            if (o + 1 <= cap) out[o] = (char)c;
        }
        o++;
    }
    return o;
}

char *dom_decode_entities(dom_doc *doc, const char *s, size_t len) {
    if (!s) return arena_copy(doc, "", 0);
    size_t need = decode_run(s, len, NULL, 0);
    char *out = arena_alloc(doc, need + 1);
    if (!out) return NULL;
    decode_run(s, len, out, need);
    out[need] = 0;
    return out;
}

/* --------------------------------------------------------- DOM utilities */

void dom_reset(dom_doc *doc) {
    if (doc) memset(doc, 0, sizeof *doc);
}

dom_node *dom_create_element(dom_doc *doc, const char *tag) {
    if (!doc || !tag) return NULL;
    dom_node *n = new_node(doc, DOM_ELEMENT);
    if (!n) return NULL;
    char low[TAG_MAX];
    lower_copy(low, tag, strlen(tag), sizeof low);
    n->tag = arena_copy(doc, low, strlen(low));
    if (!n->tag) { doc->nnodes--; return NULL; }
    n->style = 0;
    return n;
}

dom_node *dom_create_text(dom_doc *doc, const char *text) {
    if (!doc || !text) return NULL;
    dom_node *n = new_node(doc, DOM_TEXT);
    if (!n) return NULL;
    size_t len = strlen(text);
    n->text = arena_copy(doc, text, len);
    if (!n->text) { doc->nnodes--; return NULL; }
    n->text_len = (uint32_t)len;
    return n;
}

void dom_append(dom_doc *doc, dom_node *parent, dom_node *child) {
    (void)doc;
    if (!parent || !child || parent == child) return;
    dom_remove(child);
    child->parent = parent;
    child->prev = parent->last;
    child->next = NULL;
    if (parent->last) parent->last->next = child;
    else parent->first = child;
    parent->last = child;
}

void dom_remove(dom_node *node) {
    if (!node || !node->parent) return;
    if (node->prev) node->prev->next = node->next;
    else node->parent->first = node->next;
    if (node->next) node->next->prev = node->prev;
    else node->parent->last = node->prev;
    node->parent = NULL;
    node->prev = node->next = NULL;
}

const char *dom_attr_get(const dom_doc *doc, const dom_node *node, const char *name) {
    if (!doc || !node || !name || node->type != DOM_ELEMENT) return NULL;
    int first = node->attr_first;
    for (int i = 0; i < node->nattr; i++) {
        int idx = first + i;
        if (idx < 0 || idx >= doc->nattrs) break;
        if (!strcmp(doc->attrs[idx].name, name)) return doc->attrs[idx].value;
    }
    return NULL;
}

bool dom_attr_set(dom_doc *doc, dom_node *node, const char *name, const char *value) {
    if (!doc || !node || !name || node->type != DOM_ELEMENT) return false;
    char low[TAG_MAX];
    lower_copy(low, name, strlen(name), sizeof low);
    int first = node->attr_first;
    for (int i = 0; i < node->nattr; i++) {
        int idx = first + i;
        if (idx >= doc->nattrs) break;
        if (!strcmp(doc->attrs[idx].name, low)) {
            char *v = arena_copy(doc, value ? value : "", value ? strlen(value) : 0);
            if (!v) return false;
            doc->attrs[idx].value = v;
            return true;
        }
    }
    if (doc->nattrs >= DOM_MAX_ATTRS) { doc->truncated = true; return false; }
    char *n = arena_copy(doc, low, strlen(low));
    char *v = arena_copy(doc, value ? value : "", value ? strlen(value) : 0);
    if (!n || !v) return false;
    if (!node->nattr) node->attr_first = (uint16_t)doc->nattrs;
    int idx = doc->nattrs++;
    doc->attrs[idx].name = n;
    doc->attrs[idx].value = v;
    node->nattr++;
    return true;
}

const char *dom_text_content(const dom_doc *doc, dom_node *node) {
    if (!doc || !node) return "";
    size_t total = 0;
    /* Iterative pre-order walk without recursion. */
    dom_node *stack[DOM_MAX_DEPTH * 2];
    int sp = 0;
    stack[sp++] = node;
    while (sp) {
        dom_node *n = stack[--sp];
        if (n->type == DOM_TEXT && n->text) total += n->text_len;
        for (dom_node *c = n->last; c; c = c->prev)
            if (sp < (int)ARRAY_LEN(stack)) stack[sp++] = c;
    }
    dom_doc *m = (dom_doc *)(uintptr_t)doc;
    char *out = arena_alloc(m, total + 1);
    if (!out) return "";
    size_t o = 0;
    sp = 0;
    stack[sp++] = node;
    while (sp) {
        dom_node *n = stack[--sp];
        if (n->type == DOM_TEXT && n->text) {
            memcpy(out + o, n->text, n->text_len);
            o += n->text_len;
        }
        for (dom_node *c = n->last; c; c = c->prev)
            if (sp < (int)ARRAY_LEN(stack)) stack[sp++] = c;
    }
    out[o] = 0;
    return out;
}

bool dom_tag_is(const dom_node *n, const char *tag) {
    return n && n->type == DOM_ELEMENT && n->tag && !strcmp(n->tag, tag);
}

bool dom_is_block_tag(const dom_node *n) {
    if (!n || n->type != DOM_ELEMENT || !n->tag) return false;
    static const char *const blocks[] = {
        "html", "body", "div", "p", "section", "article", "header", "footer",
        "main", "nav", "aside", "h1", "h2", "h3", "h4", "h5", "h6", "ul", "ol",
        "li", "dl", "dt", "dd", "table", "thead", "tbody", "tfoot", "tr", "td",
        "th", "caption", "blockquote", "pre", "form", "fieldset", "hr", "address",
        "figure", "figcaption", "details", "summary", "dialog", "hgroup", "menu",
        "dir", "center", "noscript", "template",
    };
    for (size_t i = 0; i < ARRAY_LEN(blocks); i++)
        if (!strcmp(n->tag, blocks[i])) return true;
    return false;
}

void dom_walk(dom_doc *doc, dom_node *root, dom_visit_fn fn, void *arg) {
    if (!doc || !root || !fn) return;
    if (!fn(doc, root, arg)) return;
    for (dom_node *c = root->first; c; c = c->next)
        dom_walk(doc, c, fn, arg);
}

/* --------------------------------------------------------------- parser */

static bool is_void_tag(const char *t) {
    static const char *const voids[] = {
        "area", "base", "br", "col", "embed", "hr", "img", "input", "link",
        "meta", "param", "source", "track", "wbr",
    };
    for (size_t i = 0; i < ARRAY_LEN(voids); i++) if (!strcmp(t, voids[i])) return true;
    return false;
}

static bool is_head_tag(const char *t) {
    return !strcmp(t, "title") || !strcmp(t, "meta") || !strcmp(t, "link") ||
           !strcmp(t, "base") || !strcmp(t, "style");
}

static bool is_raw_tag(const char *t) {
    return !strcmp(t, "script") || !strcmp(t, "style") ||
           !strcmp(t, "textarea") || !strcmp(t, "title");
}

static bool should_close_p(const char *t) {
    static const char *const pclosers[] = {
        "address", "article", "aside", "blockquote", "div", "dl", "fieldset",
        "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header",
        "hgroup", "hr", "main", "nav", "ol", "p", "pre", "section", "table",
        "ul", "figure", "details", "center", "menu", "dir",
    };
    for (size_t i = 0; i < ARRAY_LEN(pclosers); i++) if (!strcmp(t, pclosers[i])) return true;
    return false;
}

static dom_node *insertion(parser_t *p) {
    if (p->depth <= 0) return p->body;
    return p->stack[p->depth - 1];
}

static int stack_find(parser_t *p, const char *tag, int from) {
    if (from >= p->depth) from = p->depth - 1;
    for (int i = from; i >= 0; i--)
        if (p->stack[i]->type == DOM_ELEMENT && p->stack[i]->tag &&
            !strcmp(p->stack[i]->tag, tag)) return i;
    return -1;
}

static void stack_close_through(parser_t *p, int idx) {
    if (idx < 0) return;
    if (idx > p->depth) idx = p->depth;
    p->depth = idx;      /* element at idx and everything above it is closed */
}

static void close_topmost(parser_t *p, const char *tag) {
    int i = stack_find(p, tag, p->depth - 1);
    if (i >= 0) stack_close_through(p, i);
}

/* Skip an unterminated or terminated markup construct up to and including the
 * next '>'.  Used for doctypes and bogus comments. */
static void skip_to_gt(parser_t *p) {
    while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
    if (p->pos < p->len) p->pos++;
}

static size_t find_ci(const char *s, size_t len, size_t from, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return from;
    for (size_t i = from; i + n <= len; i++)
        if (ci_eq_n(s + i, needle, n)) return i;
    return len;
}

/* Read the remainder of a start tag: attributes and the closing '>'.
 * Returns true for a self-closing tag ('/>').  p->pos is left after '>'. */
static bool read_tag_tail(parser_t *p, dom_node *el) {
    dom_doc *doc = p->doc;
    bool selfclose = false;
    while (p->pos < p->len) {
        while (p->pos < p->len && is_ws(p->s[p->pos])) p->pos++;
        if (p->pos >= p->len) break;
        if (p->s[p->pos] == '>') { p->pos++; return selfclose; }
        if (p->s[p->pos] == '/' ) {
            p->pos++;
            if (p->pos < p->len && p->s[p->pos] == '>') { selfclose = true; p->pos++; return true; }
            continue;
        }
        size_t ns = p->pos;
        while (p->pos < p->len && !is_ws(p->s[p->pos]) && p->s[p->pos] != '=' &&
               p->s[p->pos] != '>' && p->s[p->pos] != '/') p->pos++;
        size_t nlen = p->pos - ns;
        if (!nlen) { p->pos++; continue; }
        char name[TAG_MAX];
        lower_copy(name, p->s + ns, nlen, sizeof name);
        while (p->pos < p->len && is_ws(p->s[p->pos])) p->pos++;
        const char *vraw = "";
        size_t vlen = 0;
        if (p->pos < p->len && p->s[p->pos] == '=') {
            p->pos++;
            while (p->pos < p->len && is_ws(p->s[p->pos])) p->pos++;
            if (p->pos < p->len && (p->s[p->pos] == '"' || p->s[p->pos] == '\'')) {
                char q = p->s[p->pos++];
                size_t vs = p->pos;
                while (p->pos < p->len && p->s[p->pos] != q) p->pos++;
                vraw = p->s + vs;
                vlen = p->pos - vs;
                if (p->pos < p->len) p->pos++;
            } else {
                size_t vs = p->pos;
                while (p->pos < p->len && !is_ws(p->s[p->pos]) && p->s[p->pos] != '>')
                    p->pos++;
                vraw = p->s + vs;
                vlen = p->pos - vs;
            }
        }
        if (el) {
            char *value = dom_decode_entities(doc, vraw, vlen);
            dom_attr_set(doc, el, name, value ? value : "");
        }
    }
    return selfclose;
}

static void add_text_node(parser_t *p, dom_node *parent, const char *text) {
    if (!parent || !text || !text[0]) return;
    dom_node *n = dom_create_text(p->doc, text);
    if (n) dom_append(p->doc, parent, n);
}

/* Capture the raw contents of script/style/textarea/title and advance past
 * the matching close tag.  The content starts at p->pos. */
static void capture_raw(parser_t *p, dom_node *el, const char *tag) {
    char close[24];
    ksnprintf(close, sizeof close, "</%s", tag);
    size_t at = find_ci(p->s, p->len, p->pos, close);
    size_t clen = at - p->pos;
    bool decode = !strcmp(tag, "textarea") || !strcmp(tag, "title");
    char *text = decode ? dom_decode_entities(p->doc, p->s + p->pos, clen)
                        : arena_copy(p->doc, p->s + p->pos, clen);
    if (el && text) add_text_node(p, el, text);
    if (el && !strcmp(tag, "title")) {
        if (text && !p->doc->title_text[0]) {
            strncpy(p->doc->title_text, text, sizeof p->doc->title_text - 1);
            p->doc->title_text[sizeof p->doc->title_text - 1] = 0;
            p->doc->title = el;
        }
    }
    p->pos = at;
    if (p->pos < p->len) {
        /* Skip "</tag" plus any whitespace and the '>'. */
        p->pos += strlen(close);
        while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
        if (p->pos < p->len) p->pos++;
    }
}

static void start_tag(parser_t *p, const char *tag) {
    dom_doc *doc = p->doc;

    if (!strcmp(tag, "html") || !strcmp(tag, "head")) {
        dom_node *el = !strcmp(tag, "html") ? p->html : NULL;
        bool sc = read_tag_tail(p, el);
        (void)sc;
        return;
    }
    if (!strcmp(tag, "body")) {
        p->body_started = true;
        bool sc = read_tag_tail(p, p->body);
        (void)sc;
        return;
    }

    bool head_only = !p->body_started && is_head_tag(tag);
    dom_node *target = head_only ? p->head : insertion(p);

    if (!head_only) p->body_started = true;

    /* Implied end tags, in the order the HTML5 tree builder applies them. */
    if (!head_only) {
        if (should_close_p(tag)) close_topmost(p, "p");
        if (!strcmp(tag, "li")) close_topmost(p, "li");
        if (!strcmp(tag, "dt") || !strcmp(tag, "dd")) {
            close_topmost(p, "dt");
            close_topmost(p, "dd");
        }
        if (!strcmp(tag, "option")) close_topmost(p, "option");
        if (!strcmp(tag, "optgroup")) {
            close_topmost(p, "option");
            close_topmost(p, "optgroup");
        }
        if (!strcmp(tag, "tr")) {
            close_topmost(p, "td");
            close_topmost(p, "th");
            close_topmost(p, "tr");
        }
        if (!strcmp(tag, "td") || !strcmp(tag, "th")) {
            close_topmost(p, "td");
            close_topmost(p, "th");
        }
        if (!strcmp(tag, "thead") || !strcmp(tag, "tbody") || !strcmp(tag, "tfoot")) {
            close_topmost(p, "td");
            close_topmost(p, "th");
            close_topmost(p, "tr");
            close_topmost(p, "thead");
            close_topmost(p, "tbody");
            close_topmost(p, "tfoot");
        }
        if (!strcmp(tag, "a")) close_topmost(p, "a");
        if (!strcmp(tag, "button")) close_topmost(p, "button");

        /* Table structure that pages leave implicit. */
        if (!strcmp(tag, "tr")) {
            dom_node *at = insertion(p);
            if (at && dom_tag_is(at, "table")) {
                dom_node *tb = dom_create_element(doc, "tbody");
                if (tb) {
                    dom_append(doc, at, tb);
                    if (p->depth < DOM_MAX_DEPTH) p->stack[p->depth++] = tb;
                    else doc->truncated = true;
                }
            }
        } else if (!strcmp(tag, "td") || !strcmp(tag, "th")) {
            dom_node *at = insertion(p);
            if (at && dom_tag_is(at, "table")) {
                dom_node *tb = dom_create_element(doc, "tbody");
                if (tb) {
                    dom_append(doc, at, tb);
                    if (p->depth < DOM_MAX_DEPTH) p->stack[p->depth++] = tb;
                    else doc->truncated = true;
                }
                at = insertion(p);
            }
            if (at && dom_tag_is(at, "tbody")) {
                dom_node *tr = dom_create_element(doc, "tr");
                if (tr) {
                    dom_append(doc, at, tr);
                    if (p->depth < DOM_MAX_DEPTH) p->stack[p->depth++] = tr;
                    else doc->truncated = true;
                }
            }
        }
    }

    target = head_only ? p->head : insertion(p);
    if (!target) target = p->body;

    dom_node *el = dom_create_element(doc, tag);
    if (!el) { p->exhausted = true; return; }
    dom_append(doc, target, el);
    bool selfclose = read_tag_tail(p, el);

    if (is_raw_tag(tag)) {
        capture_raw(p, el, tag);
        return;
    }
    if (is_void_tag(tag) || selfclose) return;

    if (p->depth < DOM_MAX_DEPTH) {
        p->stack[p->depth++] = el;
    } else {
        /* Too deep to represent: keep the element as a leaf under the current
         * parent so later content becomes its sibling instead of nesting
         * further.  Mark the document so callers can report it. */
        doc->truncated = true;
    }
}

static void end_tag(parser_t *p, const char *tag) {
    if (!strcmp(tag, "html") || !strcmp(tag, "body") || !strcmp(tag, "head")) return;
    int i = stack_find(p, tag, p->depth - 1);
    if (i < 0) return;          /* stray end tag */
    if (!strcmp(tag, "p") && i < 0) return;
    stack_close_through(p, i);
}

bool dom_parse(dom_doc *doc, const char *html, size_t len) {
    if (!doc) return false;
    dom_reset(doc);

    parser_t p;
    memset(&p, 0, sizeof p);
    p.doc = doc;
    p.s = html ? html : "";
    p.len = html ? len : 0;

    p.html = dom_create_element(doc, "html");
    p.head = dom_create_element(doc, "head");
    p.body = dom_create_element(doc, "body");
    if (!p.html || !p.head || !p.body) {
        doc->truncated = true;
        return false;
    }
    doc->document = p.html;
    doc->head = p.head;
    doc->body = p.body;
    dom_append(doc, p.html, p.head);
    dom_append(doc, p.html, p.body);
    p.stack[p.depth++] = p.body;

    while (p.pos < p.len) {
        if (p.exhausted) break;
        char c = p.s[p.pos];
        if (c == '<') {
            size_t save = p.pos;
            size_t j = p.pos + 1;
            if (j + 3 <= p.len && !strncmp(p.s + j, "!--", 3)) {
                size_t end = find_ci(p.s, p.len, j + 3, "-->");
                if (doc->nnodes < DOM_MAX_NODES) {
                    dom_node *cm = new_node(doc, DOM_COMMENT);
                    if (cm) dom_append(doc, insertion(&p), cm);
                }
                p.pos = end < p.len ? end + 3 : p.len;
                continue;
            }
            if (j < p.len && (c = p.s[j], c == '!' || c == '?')) {
                p.pos = j;
                skip_to_gt(&p);
                continue;
            }
            if (j < p.len && p.s[j] == '/' && j + 1 < p.len) {
                size_t ns = j + 1;
                size_t ne = ns;
                while (ne < p.len && (isalnum((unsigned char)p.s[ne]) ||
                                      p.s[ne] == '-' || p.s[ne] == '_' || p.s[ne] == ':'))
                    ne++;
                if (ne == ns) { p.pos = save + 1; add_text_node(&p, insertion(&p), "<"); continue; }
                char name[TAG_MAX];
                lower_copy(name, p.s + ns, ne - ns, sizeof name);
                p.pos = ne;
                while (p.pos < p.len && p.s[p.pos] != '>') p.pos++;
                if (p.pos < p.len) p.pos++;
                end_tag(&p, name);
                continue;
            }
            if (j < p.len && isalpha((unsigned char)p.s[j])) {
                size_t ns = j;
                size_t ne = ns;
                while (ne < p.len && (isalnum((unsigned char)p.s[ne]) ||
                                      p.s[ne] == '-' || p.s[ne] == '_' || p.s[ne] == ':'))
                    ne++;
                char name[TAG_MAX];
                lower_copy(name, p.s + ns, ne - ns, sizeof name);
                p.pos = ne;
                start_tag(&p, name);
                continue;
            }
            /* A lone '<' that starts nothing is text. */
            p.pos = save + 1;
            add_text_node(&p, insertion(&p), "<");
            continue;
        }

        /* Text run up to the next '<'. */
        size_t end = p.pos;
        while (end < p.len && p.s[end] != '<') end++;
        char *text = dom_decode_entities(doc, p.s + p.pos, end - p.pos);
        if (text && text[0]) {
            bool ws = str_is_ws(text);
            if (p.depth <= 1 && !p.body_started && ws) {
                /* leading whitespace before any body content */
            } else {
                if (!p.body_started && !ws) p.body_started = true;
                dom_node *at = p.body_started ? insertion(&p) : p.head;
                if (at) add_text_node(&p, at, text);
            }
        }
        p.pos = end;
    }

    if (!doc->document || !doc->body) doc->truncated = true;
    bool empty = !html || !len;
    return !(empty || p.exhausted);
}

/* -------------------------------------------------------------- selftest */

static bool text_is(dom_doc *doc, dom_node *n, const char *want) {
    return !strcmp(dom_text_content(doc, n), want);
}

static dom_node *child_tag(dom_node *parent, const char *tag) {
    for (dom_node *c = parent ? parent->first : NULL; c; c = c->next)
        if (dom_tag_is(c, tag)) return c;
    return NULL;
}

int dom_selftest(char *detail, size_t cap) {
    static dom_doc doc;
    int fails = 0;

    static const char page[] =
        "<!DOCTYPE html>\n"
        "<html><head><title>Hi &amp; bye</title>"
        "<meta charset=\"utf-8\"><style>body{color:red}</style></head>\n"
        "<body class=main>"
        "<div id=main class=\"a b\"><p>one<div>two</div>"
        "<ul><li>a<li>b</ul>"
        "<table><tr><td>c1<td>c2<tr><td>c3</table>"
        "<a href=\"/x?a=1&amp;b=2\">link</a>"
        "<script>if (a < b) { x = \"<div>\"; }</script>"
        "<textarea>&lt;raw&gt;</textarea>"
        "<p>caf&eacute; &amp; &#x41; &#66;</p>"
        "<img src=\"pic.png\" alt=\"p\">"
        "</div></body></html>";

    if (!dom_parse(&doc, page, sizeof page - 1)) {
        fails++;
        if (detail) ksnprintf(detail, cap, "parse of the reference page failed");
        return fails;
    }
    if (!doc.document || strcmp(doc.document->tag, "html")) fails++;
    if (!doc.head || strcmp(doc.head->tag, "head")) fails++;
    if (!doc.body || strcmp(doc.body->tag, "body")) fails++;
    if (strcmp(doc.title_text, "Hi & bye")) fails++;
    if (!doc.title || strcmp(doc.title->tag, "title")) fails++;
    if (!doc.head->first || strcmp(doc.head->first->tag, "title")) fails++;

    dom_node *div = child_tag(doc.body, "div");
    if (!div) {
        fails++;
    } else {
        const char *id = dom_attr_get(&doc, div, "id");
        const char *cls = dom_attr_get(&doc, div, "class");
        if (!id || strcmp(id, "main")) fails++;
        if (!cls || strcmp(cls, "a b")) fails++;

        /* <p>one<div> => the div is a sibling of the p, not its child. */
        dom_node *p1 = child_tag(div, "p");
        dom_node *d2 = p1 ? p1->next : NULL;
        if (!p1 || !text_is(&doc, p1, "one")) fails++;
        if (!d2 || !dom_tag_is(d2, "div") || !text_is(&doc, d2, "two")) fails++;

        dom_node *ul = child_tag(div, "ul");
        if (!ul) {
            fails++;
        } else {
            int lis = 0;
            for (dom_node *c = ul->first; c; c = c->next) if (dom_tag_is(c, "li")) lis++;
            if (lis != 2) fails++;
        }

        dom_node *table = child_tag(div, "table");
        if (!table) {
            fails++;
        } else {
            dom_node *tbody = child_tag(table, "tbody");
            if (!tbody) fails++;
            else {
                int rows = 0, cells = 0;
                for (dom_node *tr = tbody->first; tr; tr = tr->next) {
                    if (!dom_tag_is(tr, "tr")) continue;
                    rows++;
                    for (dom_node *td = tr->first; td; td = td->next)
                        if (dom_tag_is(td, "td") || dom_tag_is(td, "th")) cells++;
                }
                if (rows != 2 || cells != 3) fails++;
            }
        }

        dom_node *a = child_tag(div, "a");
        const char *href = a ? dom_attr_get(&doc, a, "href") : NULL;
        if (!href || strcmp(href, "/x?a=1&b=2")) fails++;
        if (!a || !text_is(&doc, a, "link")) fails++;

        dom_node *sc = child_tag(div, "script");
        if (!sc || !strstr(dom_text_content(&doc, sc), "if (a < b) { x = \"<div>\"; }"))
            fails++;

        dom_node *ta = child_tag(div, "textarea");
        if (!ta || !text_is(&doc, ta, "<raw>")) fails++;

        dom_node *p2 = NULL;
        for (dom_node *c = div->first; c; c = c->next)
            if (dom_tag_is(c, "p") && c != p1) p2 = c;
        if (!p2 || !text_is(&doc, p2, "caf\xC3\xA9 & A B")) fails++;

        dom_node *img = child_tag(div, "img");
        if (!img || !is_void_tag("img") || img->first) fails++;
    }

    /* A table with no <tbody> or <tr> at all still gets both. */
    static const char t2[] = "<table><td>x</td></table>";
    if (!dom_parse(&doc, t2, sizeof t2 - 1)) fails++;
    else {
        dom_node *tb = child_tag(doc.body, "table");
        dom_node *tbody = tb ? child_tag(tb, "tbody") : NULL;
        dom_node *tr = tbody ? child_tag(tbody, "tr") : NULL;
        dom_node *td = tr ? child_tag(tr, "td") : NULL;
        if (!td || !text_is(&doc, td, "x")) fails++;
    }

    /* Nesting deeper than the stack must flatten and still parse. */
    static char deep[4096];
    size_t dp = 0;
    for (int i = 0; i < 200 && dp + 5 < sizeof deep; i++) {
        memcpy(deep + dp, "<div>", 5);
        dp += 5;
    }
    bool deep_ok = dom_parse(&doc, deep, dp);
    if (!deep_ok || !doc.truncated || doc.nnodes >= DOM_MAX_NODES) fails++;

    /* 5000 levels may exhaust the node table; it must not crash or recurse
     * without bound, and it must report the truncation. */
    static char deeper[32768];
    size_t dq = 0;
    for (int i = 0; i < 5000 && dq + 5 < sizeof deeper; i++) {
        memcpy(deeper + dq, "<div>", 5);
        dq += 5;
    }
    dom_parse(&doc, deeper, dq);
    if (!doc.truncated) fails++;

    /* A huge document stops at the limits and reports it. */
    static char big[2 * 1024 * 1024];
    for (size_t i = 0; i + 6 < sizeof big; i += 6)
        memcpy(big + i, "<span>", 6);
    bool big_ok = dom_parse(&doc, big, sizeof big - 1);
    if (big_ok || !doc.truncated) fails++;

    /* Unterminated markup and stray end tags must not crash. */
    static const char broken[] = "</div></p><div><span>text<!-- open";
    dom_parse(&doc, broken, sizeof broken - 1);
    if (!doc.body) fails++;

    /* Empty input still gives a usable skeleton but reports false. */
    if (dom_parse(&doc, "", 0) || !doc.body || !doc.head) fails++;

    /* DOM manipulation API: create, attribute update, re-parent, remove. */
    dom_reset(&doc);
    dom_node *root = dom_create_element(&doc, "DIV");
    dom_node *a = dom_create_text(&doc, "a");
    dom_node *b = dom_create_text(&doc, "b");
    if (!root || !a || !b) fails++;
    if (!dom_attr_set(&doc, root, "ID", "one") ||
        !dom_attr_set(&doc, root, "id", "two") ||
        strcmp(dom_attr_get(&doc, root, "id"), "two") || root->nattr != 1) fails++;
    dom_append(&doc, root, a);
    dom_append(&doc, root, b);
    dom_remove(a);
    dom_append(&doc, root, a);
    if (!root->first || strcmp(dom_text_content(&doc, root), "ba")) fails++;
    if (root->first != b || root->last != a || a->prev != b || b->next != a) fails++;
    if (!dom_is_block_tag(root) || dom_tag_is(root, "span")) fails++;

    if (detail) {
        ksnprintf(detail, cap, "%d nodes, %d attrs, %u arena bytes%s",
                  doc.nnodes, doc.nattrs, (unsigned)doc.arena_used,
                  doc.truncated ? ", limits hit" : "");
    }
    return fails;
}
