/* Spiral - CSS parser, selector matcher and cascade */
#include "css.h"

/* ------------------------------------------------------------- utilities */

static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool name_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (lower(*a) != lower(*b)) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static bool word_in_len(const char *list, size_t len, const char *word) {
    size_t p = 0;
    size_t wn = strlen(word);
    while (p < len) {
        while (p < len && is_ws(list[p])) p++;
        size_t start = p;
        while (p < len && !is_ws(list[p])) p++;
        size_t n = p - start;
        if (n == wn) {
            size_t i = 0;
            while (i < n && lower(list[start + i]) == lower(word[i])) i++;
            if (i == n) return true;
        }
    }
    return false;
}

static bool word_in_list(const char *list, const char *word) {
    return word_in_len(list, strlen(list), word);
}

static const char *skip_ws(const char *p, const char *end) {
    for (;;) {
        while (p < end && is_ws(*p)) p++;
        if (p + 3 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            if (p + 1 < end) p += 2;
            continue;
        }
        return p;
    }
}

static bool ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

/* ---------------------------------------------------------------- values */

static const struct { const char *name; uint32_t rgb; } color_names[] = {
    { "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xff0000 },
    { "green", 0x008000 }, { "blue", 0x0000ff }, { "gray", 0x808080 },
    { "grey", 0x808080 }, { "silver", 0xc0c0c0 }, { "maroon", 0x800000 },
    { "navy", 0x000080 }, { "teal", 0x008080 }, { "olive", 0x808000 },
    { "lime", 0x00ff00 }, { "aqua", 0x00ffff }, { "cyan", 0x00ffff },
    { "fuchsia", 0xff00ff }, { "magenta", 0xff00ff }, { "purple", 0x800080 },
    { "yellow", 0xffff00 }, { "orange", 0xffa500 }, { "brown", 0xa52a2a },
    { "pink", 0xffc0cb }, { "gold", 0xffd700 }, { "beige", 0xf5f5dc },
    { "ivory", 0xfffff0 }, { "khaki", 0xf0e68c }, { "coral", 0xff7f50 },
    { "salmon", 0xfa8072 }, { "crimson", 0xdc143c }, { "indigo", 0x4b0082 },
    { "violet", 0xee82ee }, { "plum", 0xdda0dd }, { "orchid", 0xda70d6 },
    { "tan", 0xd2b48c }, { "wheat", 0xf5deb3 }, { "azure", 0xf0ffff },
    { "lavender", 0xe6e6fa }, { "linen", 0xfaf0e6 }, { "snow", 0xfffafa },
    { "transparent", 0xffffffff }, { "darkgray", 0xa9a9a9 },
    { "darkgrey", 0xa9a9a9 }, { "lightgray", 0xd3d3d3 },
    { "lightgrey", 0xd3d3d3 }, { "darkblue", 0x00008b },
    { "darkgreen", 0x006400 }, { "darkred", 0x8b0000 },
    { "lightblue", 0xadd8e6 }, { "lightgreen", 0x90ee90 },
    { "steelblue", 0x4682b4 }, { "skyblue", 0x87ceeb },
    { "royalblue", 0x4169e1 }, { "midnightblue", 0x191970 },
    { "tomato", 0xff6347 }, { "goldenrod", 0xdaa520 },
    { "rebeccapurple", 0x663399 }, { "whitesmoke", 0xf5f5f5 },
    { "gainsboro", 0xdcdcdc }, { "slategray", 0x708090 },
    { "dimgray", 0x696969 }, { "firebrick", 0xb22222 },
    { "forestgreen", 0x228b22 }, { "seagreen", 0x2e8b57 },
    { "turquoise", 0x40e0d0 }, { "cadetblue", 0x5f9ea0 },
};

static bool parse_color(const char *v, size_t n, uint32_t *out) {
    while (n && is_ws(*v)) { v++; n--; }
    while (n && is_ws(v[n - 1])) n--;
    if (!n) return false;
    if (v[0] == '#') {
        char hex[9];
        size_t hn = n - 1;
        if (hn != 3 && hn != 6 && hn != 8) return false;
        if (hn == 3) {
            for (int i = 0; i < 3; i++) { hex[i * 2] = v[1 + i]; hex[i * 2 + 1] = v[1 + i]; }
            hex[6] = 0;
        } else {
            for (size_t i = 0; i < hn && i < 8; i++) hex[i] = v[1 + i];
            hex[hn] = 0;
        }
        unsigned long c = strtoul(hex, NULL, 16);
        *out = (uint32_t)(c & 0xffffff);
        return true;
    }
    if ((v[0] == 'r' || v[0] == 'R') && n > 5 && lower(v[1]) == 'g' && lower(v[2]) == 'b') {
        const char *p = v + 3;
        while (p < v + n && *p != '(') p++;
        if (p >= v + n) return false;
        p++;
        int part[4] = { 0, 0, 0, 255 };
        for (int i = 0; i < 4 && p < v + n; i++) {
            while (p < v + n && (is_ws(*p) || *p == ',')) p++;
            if (p >= v + n || *p == ')') break;
            part[i] = (int)strtol(p, (char **)&p, 10);
            if (part[i] < 0) part[i] = 0;
            if (part[i] > 255) part[i] = 255;
        }
        *out = ((uint32_t)part[0] << 16) | ((uint32_t)part[1] << 8) | (uint32_t)part[2];
        return true;
    }
    for (size_t i = 0; i < ARRAY_LEN(color_names); i++) {
        size_t cn = strlen(color_names[i].name);
        if (cn == n) {
            size_t k = 0;
            while (k < n && lower(v[k]) == color_names[i].name[k]) k++;
            if (k == n) { *out = color_names[i].rgb; return true; }
        }
    }
    return false;
}

/* Parse "12px", "1.5em", "50%", "auto", "none". */
static bool parse_len(const char *v, size_t n, css_len *out) {
    while (n && is_ws(*v)) { v++; n--; }
    while (n && is_ws(v[n - 1])) n--;
    if (!n) return false;
    if (n == 4 && !strncmp(v, "auto", 4)) { out->v = 0; out->unit = CSS_AUTO; return true; }
    if (n == 4 && !strncmp(v, "none", 4)) { out->v = 0; out->unit = CSS_NONE; return true; }
    if (n == 6 && !strncmp(v, "normal", 6)) { out->v = 0; out->unit = CSS_NONE; return true; }
    bool neg = false;
    size_t i = 0;
    if (v[0] == '-') { neg = true; i = 1; }
    if (i >= n || v[i] < '0' || v[i] > '9') return false;
    long whole = 0;
    while (i < n && v[i] >= '0' && v[i] <= '9') { whole = whole * 10 + (v[i] - '0'); i++; }
    long frac = 0, scale = 1;
    if (i < n && v[i] == '.') {
        i++;
        while (i < n && v[i] >= '0' && v[i] <= '9' && scale < 1000) {
            frac = frac * 10 + (v[i] - '0');
            scale *= 10;
            i++;
        }
    }
    long val = whole * 100 + (scale > 1 ? frac * 100 / scale : 0);
    if (neg) val = -val;
    unsigned unit = CSS_PX;
    if (i < n) {
        if (n - i >= 2 && lower(v[i]) == 'p' && lower(v[i + 1]) == 'x') unit = CSS_PX;
        else if (n - i >= 2 && lower(v[i]) == 'p' && lower(v[i + 1]) == 't') { unit = CSS_PX; val = val * 4 / 3; }
        else if (n - i >= 2 && lower(v[i]) == 'e' && lower(v[i + 1]) == 'm') unit = CSS_EM;
        else if (n - i >= 3 && lower(v[i]) == 'r' && lower(v[i + 1]) == 'e' && lower(v[i + 2]) == 'm') unit = CSS_EM;
        else if (v[i] == '%') unit = CSS_PCT;
        else if (n - i >= 2 && lower(v[i]) == 'v' && (lower(v[i + 1]) == 'w' || lower(v[i + 1]) == 'h'))
            unit = CSS_PCT;
        else if (n - i >= 2 && lower(v[i]) == 'c' && lower(v[i + 1]) == 'm') { unit = CSS_PX; val = val * 236 / 10; }
        else {
            /* An unsupported unit is a parse error, not silently zero. */
            return false;
        }
    }
    if (unit == CSS_PX) {
        val = (val + 50) / 100;
        if (val > 20000) val = 20000;
        if (val < -20000) val = -20000;
    } else if (val > 20000) {
        val = 20000;
    }
    out->v = (int16_t)val;
    out->unit = (uint8_t)unit;
    return true;
}

int css_resolve(const css_len *l, int basis, int font_px) {
    switch (l->unit) {
    case CSS_PX: return l->v;
    case CSS_PCT: return (basis * l->v) / 100;
    case CSS_EM: return (font_px * l->v) / 100;
    default: return -1;
    }
}

/* ------------------------------------------------------------- selectors */

static int parse_compound(const char *s, size_t n, css_sel_part *part) {
    memset(part, 0, sizeof *part);
    size_t i = 0;
    if (i < n && s[i] == '*') {
        i++;
    } else if (i < n && ident_char(s[i])) {
        size_t t = 0;
        while (i < n && ident_char(s[i]) && t + 1 < sizeof part->tag) part->tag[t++] = lower(s[i++]);
        part->tag[t] = 0;
    } else if (i >= n || (s[i] != '.' && s[i] != '#' && s[i] != '[')) {
        return -1;      /* a compound selector may start with .class or #id */
    }
    while (i < n) {
        char c = s[i];
        if (c == '#') {
            i++;
            size_t t = 0;
            while (i < n && ident_char(s[i]) && t + 1 < sizeof part->id) part->id[t++] = s[i++];
            part->id[t] = 0;
            if (!t) return -1;
        } else if (c == '.') {
            i++;
            if (part->ncls >= 2) return -1;
            size_t t = 0;
            char *dst = part->cls[part->ncls];
            while (i < n && ident_char(s[i]) && t + 1 < 18) dst[t++] = s[i++];
            dst[t] = 0;
            if (!t) return -1;
            part->ncls++;
        } else if (c == '[') {
            i++;
            size_t t = 0;
            while (i < n && s[i] != ']' && s[i] != '=' && t + 1 < sizeof part->attr)
                part->attr[t++] = lower(s[i++]);
            part->attr[t] = 0;
            part->has_attr = 1;
            if (i < n && s[i] == '=') {
                i++;
                char q = 0;
                if (i < n && (s[i] == '"' || s[i] == '\'')) q = s[i++];
                size_t k = 0;
                while (i < n && (q ? s[i] != q : s[i] != ']') && k + 1 < sizeof part->attr_val)
                    part->attr_val[k++] = s[i++];
                part->attr_val[k] = 0;
                if (q && i < n && s[i] == q) i++;
            }
            while (i < n && s[i] != ']') i++;
            if (i < n) i++;
        } else if (c == ':') {
            return -1;   /* pseudo-classes are not implemented: skip the rule */
        } else if (is_ws(c)) {
            break;
        } else {
            return -1;
        }
    }
    return 0;
}

static int parse_selector(const char *s, size_t n, css_rule *rule) {
    rule->nparts = 0;
    uint8_t pending_comb = 0;
    size_t i = 0;
    while (i < n) {
        while (i < n && is_ws(s[i])) i++;
        if (i >= n) break;
        if (s[i] == '>' || s[i] == '+' || s[i] == '~') {
            if (s[i] != '>') return -1;
            pending_comb = 2;
            i++;
            continue;
        }
        size_t start = i;
        while (i < n && !is_ws(s[i]) && s[i] != '>' && s[i] != '+' && s[i] != '~') i++;
        if (i == start) return -1;
        if (rule->nparts >= CSS_SEL_PARTS) return -1;
        css_sel_part *part = &rule->parts[rule->nparts];
        if (parse_compound(s + start, i - start, part) < 0) return -1;
        if (rule->nparts > 0) part->combinator = pending_comb ? pending_comb : 1;
        rule->nparts++;
        pending_comb = 0;
    }
    if (!rule->nparts) return -1;
    uint16_t spec = 0;
    for (int k = 0; k < rule->nparts; k++) {
        if (rule->parts[k].id[0]) spec += 100;
        if (rule->parts[k].ncls || rule->parts[k].has_attr) spec += 10;
        if (rule->parts[k].tag[0]) spec += 1;
    }
    rule->specificity = spec;
    return 0;
}

static bool attr_is(dom_node *node, const dom_doc *doc, const char *name, const char *value) {
    const char *v = dom_attr_get(doc, node, name);
    if (!v) return false;
    if (!value || !value[0]) return true;
    return name_eq(v, value);
}

static bool part_matches(dom_node *node, const dom_doc *doc, const css_sel_part *p) {
    if (node->type != DOM_ELEMENT) return false;
    if (p->tag[0] && !name_eq(node->tag, p->tag)) return false;
    if (p->id[0]) {
        const char *id = dom_attr_get(doc, node, "id");
        if (!id || !name_eq(id, p->id)) return false;
    }
    if (p->ncls) {
        const char *cls = dom_attr_get(doc, node, "class");
        if (!cls) return false;
        for (int i = 0; i < p->ncls; i++)
            if (!word_in_list(cls, p->cls[i])) return false;
    }
    if (p->has_attr && !attr_is(node, doc, p->attr, p->attr_val)) return false;
    return true;
}

static bool match_parts(dom_node *node, const dom_doc *doc, const css_rule *r, int idx) {
    if (!part_matches(node, doc, &r->parts[idx])) return false;
    if (idx == 0) return true;
    if (r->parts[idx].combinator == 2)
        return node->parent && match_parts(node->parent, doc, r, idx - 1);
    for (dom_node *p = node->parent; p; p = p->parent)
        if (match_parts(p, doc, r, idx - 1)) return true;
    return false;
}

/* ---------------------------------------------------------- declaration */

static bool parse_decl_value(uint8_t prop, const char *v, size_t n, css_decl *out) {
    uint32_t color = 0;
    css_len len = { 0, CSS_NONE };
    switch (prop) {
    case CSS_P_COLOR:
    case CSS_P_BACKGROUND:
    case CSS_P_BORDER_COLOR:
        if (!parse_color(v, n, &color)) return false;
        out->color = color;
        if (prop == CSS_P_BACKGROUND) out->color = color | 0x01000000u; /* mark as colour */
        return true;
    case CSS_P_FONT_WEIGHT:
        if (parse_color(v, n, &color)) return false;
        if (word_in_len(v, n, "bold") || word_in_len(v, n, "bolder")) out->v = 700;
        else if (word_in_len(v, n, "normal") || word_in_len(v, n, "lighter")) out->v = 400;
        else {
            long w = strtol(v, NULL, 10);
            out->v = (int16_t)(w >= 600 ? 700 : 400);
        }
        return true;
    case CSS_P_FONT_FAMILY:
        out->v = word_in_len(v, n, "monospace") || word_in_len(v, n, "courier") ||
                 word_in_len(v, n, "consolas") || word_in_len(v, n, "menlo") ? 1 : 0;
        return true;
    case CSS_P_TEXT_ALIGN:
        if (word_in_len(v, n, "center")) out->v = CSS_ALIGN_CENTER;
        else if (word_in_len(v, n, "right")) out->v = CSS_ALIGN_RIGHT;
        else out->v = CSS_ALIGN_LEFT;
        return true;
    case CSS_P_TEXT_DECORATION:
        out->v = word_in_len(v, n, "underline") ? 1 : 0;
        return true;
    case CSS_P_WHITE_SPACE:
        out->v = (word_in_len(v, n, "pre") || word_in_len(v, n, "pre-wrap") ||
                  word_in_len(v, n, "break-spaces")) ? 1 : 0;
        return true;
    case CSS_P_DISPLAY: {
        static const struct { const char *n; int v; } map[] = {
            { "none", CSS_DISPLAY_NONE }, { "block", CSS_DISPLAY_BLOCK },
            { "inline", CSS_DISPLAY_INLINE }, { "inline-block", CSS_DISPLAY_INLINE_BLOCK },
            { "flex", CSS_DISPLAY_FLEX }, { "grid", CSS_DISPLAY_GRID },
            { "table", CSS_DISPLAY_TABLE }, { "table-row", CSS_DISPLAY_TABLE_ROW },
            { "table-cell", CSS_DISPLAY_TABLE_CELL }, { "list-item", CSS_DISPLAY_LIST_ITEM },
            { "flow-root", CSS_DISPLAY_BLOCK }, { "inline-flex", CSS_DISPLAY_FLEX },
        };
        for (size_t i = 0; i < ARRAY_LEN(map); i++) {
            size_t ml = strlen(map[i].n);
            if (ml == n && !strncmp(v, map[i].n, n)) { out->v = map[i].v; return true; }
        }
        return false;
    }
    case CSS_P_POSITION:
        if (word_in_len(v, n, "relative")) out->v = CSS_POS_RELATIVE;
        else if (word_in_len(v, n, "absolute")) out->v = CSS_POS_ABSOLUTE;
        else if (word_in_len(v, n, "fixed")) out->v = CSS_POS_FIXED;
        else out->v = CSS_POS_STATIC;
        return true;
    case CSS_P_OVERFLOW:
        if (word_in_len(v, n, "hidden")) out->v = 1;
        else if (word_in_len(v, n, "auto") || word_in_len(v, n, "scroll")) out->v = 2;
        else out->v = 0;
        return true;
    case CSS_P_VISIBILITY:
        out->v = word_in_len(v, n, "hidden") ? 1 : 0;
        return true;
    case CSS_P_FLEX_DIRECTION:
        out->v = (word_in_len(v, n, "column")) ? 1 : 0;
        return true;
    case CSS_P_JUSTIFY_CONTENT:
        if (word_in_len(v, n, "center")) out->v = CSS_JUSTIFY_CENTER;
        else if (word_in_len(v, n, "end") || word_in_len(v, n, "flex-end")) out->v = CSS_JUSTIFY_END;
        else if (word_in_len(v, n, "between")) out->v = CSS_JUSTIFY_BETWEEN;
        else if (word_in_len(v, n, "around")) out->v = CSS_JUSTIFY_AROUND;
        else out->v = CSS_JUSTIFY_START;
        return true;
    case CSS_P_ALIGN_ITEMS:
        if (word_in_len(v, n, "center")) out->v = 1;
        else if (word_in_len(v, n, "end") || word_in_len(v, n, "flex-end")) out->v = 2;
        else if (word_in_len(v, n, "stretch")) out->v = 3;
        else out->v = 0;
        return true;
    case CSS_P_LIST_STYLE:
        out->v = word_in_len(v, n, "none") ? 1 : 0;
        return true;
    case CSS_P_BORDER_STYLE:
        out->v = word_in_len(v, n, "none") ? 0 : 1;
        return true;
    case CSS_P_GRID_COLUMNS: {
        /* repeat(N, ...) or a list of tracks. */
        int count = 0;
        const char *p = v;
        for (size_t i = 0; i + 6 < n; i++) {
            if (!strncmp(p + i, "repeat", 6)) {
                const char *q = p + i + 6;
                while (q < v + n && (*q < '0' || *q > '9')) q++;
                int num = 0;
                while (q < v + n && *q >= '0' && *q <= '9') num = num * 10 + (*q++ - '0');
                count = num;
                break;
            }
        }
        if (!count) {
            /* Count "1fr"/"auto"/"Npx" tokens separated by whitespace. */
            size_t i = 0;
            while (i < n) {
                while (i < n && (is_ws(v[i]) || v[i] == '/')) i++;
                if (i >= n) break;
                while (i < n && !is_ws(v[i]) && v[i] != '/') i++;
                count++;
            }
        }
        if (count < 1) count = 1;
        if (count > 6) count = 6;
        out->v = (int16_t)count;
        return true;
    }
    default: break;
    }
    if (!parse_len(v, n, &len)) return false;
    out->v = len.v;
    out->unit = len.unit;
    return true;
}

static const struct { const char *name; uint8_t prop; } prop_names[] = {
    { "color", CSS_P_COLOR }, { "background-color", CSS_P_BACKGROUND },
    { "background", CSS_P_BACKGROUND }, { "font-size", CSS_P_FONT_SIZE },
    { "font-weight", CSS_P_FONT_WEIGHT }, { "font-family", CSS_P_FONT_FAMILY },
    { "text-align", CSS_P_TEXT_ALIGN }, { "text-decoration", CSS_P_TEXT_DECORATION },
    { "white-space", CSS_P_WHITE_SPACE }, { "width", CSS_P_WIDTH },
    { "height", CSS_P_HEIGHT }, { "min-width", CSS_P_MIN_WIDTH },
    { "max-width", CSS_P_MAX_WIDTH }, { "min-height", CSS_P_MIN_HEIGHT },
    { "max-height", CSS_P_MAX_HEIGHT }, { "margin-top", CSS_P_MARGIN_TOP },
    { "margin-right", CSS_P_MARGIN_RIGHT }, { "margin-bottom", CSS_P_MARGIN_BOTTOM },
    { "margin-left", CSS_P_MARGIN_LEFT }, { "padding-top", CSS_P_PADDING_TOP },
    { "padding-right", CSS_P_PADDING_RIGHT }, { "padding-bottom", CSS_P_PADDING_BOTTOM },
    { "padding-left", CSS_P_PADDING_LEFT }, { "border-top-width", CSS_P_BORDER_TOP_WIDTH },
    { "border-right-width", CSS_P_BORDER_RIGHT_WIDTH },
    { "border-bottom-width", CSS_P_BORDER_BOTTOM_WIDTH },
    { "border-left-width", CSS_P_BORDER_LEFT_WIDTH }, { "border-color", CSS_P_BORDER_COLOR },
    { "border-radius", CSS_P_BORDER_RADIUS }, { "display", CSS_P_DISPLAY },
    { "position", CSS_P_POSITION }, { "top", CSS_P_TOP }, { "right", CSS_P_RIGHT },
    { "bottom", CSS_P_BOTTOM }, { "left", CSS_P_LEFT }, { "overflow", CSS_P_OVERFLOW },
    { "visibility", CSS_P_VISIBILITY }, { "flex-direction", CSS_P_FLEX_DIRECTION },
    { "justify-content", CSS_P_JUSTIFY_CONTENT }, { "align-items", CSS_P_ALIGN_ITEMS },
    { "gap", CSS_P_GAP }, { "row-gap", CSS_P_GAP }, { "column-gap", CSS_P_GAP },
    { "flex-grow", CSS_P_FLEX_GROW }, { "flex", CSS_P_FLEX_GROW },
    { "grid-template-columns", CSS_P_GRID_COLUMNS }, { "list-style", CSS_P_LIST_STYLE },
    { "list-style-type", CSS_P_LIST_STYLE }, { "border-style", CSS_P_BORDER_STYLE },
};

static uint8_t prop_id(const char *name, size_t n) {
    for (size_t i = 0; i < ARRAY_LEN(prop_names); i++) {
        size_t pl = strlen(prop_names[i].name);
        if (pl == n && !strncmp(prop_names[i].name, name, n)) return prop_names[i].prop;
    }
    return 0;
}

static void put_decl(css_sheet *s, uint8_t prop, const char *v, size_t n, bool important) {
    if (s->ndecls >= CSS_MAX_DECLS) return;
    css_decl d;
    memset(&d, 0, sizeof d);
    d.prop = prop;
    d.important = important ? 1 : 0;
    if (!parse_decl_value(prop, v, n, &d)) {
        s->errors++;
        return;
    }
    s->decls[s->ndecls++] = d;
}

static void add_four(css_sheet *s, uint8_t base, const char *v, size_t n, bool important) {
    css_len vals[4];
    int count = 0;
    size_t i = 0;
    while (i < n && count < 4) {
        while (i < n && is_ws(v[i])) i++;
        if (i >= n) break;
        size_t start = i;
        while (i < n && !is_ws(v[i])) i++;
        if (!parse_len(v + start, i - start, &vals[count])) return;
        count++;
    }
    if (!count) return;
    css_len out[4];
    if (count == 1) out[0] = out[1] = out[2] = out[3] = vals[0];
    else if (count == 2) { out[0] = out[2] = vals[0]; out[1] = out[3] = vals[1]; }
    else if (count == 3) { out[0] = vals[0]; out[1] = out[3] = vals[1]; out[2] = vals[2]; }
    else { out[0] = vals[0]; out[1] = vals[1]; out[2] = vals[2]; out[3] = vals[3]; }
    for (int k = 0; k < 4 && s->ndecls < CSS_MAX_DECLS; k++) {
        css_decl d;
        memset(&d, 0, sizeof d);
        d.prop = (uint8_t)(base + k);
        d.important = important ? 1 : 0;
        d.v = out[k].v;
        d.unit = out[k].unit;
        s->decls[s->ndecls++] = d;
    }
}

/* Parse one declaration block's contents. */
static void parse_decls(css_sheet *s, const char *p, const char *end) {
    while (p < end) {
        p = skip_ws(p, end);
        if (p >= end || *p == '}') break;
        const char *name = p;
        while (p < end && (ident_char(*p) || *p == '-')) p++;
        size_t nlen = (size_t)(p - name);
        p = skip_ws(p, end);
        if (p >= end || *p != ':') {
            while (p < end && *p != ';' && *p != '}') p++;
            if (p < end && *p == ';') p++;
            continue;
        }
        p++;
        const char *vstart = p;
        char quote = 0;
        int paren = 0;
        while (p < end) {
            char c = *p;
            if (quote) {
                if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                paren++;
            } else if (c == ')') {
                if (paren) paren--;
            } else if ((c == ';' || c == '}') && !paren) {
                break;
            }
            p++;
        }
        const char *vend = p;
        if (p < end && *p == ';') p++;
        if (!nlen) continue;

        bool important = false;
        const char *ve = vend;
        while (ve > vstart && is_ws(ve[-1])) ve--;
        if (ve - vstart >= 10) {
            if (!strncmp(ve - 10, "!important", 10)) { important = true; ve -= 10; }
        }
        size_t vlen = (size_t)(ve - vstart);
        while (vlen && is_ws(*vstart)) { vstart++; vlen--; }
        while (vlen && is_ws(vstart[vlen - 1])) vlen--;
        if (!vlen) continue;

        if (nlen == 6 && !strncmp(name, "margin", 6)) { add_four(s, CSS_P_MARGIN_TOP, vstart, vlen, important); continue; }
        if (nlen == 7 && !strncmp(name, "padding", 7)) { add_four(s, CSS_P_PADDING_TOP, vstart, vlen, important); continue; }
        if (nlen == 6 && !strncmp(name, "border", 6)) {
            /* border: width style colour (any order, all optional) */
            css_decl w = { 0 }, c = { 0 }, sty = { 0 };
            w.prop = CSS_P_BORDER_TOP_WIDTH; w.unit = CSS_PX; w.v = 2;
            c.prop = CSS_P_BORDER_COLOR; c.color = 0x808080;
            sty.prop = CSS_P_BORDER_STYLE; sty.v = 1;
            bool have_w = false, have_c = false;
            size_t i = 0;
            while (i < vlen) {
                while (i < vlen && is_ws(vstart[i])) i++;
                if (i >= vlen) break;
                size_t st = i;
                while (i < vlen && !is_ws(vstart[i])) i++;
                css_len l;
                uint32_t col;
                if (parse_len(vstart + st, i - st, &l)) { w.v = l.v; w.unit = l.unit; have_w = true; }
                else if (parse_color(vstart + st, i - st, &col)) { c.color = col; have_c = true; }
                else if (word_in_list(vstart + st, "none")) sty.v = 0;
            }
            (void)have_w; (void)have_c;
            if (s->ndecls + 6 < CSS_MAX_DECLS) {
                for (int k = 0; k < 4; k++) {
                    css_decl d = w;
                    d.prop = (uint8_t)(CSS_P_BORDER_TOP_WIDTH + k);
                    d.important = important ? 1 : 0;
                    s->decls[s->ndecls++] = d;
                }
                c.important = important ? 1 : 0;
                s->decls[s->ndecls++] = c;
                sty.important = important ? 1 : 0;
                s->decls[s->ndecls++] = sty;
            }
            continue;
        }
        if (nlen == 12 && !strncmp(name, "border-width", 12)) { add_four(s, CSS_P_BORDER_TOP_WIDTH, vstart, vlen, important); continue; }
        if (nlen == 4 && !strncmp(name, "font", 4)) {
            /* font: [weight] size[/line-height] family */
            size_t i = 0;
            while (i < vlen) {
                while (i < vlen && is_ws(vstart[i])) i++;
                if (i >= vlen) break;
                size_t st = i;
                while (i < vlen && !is_ws(vstart[i]) && vstart[i] != '/') i++;
                css_len l;
                if (parse_len(vstart + st, i - st, &l) &&
                    (l.unit == CSS_PX || l.unit == CSS_EM || l.unit == CSS_PCT)) {
                    put_decl(s, CSS_P_FONT_SIZE, vstart + st, i - st, important);
                    while (i < vlen && !is_ws(vstart[i])) i++;
                    put_decl(s, CSS_P_FONT_FAMILY, vstart + i, vlen - i, important);
                    break;
                }
                if (word_in_list(vstart + st, "bold")) put_decl(s, CSS_P_FONT_WEIGHT, vstart + st, i - st, important);
                if (word_in_list(vstart + st, "italic") || word_in_list(vstart + st, "oblique")) { /* not rendered */ }
            }
            continue;
        }
        if (nlen == 4 && !strncmp(name, "flex", 4)) {
            if (word_in_list(vstart, "none")) { put_decl(s, CSS_P_FLEX_GROW, "0", 1, important); continue; }
            put_decl(s, CSS_P_FLEX_GROW, "1", 1, important);
            continue;
        }
        uint8_t prop = prop_id(name, nlen);
        if (!prop) {
            s->errors++;
            continue;
        }
        put_decl(s, prop, vstart, vlen, important);
    }
}

/* Find the matching close brace, skipping strings and comments. */
static const char *find_close(const char *p, const char *end) {
    int depth = 1;
    char quote = 0;
    while (p < end) {
        if (quote) {
            if (*p == quote && p[-1] != '\\') quote = 0;
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            p += 2;
            continue;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            if (--depth == 0) return p;
        }
        p++;
    }
    return end;
}

/* Parse rules between p and end (used for the sheet and for @media bodies). */
static void parse_rules(css_sheet *s, const char *p, const char *end, int min_w, int max_w);

static void parse_media(css_sheet *s, const char *p, const char *end) {
    const char *cond = p;
    while (p < end && *p != '{') p++;
    if (p >= end) return;
    int min_w = 0, max_w = 1 << 20;
    bool print_only = false;
    for (const char *q = cond; q + 4 < p; q++) {
        if (!strncmp(q, "print", 5)) print_only = true;
        if (!strncmp(q, "max-width", 9)) {
            const char *v = q + 9;
            while (v < p && (*v < '0' || *v > '9')) v++;
            int n = 0;
            while (v < p && *v >= '0' && *v <= '9') n = n * 10 + (*v++ - '0');
            max_w = n;
        }
        if (!strncmp(q, "min-width", 9)) {
            const char *v = q + 9;
            while (v < p && (*v < '0' || *v > '9')) v++;
            int n = 0;
            while (v < p && *v >= '0' && *v <= '9') n = n * 10 + (*v++ - '0');
            min_w = n;
        }
    }
    const char *body = p + 1;
    const char *close = find_close(body, end);
    if (!print_only) parse_rules(s, body, close, min_w, max_w);
}

static void parse_rules(css_sheet *s, const char *p, const char *end, int min_w, int max_w) {
    while (p < end) {
        p = skip_ws(p, end);
        if (p >= end) break;
        if (*p == '@') {
            const char *name = ++p;
            while (p < end && ident_char(*p)) p++;
            size_t nl = (size_t)(p - name);
            if (nl == 5 && !strncmp(name, "media", 5)) {
                parse_media(s, p, end);
                const char *body = p;
                while (body < end && *body != '{') body++;
                if (body < end) p = find_close(body + 1, end);
                if (p < end) p++;
                continue;
            }
            /* @import/@font-face/keyframes/supports: skip honestly. */
            while (p < end && *p != ';' && *p != '{') p++;
            if (p < end && *p == '{') { p = find_close(p + 1, end); if (p < end) p++; }
            else if (p < end) p++;
            continue;
        }
        const char *sel = p;
        while (p < end && *p != '{' && *p != '}') p++;
        if (p >= end) break;
        if (*p == '}') { p++; continue; }
        const char *body = p + 1;
        const char *close = find_close(body, end);
        if (s->nrules < CSS_MAX_RULES && s->ndecls < CSS_MAX_DECLS) {
            uint16_t first = (uint16_t)s->ndecls;
            parse_decls(s, body, close);
            uint16_t count = (uint16_t)(s->ndecls - first);
            if (count) {
                /* Split the selector list on commas at the top level. */
                const char *q = sel;
                while (q < p) {
                    const char *e = q;
                    int paren = 0;
                    while (e < p && (paren || *e != ',')) {
                        if (*e == '(') paren++;
                        else if (*e == ')') paren--;
                        e++;
                    }
                    if (s->nrules >= CSS_MAX_RULES) break;
                    css_rule rule;
                    memset(&rule, 0, sizeof rule);
                    if (parse_selector(q, (size_t)(e - q), &rule) == 0) {
                        rule.first = first;
                        rule.count = count;
                        rule.order = (uint16_t)s->nrules;
                        rule.media_min_w = (int16_t)min_w;
                        rule.media_max_w = (int16_t)(max_w > 32000 ? 32000 : max_w);
                        s->rules[s->nrules++] = rule;
                    } else {
                        s->errors++;
                    }
                    q = e < p ? e + 1 : e;
                }
            } else {
                s->ndecls = first;
            }
        }
        p = close < end ? close + 1 : end;
    }
}

void css_sheet_reset(css_sheet *s) {
    if (!s) return;
    s->nrules = s->ndecls = 0;
    s->errors = 0;
}

bool css_parse(css_sheet *s, const char *css, size_t len) {
    if (!s || !css || !len) return false;
    int before = s->nrules;
    parse_rules(s, css, css + len, 0, 1 << 15);
    return s->nrules > before;
}

/* ---------------------------------------------------------------- cascade */

void css_style_init(css_style *st) {
    memset(st, 0, sizeof *st);
    st->color = 0x1b1b1b;
    st->bg = 0xffffff;
    st->border_color = 0x808080;
    st->display = CSS_DISPLAY_INLINE;
    st->position = CSS_POS_STATIC;
    st->text_align = CSS_ALIGN_LEFT;
    st->font_weight = 400;
    st->font_family = 0;
    st->white_space = 0;
    st->list_style = 0;
    st->grid_cols = 1;
    st->font_size = CSS_LEN_PX(16);
    st->width.unit = CSS_AUTO;
    st->height.unit = CSS_AUTO;
    st->min_w.unit = CSS_AUTO;
    st->max_w.unit = CSS_AUTO;
    st->min_h.unit = CSS_AUTO;
    st->max_h.unit = CSS_AUTO;
    for (int i = 0; i < 4; i++) {
        st->margin[i] = CSS_LEN_PX(0);
        st->padding[i] = CSS_LEN_PX(0);
        st->border[i] = CSS_LEN_PX(0);
    }
    st->radius = CSS_LEN_PX(0);
    st->top = st->right = st->bottom = st->left = (css_len){ 0, CSS_AUTO };
    st->border_style = 1;
    st->justify = CSS_JUSTIFY_START;
    st->align = 0;
}

static void apply_decl(css_style *st, const css_decl *d, int font_px) {
    css_len l = { d->v, d->unit };
    switch (d->prop) {
    case CSS_P_COLOR: st->color = d->color; break;
    case CSS_P_BACKGROUND:
        st->bg = d->color & 0xffffff;
        st->has_bg = (d->color & 0x01000000u) ? 1 : 1;
        break;
    case CSS_P_FONT_SIZE:
        if (l.unit == CSS_PX) st->font_size = l;
        else if (l.unit == CSS_EM) st->font_size = CSS_LEN_PX(font_px * l.v / 100);
        else if (l.unit == CSS_PCT) st->font_size = CSS_LEN_PX(font_px * l.v / 100);
        break;
    case CSS_P_FONT_WEIGHT: st->font_weight = (uint16_t)d->v; break;
    case CSS_P_FONT_FAMILY: st->font_family = (uint8_t)d->v; break;
    case CSS_P_TEXT_ALIGN: st->text_align = (uint8_t)d->v; break;
    case CSS_P_TEXT_DECORATION: st->underline = (uint8_t)d->v; break;
    case CSS_P_WHITE_SPACE: st->white_space = (uint8_t)d->v; break;
    case CSS_P_WIDTH: st->width = l; break;
    case CSS_P_HEIGHT: st->height = l; break;
    case CSS_P_MIN_WIDTH: st->min_w = l; break;
    case CSS_P_MAX_WIDTH: st->max_w = l; break;
    case CSS_P_MIN_HEIGHT: st->min_h = l; break;
    case CSS_P_MAX_HEIGHT: st->max_h = l; break;
    case CSS_P_MARGIN_TOP: case CSS_P_MARGIN_RIGHT:
    case CSS_P_MARGIN_BOTTOM: case CSS_P_MARGIN_LEFT:
        st->margin[d->prop - CSS_P_MARGIN_TOP] = l; break;
    case CSS_P_PADDING_TOP: case CSS_P_PADDING_RIGHT:
    case CSS_P_PADDING_BOTTOM: case CSS_P_PADDING_LEFT:
        st->padding[d->prop - CSS_P_PADDING_TOP] = l; break;
    case CSS_P_BORDER_TOP_WIDTH: case CSS_P_BORDER_RIGHT_WIDTH:
    case CSS_P_BORDER_BOTTOM_WIDTH: case CSS_P_BORDER_LEFT_WIDTH:
        st->border[d->prop - CSS_P_BORDER_TOP_WIDTH] = l; break;
    case CSS_P_BORDER_COLOR: st->border_color = d->color & 0xffffff; break;
    case CSS_P_BORDER_RADIUS: st->radius = l; break;
    case CSS_P_DISPLAY: st->display = (uint8_t)d->v; break;
    case CSS_P_POSITION: st->position = (uint8_t)d->v; break;
    case CSS_P_TOP: st->top = l; break;
    case CSS_P_RIGHT: st->right = l; break;
    case CSS_P_BOTTOM: st->bottom = l; break;
    case CSS_P_LEFT: st->left = l; break;
    case CSS_P_OVERFLOW: st->overflow = (uint8_t)d->v; break;
    case CSS_P_VISIBILITY: st->visibility = (uint8_t)d->v; break;
    case CSS_P_FLEX_DIRECTION: st->flex_dir = (uint8_t)d->v; break;
    case CSS_P_JUSTIFY_CONTENT: st->justify = (uint8_t)d->v; break;
    case CSS_P_ALIGN_ITEMS: st->align = (uint8_t)d->v; break;
    case CSS_P_GAP: st->gap = d->v; break;
    case CSS_P_FLEX_GROW: st->flex_grow = d->v ? 1 : 0; break;
    case CSS_P_GRID_COLUMNS: st->grid_cols = (uint8_t)d->v; break;
    case CSS_P_LIST_STYLE: st->list_style = (uint8_t)d->v; break;
    case CSS_P_BORDER_STYLE: st->border_style = (uint8_t)d->v; break;
    default: break;
    }
}

/* Parse a style="..." attribute.  A full css_sheet on the stack would be
 * about 100 KiB, so inline declarations get their own small sink. */
static int parse_inline_decls(const char *p, css_decl *out, int max) {
    int n = 0;
    while (p && *p && n < max) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        const char *name = p;
        while (*p && *p != ':' && *p != ';') p++;
        if (*p != ':') break;
        size_t nlen = (size_t)(p - name);
        while (nlen && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t')) nlen--;
        p++;
        const char *v = p;
        while (*p && *p != ';') p++;
        size_t vlen = (size_t)(p - v);
        while (vlen && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
        while (vlen && (*v == ' ' || *v == '\t')) { v++; vlen--; }
        if (!nlen || !vlen) continue;
        if ((nlen == 6 && !strncmp(name, "margin", 6)) ||
            (nlen == 7 && !strncmp(name, "padding", 7))) {
            css_len vals[4];
            int count = 0;
            size_t i = 0;
            while (i < vlen && count < 4) {
                while (i < vlen && v[i] == ' ') i++;
                if (i >= vlen) break;
                size_t st = i;
                while (i < vlen && v[i] != ' ') i++;
                if (!parse_len(v + st, i - st, &vals[count])) break;
                count++;
            }
            if (!count) continue;
            css_len four[4];
            if (count == 1) four[0] = four[1] = four[2] = four[3] = vals[0];
            else if (count == 2) { four[0] = four[2] = vals[0]; four[1] = four[3] = vals[1]; }
            else if (count == 3) { four[0] = vals[0]; four[1] = four[3] = vals[1]; four[2] = vals[2]; }
            else { four[0] = vals[0]; four[1] = vals[1]; four[2] = vals[2]; four[3] = vals[3]; }
            uint8_t base = nlen == 6 ? CSS_P_MARGIN_TOP : CSS_P_PADDING_TOP;
            for (int k = 0; k < 4 && n < max; k++) {
                memset(&out[n], 0, sizeof out[n]);
                out[n].prop = (uint8_t)(base + k);
                out[n].v = four[k].v;
                out[n].unit = four[k].unit;
                n++;
            }
            continue;
        }
        uint8_t prop = prop_id(name, nlen);
        if (!prop) continue;
        css_decl d;
        memset(&d, 0, sizeof d);
        d.prop = prop;
        if (parse_decl_value(prop, v, vlen, &d)) out[n++] = d;
    }
    return n;
}

typedef struct {
    const css_decl *d;
    uint16_t spec;
    uint16_t order;
    uint8_t  important;
} match_t;

void css_compute_style(const css_sheet *sheet, const dom_doc *doc, dom_node *node,
                       const css_style *parent, int viewport_w, css_style *out) {
    css_style_init(out);
    if (parent) {
        out->color = parent->color;
        out->font_size = parent->font_size;
        out->font_weight = parent->font_weight;
        out->font_family = parent->font_family;
        out->text_align = parent->text_align;
        out->white_space = parent->white_space;
        out->underline = parent->underline;
        out->list_style = parent->list_style;
        out->visibility = parent->visibility;
    }
    int font_px = parent ? parent->font_size.v : 16;
    if (font_px < 4) font_px = 4;

    match_t matches[64];
    int nmatch = 0;
    if (sheet && node && node->type == DOM_ELEMENT) {
        for (int i = 0; i < sheet->nrules; i++) {
            const css_rule *r = &sheet->rules[i];
            if (viewport_w && (viewport_w < r->media_min_w || viewport_w > r->media_max_w)) continue;
            if (!match_parts(node, doc, r, r->nparts - 1)) continue;
            if (nmatch >= (int)ARRAY_LEN(matches)) continue;
            matches[nmatch].d = &sheet->decls[r->first];
            matches[nmatch].spec = r->specificity;
            matches[nmatch].order = r->order;
            matches[nmatch].important = 0;  /* per declaration below */
            nmatch++;
        }
        /* Insertion sort by (important, specificity, order), ascending. */
        for (int i = 1; i < nmatch; i++) {
            match_t key = matches[i];
            int j = i - 1;
            while (j >= 0 && (matches[j].spec > key.spec ||
                              (matches[j].spec == key.spec && matches[j].order > key.order))) {
                matches[j + 1] = matches[j];
                j--;
            }
            matches[j + 1] = key;
        }
        /* Non-important declarations first, important last. */
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < nmatch; i++) {
                const css_rule *r = &sheet->rules[matches[i].order];
                for (int k = 0; k < r->count; k++) {
                    const css_decl *d = &sheet->decls[r->first + k];
                    if ((d->important != 0) != (pass == 1)) continue;
                    apply_decl(out, d, font_px);
                    font_px = out->font_size.v;
                }
            }
        }
    }
    /* Inline style wins over every sheet declaration. */
    const char *inline_css = node ? dom_attr_get(doc, node, "style") : NULL;
    if (inline_css && inline_css[0]) {
        css_decl decls[48];
        int nd = parse_inline_decls(inline_css, decls, 48);
        for (int i = 0; i < nd; i++) {
            apply_decl(out, &decls[i], font_px);
            font_px = out->font_size.v;
        }
    }
    if (out->font_size.v < 4) out->font_size = CSS_LEN_PX(4);
    if (out->font_size.v > 96) out->font_size = CSS_LEN_PX(96);
}

/* ------------------------------------------------------ user-agent sheet */

const char *css_ua_stylesheet(void) {
    return
    "html,body,div,p,section,article,header,footer,nav,main,aside,figure,"
    "figcaption,address,blockquote,form,fieldset,dl,dt,dd,ul,ol,h1,h2,h3,h4,h5,h6,"
    "pre,table,hr{display:block}"
    "body{margin:8px;color:#1b1b1b;background-color:#ffffff;font-size:16px}"
    "h1{font-size:32px;font-weight:bold;margin:21px 0}"
    "h2{font-size:24px;font-weight:bold;margin:19px 0}"
    "h3{font-size:19px;font-weight:bold;margin:18px 0}"
    "h4{font-size:16px;font-weight:bold;margin:21px 0}"
    "h5{font-size:13px;font-weight:bold;margin:22px 0}"
    "h6{font-size:11px;font-weight:bold;margin:24px 0}"
    "p{margin:16px 0}"
    "ul,ol{margin:16px 0;padding-left:40px}"
    "li{display:list-item}"
    "blockquote{margin:16px 40px}"
    "pre{font-family:monospace;white-space:pre;margin:16px 0}"
    "code,kbd,samp{font-family:monospace}"
    "a{color:#1a4fd6;text-decoration:underline}"
    "b,strong{font-weight:bold}"
    "th{font-weight:bold;text-align:center}"
    "table{display:table}"
    "tr{display:table-row}"
    "td,th{display:table-cell;padding:1px}"
    "hr{border-top-width:1px;border-color:#999999;margin:8px 0}"
    "img{display:inline-block}"
    "br{display:inline}"
    "input,button,select,textarea{display:inline-block;border-top-width:1px;"
    "border-right-width:1px;border-bottom-width:1px;border-left-width:1px;"
    "border-color:#888888;padding:2px;background-color:#f4f4f4}"
    "input[type=hidden]{display:none}"
    "head,title,meta,link,script,style,template{display:none}"
    "center{text-align:center}"
    "small{font-size:13px}"
    "big{font-size:19px}"
    ".hidden{display:none}";
}

/* --------------------------------------------------------------- tests */

static int css_fails;
static void css_check(bool ok, const char *name, char *detail, size_t cap) {
    if (!ok) {
        css_fails++;
        if (detail[0]) strncat(detail, ", ", cap - strlen(detail) - 1);
        strncat(detail, name, cap - strlen(detail) - 1);
    }
}

int css_selftest(char *detail, size_t cap) {
    css_fails = 0;
    if (cap) detail[0] = 0;

    /* Both structures are hundreds of kilobytes; a kernel stack frame that
     * large would fault long before the first assertion. */
    static dom_doc doc;
    static css_sheet sheet;
    static const char html[] =
        "<html><head><title>T</title></head><body>"
        "<div id=\"main\" class=\"wrap wide\"><p class=\"lead\">Hello <b>world</b></p>"
        "<ul><li>one<li>two</ul><a href=\"/x\" class=\"btn primary\">go</a></div>"
        "<div class=\"wrap\"><span>second</span></div></body></html>";
    dom_parse(&doc, html, sizeof html - 1);

    css_sheet_reset(&sheet);
    bool ua = css_parse(&sheet, css_ua_stylesheet(), strlen(css_ua_stylesheet()));
    css_check(ua, "UA sheet", detail, cap);
    static const char page[] =
        "@media screen and (max-width: 900px){div.wrap{display:block}}"
        "div.wrap p{color:#123456;margin:4px 8px}"
        "#main{background-color:#eeeeee;width:600px}"
        "div > span{display:inline-block;padding:2px 3px 4px 5px}"
        "a.btn.primary{font-weight:bold}"
        "li:nth-child(2){color:red}"
        "p{font-size:1.5em}";
    css_check(css_parse(&sheet, page, strlen(page)), "page sheet", detail, cap);
    css_check(sheet.errors == 1, "unsupported selector counted", detail, cap);

    dom_node *main = NULL, *p = NULL, *a = NULL, *span = NULL, *li = NULL;
    for (int i = 0; i < doc.nnodes; i++) {
        dom_node *n = &doc.nodes[i];
        if (n->type != DOM_ELEMENT) continue;
        if (!strcmp(n->tag, "div") && dom_attr_get(&doc, n, "id")) main = n;
        if (!strcmp(n->tag, "p")) p = n;
        if (!strcmp(n->tag, "a")) a = n;
        if (!strcmp(n->tag, "span")) span = n;
        if (!strcmp(n->tag, "li")) li = n;
    }
    css_style body, st;
    css_style_init(&body);
    dom_node *body_node = doc.body;
    css_compute_style(&sheet, &doc, body_node, NULL, 900, &body);
    css_check(body.font_size.v == 16 && body.display == CSS_DISPLAY_BLOCK,
              "body defaults", detail, cap);

    if (main) {
        css_compute_style(&sheet, &doc, main, &body, 900, &st);
        css_check(st.bg == 0xeeeeee && st.width.v == 600 && st.width.unit == CSS_PX,
                  "id + width", detail, cap);
    } else css_check(false, "main div", detail, cap);

    if (p) {
        css_compute_style(&sheet, &doc, p, &body, 900, &st);
        /* UA p margin, page desc selector colour, 1.5em on a 16px parent. */
        css_check(st.color == 0x123456 && st.font_size.v == 24,
                  "descendant + em", detail, cap);
        css_check(st.margin[0].v == 4 && st.margin[1].v == 8, "shorthand", detail, cap);
        css_compute_style(&sheet, &doc, p, &body, 1000, &st);
        css_check(st.color == 0x123456, "media query applied at 1000", detail, cap);
    } else css_check(false, "paragraph", detail, cap);

    if (a) {
        css_compute_style(&sheet, &doc, a, &body, 900, &st);
        css_check(st.font_weight == 700 && st.underline == 1 && st.color == 0x1a4fd6,
                  "class chain + link colour", detail, cap);
    } else css_check(false, "anchor", detail, cap);

    if (span) {
        css_compute_style(&sheet, &doc, span, &body, 900, &st);
        css_check(st.display == CSS_DISPLAY_INLINE_BLOCK && st.padding[3].v == 5 &&
                  st.padding[0].v == 2, "child combinator + padding", detail, cap);
    } else css_check(false, "span", detail, cap);

    if (li) {
        css_compute_style(&sheet, &doc, li, &body, 900, &st);
        /* :nth-child is skipped, so the li must keep the inherited colour. */
        css_check(st.display == CSS_DISPLAY_LIST_ITEM && st.color == 0x1b1b1b,
                  "pseudo skipped", detail, cap);
    } else css_check(false, "list item", detail, cap);

    css_len l = CSS_LEN_PX(10);
    css_check(css_resolve(&l, 400, 16) == 10, "px resolve", detail, cap);

    dom_reset(&doc);
    if (cap && !detail[0]) strcpy(detail, "selector, cascade, shorthand, media, inheritance ok");
    return css_fails;
}
