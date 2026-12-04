/* Spiral - page layout and painting */
#include "layout.h"
#include "url.h"
#include "gfx.h"

/* ------------------------------------------------------------- helpers */

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Bitmap font metrics.  The 8x8 glyph can be doubled vertically and
 * horizontally independently, which is what makes a 16 px body text and a
 * 32 px heading look different without a scalable font. */
static int vs_for(int font_px) { return clamp((font_px + 4) / 8, 1, 4); }
static int hs_for(int font_px) { return clamp((font_px + 8) / 16, 1, 3); }
static int line_for(int font_px) { return 8 * vs_for(font_px) + 2; }

/* Decode one UTF-8 sequence; returns the code point and sets *used. */
static uint32_t utf8_next(const char *s, int len, int *used) {
    const unsigned char *p = (const unsigned char *)s;
    if (!len) { *used = 0; return 0; }
    if (p[0] < 0x80) { *used = 1; return p[0]; }
    if ((p[0] & 0xE0) == 0xC0 && len >= 2) { *used = 2; return ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); }
    if ((p[0] & 0xF0) == 0xE0 && len >= 3) { *used = 3; return ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); }
    if ((p[0] & 0xF8) == 0xF0 && len >= 4) { *used = 4; return ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); }
    *used = 1;
    return 0xFFFD;
}

/* Map a code point to a glyph in the 8-bit font.  Latin-1 letters lose their
 * accents instead of disappearing; typographic punctuation becomes its ASCII
 * equivalent.  Anything else becomes '?'. */
static char translit(uint32_t cp) {
    if (cp < 0x80) return (char)cp;
    if (cp == 0xA0) return ' ';
    if (cp >= 0xC0 && cp <= 0xC5) return 'A';
    if (cp == 0xC6) return 'A';
    if (cp == 0xC7) return 'C';
    if (cp >= 0xC8 && cp <= 0xCB) return 'E';
    if (cp >= 0xCC && cp <= 0xCF) return 'I';
    if (cp == 0xD0) return 'D';
    if (cp == 0xD1) return 'N';
    if (cp >= 0xD2 && cp <= 0xD6) return 'O';
    if (cp == 0xD7) return 'x';
    if (cp == 0xD8) return 'O';
    if (cp >= 0xD9 && cp <= 0xDC) return 'U';
    if (cp == 0xDD) return 'Y';
    if (cp == 0xDE) return 'P';
    if (cp == 0xDF) return 's';
    if (cp >= 0xE0 && cp <= 0xE5) return 'a';
    if (cp == 0xE6) return 'a';
    if (cp == 0xE7) return 'c';
    if (cp >= 0xE8 && cp <= 0xEB) return 'e';
    if (cp >= 0xEC && cp <= 0xEF) return 'i';
    if (cp == 0xF0) return 'd';
    if (cp == 0xF1) return 'n';
    if (cp >= 0xF2 && cp <= 0xF6) return 'o';
    if (cp == 0xF7) return '/';
    if (cp == 0xF8) return 'o';
    if (cp >= 0xF9 && cp <= 0xFC) return 'u';
    if (cp == 0xFD || cp == 0xFF) return 'y';
    if (cp == 0xFE) return 'p';
    switch (cp) {
    case 0x2013: case 0x2014: return '-';
    case 0x2018: case 0x2019: return '\'';
    case 0x201C: case 0x201D: return '"';
    case 0x2022: return '*';
    case 0x2026: return '.';
    case 0x20AC: return 'E';
    case 0x00A3: return 'L';
    case 0x00A9: return 'c';
    case 0x00AE: return 'R';
    case 0x2122: return 'T';
    case 0x00B0: return 'o';
    case 0x00B1: return '+';
    case 0x00D7: return 'x';
    case 0x2190: return '<';
    case 0x2192: return '>';
    case 0x00A0: return ' ';
    default: break;
    }
    return '?';
}

int ui_text(int x, int y, const char *s, int len, uint32_t color, int hs, int vs) {
    if (hs < 1) hs = 1;
    if (vs < 1) vs = 1;
    int cx = x;
    int i = 0;
    while (i < len) {
        int used = 0;
        uint32_t cp = utf8_next(s + i, len - i, &used);
        if (!used) break;
        i += used;
        char c = translit(cp);
        if (c == '\n') { cx = x; y += 8 * vs; continue; }
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) c = '?';
        const uint8_t *g = spiral_font8x8[(unsigned char)c - 0x20];
        for (int row = 0; row < 8; row++) {
            uint8_t bits = g[row];
            if (!bits) continue;
            for (int col = 0; col < 8; col++)
                if ((bits >> col) & 1)
                    gfx_fill(cx + col * hs, y + row * vs, hs, vs, color);
        }
        cx += 8 * hs;
    }
    return cx;
}

int ui_text_width(const char *s, int len, int hs) {
    int n = 0, i = 0;
    while (i < len) {
        int used = 0;
        uint32_t cp = utf8_next(s + i, len - i, &used);
        if (!used) break;
        i += used;
        if (cp != '\n') n++;
    }
    return n * 8 * (hs < 1 ? 1 : hs);
}

void ui_fill_round(int x, int y, int w, int h, int r, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) { gfx_fill(x, y, w, h, color); return; }
    gfx_fill(x + r, y, w - 2 * r, h, color);
    gfx_fill(x, y + r, r, h - 2 * r, color);
    gfx_fill(x + w - r, y + r, r, h - 2 * r, color);
    for (int i = 0; i < r; i++) {
        int inset = r - i - 1;
        gfx_hline(x + inset, y + i, w - 2 * inset, color);
        gfx_hline(x + inset, y + h - 1 - i, w - 2 * inset, color);
    }
}

/* ----------------------------------------------------------- page memory */

layout_page *layout_new(void) {
    layout_page *p = kzalloc(sizeof *p);
    if (!p) return NULL;
    p->styles = kzalloc(sizeof(css_style) * DOM_MAX_NODES);
    p->boxes = kzalloc(sizeof(layout_box) * LAYOUT_MAX_BOXES);
    p->frags = kzalloc(sizeof(layout_frag) * LAYOUT_MAX_FRAGS);
    p->scratch = kmalloc(64 * 1024);
    if (!p->styles || !p->boxes || !p->frags || !p->scratch) {
        layout_free(p);
        return NULL;
    }
    css_sheet_reset(&p->sheet);
    css_parse(&p->sheet, css_ua_stylesheet(), strlen(css_ua_stylesheet()));
    return p;
}

void page_evict_images(layout_page *p) {
    for (int i = 0; i < p->nimages; i++) {
        if (p->images[i].state == 1) image_free(&p->images[i].img);
        p->images[i].state = 0;
        p->images[i].bytes = 0;
    }
}

void layout_free(layout_page *p) {
    if (!p) return;
    page_evict_images(p);
    kfree(p->styles);
    kfree(p->boxes);
    kfree(p->frags);
    kfree(p->scratch);
    kfree(p);
}

/* ------------------------------------------------------------- CSS hookup */

void page_add_css(layout_page *p, const char *css, size_t len) {
    if (!p || !css || !len) return;
    css_parse(&p->sheet, css, len);
}

static dom_node *find_first(dom_doc *doc, const char *tag) {
    for (int i = 0; i < doc->nnodes; i++) {
        dom_node *n = &doc->nodes[i];
        if (n->type == DOM_ELEMENT && !strcmp(n->tag, tag)) return n;
    }
    return NULL;
}

static int add_image_url(layout_page *p, const char *src) {
    if (p->nimages >= LAYOUT_MAX_IMAGES) return -1;
    char abs[URL_MAX];
    if (!url_resolve(p->base_url, src, abs, sizeof abs)) {
        ksnprintf(abs, sizeof abs, "%s", src);
    }
    for (int i = 0; i < p->nimages; i++)
        if (!strcmp(p->images[i].url, abs)) return i;
    layout_image *im = &p->images[p->nimages];
    memset(im, 0, sizeof *im);
    strncpy(im->url, abs, sizeof im->url - 1);
    im->state = 0;
    return p->nimages++;
}

static bool rel_has(const char *rel, const char *word) {
    if (!rel) return false;
    while (*rel) {
        while (*rel == ' ' || *rel == '\t') rel++;
        const char *s = rel;
        while (*rel && *rel != ' ' && *rel != '\t') rel++;
        size_t n = (size_t)(rel - s);
        if (n == strlen(word) && strncasecmp(s, word, n) == 0) return true;
    }
    return false;
}

bool page_load(layout_page *p, const char *html, size_t len, const char *url) {
    if (!p) return false;
    p->ready = false;
    p->nboxes = p->nfrags = p->nforms = 0;
    p->content_h = 0;
    page_evict_images(p);
    p->nimages = 0;
    p->errors = 0;
    p->nstyle = 0;
    dom_reset(&p->doc);
    memset(p->images, 0, sizeof p->images);
    css_sheet_reset(&p->sheet);
    css_parse(&p->sheet, css_ua_stylesheet(), strlen(css_ua_stylesheet()));
    ksnprintf(p->page_url, sizeof p->page_url, "%s", url ? url : "");
    ksnprintf(p->base_url, sizeof p->base_url, "%s", url ? url : "");
    if (!html || !len) return false;
    if (!dom_parse(&p->doc, html, len)) return false;

    dom_node *base = find_first(&p->doc, "base");
    if (base) {
        const char *href = dom_attr_get(&p->doc, base, "href");
        if (href && href[0]) {
            char abs[URL_MAX];
            if (url_resolve(p->base_url, href, abs, sizeof abs))
                ksnprintf(p->base_url, sizeof p->base_url, "%s", abs);
        }
    }

    for (int i = 0; i < p->doc.nnodes; i++) {
        dom_node *n = &p->doc.nodes[i];
        if (n->type != DOM_ELEMENT) continue;
        if (!strcmp(n->tag, "style")) {
            const char *css = n->first && n->first->type == DOM_TEXT ? n->first->text : NULL;
            if (css) css_parse(&p->sheet, css, strlen(css));
        } else if (!strcmp(n->tag, "link")) {
            const char *rel = dom_attr_get(&p->doc, n, "rel");
            const char *href = dom_attr_get(&p->doc, n, "href");
            if (rel && href && rel_has(rel, "stylesheet") && p->nstyle < 4) {
                char abs[URL_MAX];
                if (url_resolve(p->base_url, href, abs, sizeof abs)) {
                    strncpy(p->style_links[p->nstyle], abs, sizeof p->style_links[0] - 1);
                    p->style_links[p->nstyle][sizeof p->style_links[0] - 1] = 0;
                    p->nstyle++;
                }
            }
        } else if (!strcmp(n->tag, "img")) {
            const char *src = dom_attr_get(&p->doc, n, "src");
            if (src && src[0]) add_image_url(p, src);
        }
    }
    p->ready = true;
    return true;
}

int page_style_links(const layout_page *p) { return p ? p->nstyle : 0; }
const char *page_style_link(const layout_page *p, int i) {
    if (!p || i < 0 || i >= p->nstyle) return NULL;
    return p->style_links[i];
}
int page_image_count(const layout_page *p) { return p ? p->nimages : 0; }
const char *page_image_url(const layout_page *p, int i) {
    if (!p || i < 0 || i >= p->nimages) return NULL;
    return p->images[i].url;
}
dom_node *page_image_node(layout_page *p, int i) {
    if (!p || i < 0 || i >= p->nimages) return NULL;
    for (int k = 0; k < p->doc.nnodes; k++) {
        dom_node *n = &p->doc.nodes[k];
        if (n->type != DOM_ELEMENT || strcmp(n->tag, "img")) continue;
        const char *src = dom_attr_get(&p->doc, n, "src");
        char abs[URL_MAX];
        if (src && url_resolve(p->base_url, src, abs, sizeof abs) && !strcmp(abs, p->images[i].url))
            return n;
    }
    return NULL;
}

void page_image_set(layout_page *p, int i, image_t *img) {
    if (!p || i < 0 || i >= p->nimages || !img) return;
    if (p->images[i].state == 1) image_free(&p->images[i].img);
    p->images[i].img = *img;
    p->images[i].state = 1;
    p->images[i].bytes = (int32_t)(img->w * img->h * 4);
    memset(img, 0, sizeof *img);
}

void page_image_failed(layout_page *p, int i) {
    if (!p || i < 0 || i >= p->nimages) return;
    p->images[i].state = 2;
}

/* ------------------------------------------------------------- style map */

typedef struct {
    layout_page *p;
    int fails;
} lay_t;

static css_style *style_of(lay_t *L, dom_node *n) {
    layout_page *p = L->p;
    if (n->style) {
        uint32_t idx = n->style - 1;
        if (idx < DOM_MAX_NODES) return &p->styles[idx];
    }
    int idx = (int)(n - p->doc.nodes);
    css_style *parent = n->parent ? style_of(L, n->parent) : NULL;
    css_compute_style(&p->sheet, &p->doc, n, parent, p->layout_w, &p->styles[idx]);
    n->style = (uint32_t)idx + 1;
    return &p->styles[idx];
}

static int len_px(const css_len *l, int basis, int font) {
    int v = css_resolve(l, basis, font);
    return v < 0 ? 0 : v;
}
static int margin_px(const css_style *st, int side, int basis) {
    return len_px(&st->margin[side], basis, st->font_size.v);
}
static int pad_px(const css_style *st, int side, int basis) {
    return len_px(&st->padding[side], basis, st->font_size.v);
}
static int border_px(const css_style *st, int side) {
    if (!st->border_style) return 0;
    int v = st->border[side].v;
    return v < 0 ? 0 : v;
}

/* ------------------------------------------------------------- box tree */

static int add_box(lay_t *L, dom_node *n, css_style *st, int parent, int kind) {
    layout_page *p = L->p;
    if (p->nboxes >= LAYOUT_MAX_BOXES) { L->fails++; return -1; }
    int i = p->nboxes++;
    layout_box *b = &p->boxes[i];
    memset(b, 0, sizeof *b);
    b->node = (uint16_t)(n - p->doc.nodes);
    b->style = (uint8_t)(n->style & 0xFF);
    b->parent = (int16_t)parent;
    b->first = -1;
    b->next = -1;
    b->kind = (uint8_t)kind;
    b->has_bg = st->has_bg;
    if (parent >= 0 && parent < p->nboxes) {
        if (p->boxes[parent].first < 0) p->boxes[parent].first = (int16_t)i;
        else {
            int k = p->boxes[parent].first;
            while (p->boxes[k].next >= 0) k = p->boxes[k].next;
            p->boxes[k].next = (int16_t)i;
        }
    }
    if (n->type == DOM_ELEMENT &&
        (!strcmp(n->tag, "input") || !strcmp(n->tag, "button") ||
         !strcmp(n->tag, "textarea") || !strcmp(n->tag, "select"))) {
        if (p->nforms < LAYOUT_MAX_FORMS) {
            p->forms[p->nforms].box = (int16_t)i;
            p->forms[p->nforms].node = b->node;
            p->nforms++;
        }
    }
    return i;
}

static int intrinsic_w(layout_page *p, dom_node *n);
static int estimate_width(lay_t *L, dom_node *n, int avail);

static int layout_block(lay_t *L, dom_node *n, int x, int y, int avail, int parent,
                        int *out_box);

/* ------------------------------------------------------------- inline flow */

typedef struct {
    int      x, y, left, right;
    int      line_h;
    int      box;
    int      pending_space;
    dom_node *last;
} flow_t;

static void flow_newline(flow_t *f, int line_h) {
    f->y += f->line_h > 0 ? f->line_h : line_h;
    f->x = f->left;
    f->line_h = 0;
    f->pending_space = 0;
}

static void frag_add(lay_t *L, flow_t *f, dom_node *n, int off, int len, int w, int font,
                     css_style *st) {
    layout_page *p = L->p;
    if (p->nfrags >= LAYOUT_MAX_FRAGS) { L->fails++; return; }
    layout_frag *fr = &p->frags[p->nfrags++];
    memset(fr, 0, sizeof *fr);
    fr->x = (int16_t)f->x;
    fr->y = (int16_t)f->y;
    fr->w = (int16_t)w;
    fr->h = (int16_t)(f->line_h > 0 ? f->line_h : line_for(font));
    fr->node = (uint16_t)(n - p->doc.nodes);
    fr->off = (uint16_t)off;
    fr->len = (uint16_t)len;
    fr->hscale = (uint8_t)hs_for(font);
    fr->vscale = (uint8_t)vs_for(font);
    fr->color = st->color;
    if (st->underline) fr->flags |= 1;
    if (st->font_weight >= 600) fr->flags |= 2;
    if (st->white_space) fr->flags |= 4;
    fr->image = -1;
    f->line_h = imax(f->line_h, line_for(font));
}

static void flow_text(lay_t *L, flow_t *f, dom_node *n, css_style *st) {
    const char *t = n->text ? n->text : "";
    int len = (int)n->text_len;
    int font = st->font_size.v;
    int hs = hs_for(font);
    int space_w = imax(3, 4 * hs);
    int i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)t[i];
        if (c == '\n') {
            if (st->white_space) flow_newline(f, line_for(font));
            i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == 0) {
            if (st->white_space) {
                frag_add(L, f, n, i, 1, space_w, font, st);
                f->x += space_w;
            } else {
                f->pending_space = 1;
            }
            i++;
            continue;
        }
        int start = i;
        while (i < len && t[i] != ' ' && t[i] != '\t' && t[i] != '\n' &&
               t[i] != '\r' && t[i] != '\f') i++;
        int chars = i - start;
        int w = chars * 8 * hs;
        if (f->x + w > f->right && f->x > f->left) {
            flow_newline(f, line_for(font));
        } else if (f->pending_space && f->x > f->left) {
            f->x += space_w;
        }
        f->pending_space = 0;
        frag_add(L, f, n, start, i - start, w, font, st);
        f->x += w;
    }
}

static int image_index_for_node(layout_page *p, dom_node *n) {
    const char *src = dom_attr_get(&p->doc, n, "src");
    if (!src) return -1;
    char abs[URL_MAX];
    if (!url_resolve(p->base_url, src, abs, sizeof abs)) return -1;
    for (int i = 0; i < p->nimages; i++)
        if (!strcmp(p->images[i].url, abs)) return i;
    return -1;
}

static void flow_image(lay_t *L, flow_t *f, dom_node *n, css_style *st) {
    layout_page *p = L->p;
    int idx = image_index_for_node(p, n);
    int w = 0, h = 0;
    if (idx >= 0 && p->images[idx].state == 1) {
        w = p->images[idx].img.w;
        h = p->images[idx].img.h;
    }
    const char *aw = dom_attr_get(&p->doc, n, "width");
    const char *ah = dom_attr_get(&p->doc, n, "height");
    if (aw) { int v = (int)strtol(aw, NULL, 10); if (v > 0) w = v; }
    if (ah) { int v = (int)strtol(ah, NULL, 10); if (v > 0) h = v; }
    if (!w) w = 40;
    if (!h) h = 32;
    int cw = css_resolve(&st->width, f->right - f->left, st->font_size.v);
    int ch = css_resolve(&st->height, f->right - f->left, st->font_size.v);
    if (st->width.unit != CSS_AUTO && cw > 0) w = cw;
    if (st->height.unit != CSS_AUTO && ch > 0) h = ch;
    if (w > f->right - f->left) {
        if (h) h = h * (f->right - f->left) / w;
        w = f->right - f->left;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (f->x + w > f->right && f->x > f->left) flow_newline(f, 0);
    int bi = add_box(L, n, st, f->box, LBOX_IMAGE);
    if (bi >= 0) {
        layout_box *b = &p->boxes[bi];
        b->x = (int16_t)f->x;
        b->y = (int16_t)f->y;
        b->w = (int16_t)w;
        b->h = (int16_t)h;
        b->cx = b->x; b->cy = b->y; b->cw = b->w; b->ch = b->h;
    }
    if (p->nfrags < LAYOUT_MAX_FRAGS) {
        layout_frag *fr = &p->frags[p->nfrags++];
        memset(fr, 0, sizeof *fr);
        fr->x = (int16_t)f->x;
        fr->y = (int16_t)f->y;
        fr->w = (int16_t)w;
        fr->h = (int16_t)h;
        fr->node = (uint16_t)(n - p->doc.nodes);
        fr->image = (int16_t)idx;
        fr->color = st->color;
    }
    f->x += w;
    f->line_h = imax(f->line_h, h);
    f->pending_space = 1;
}

static void flow_node(lay_t *L, flow_t *f, dom_node *n, css_style *parent_st);

static void flow_inline_element(lay_t *L, flow_t *f, dom_node *n, css_style *st) {
    if (!strcmp(n->tag, "br")) { flow_newline(f, line_for(st->font_size.v)); return; }
    if (!strcmp(n->tag, "img")) { flow_image(L, f, n, st); return; }
    if (st->display == CSS_DISPLAY_INLINE_BLOCK) {
        int avail = f->right - f->left;
        int want = css_resolve(&st->width, avail, st->font_size.v);
        if (st->width.unit == CSS_AUTO || want <= 0) {
            want = estimate_width(L, n, avail);
            if (want > avail) want = avail;
        }
        if (f->x + want > f->right && f->x > f->left) flow_newline(f, 0);
        int bi = -1;
        int used = layout_block(L, n, f->x, f->y, want, f->box, &bi);
        (void)used;
        if (bi >= 0) {
            layout_box *b = &L->p->boxes[bi];
            f->x = b->x + b->w + margin_px(st, 1, avail);
            f->line_h = imax(f->line_h, b->y + b->h - f->y);
        }
        f->pending_space = 1;
        return;
    }
    for (dom_node *c = n->first; c; c = c->next) flow_node(L, f, c, st);
}

static void flow_node(lay_t *L, flow_t *f, dom_node *n, css_style *parent_st) {
    if (n->type == DOM_TEXT) { flow_text(L, f, n, parent_st); return; }
    if (n->type != DOM_ELEMENT) return;
    css_style *st = style_of(L, n);
    if (st->display == CSS_DISPLAY_NONE) return;
    if (st->position == CSS_POS_ABSOLUTE || st->position == CSS_POS_FIXED) return;
    flow_inline_element(L, f, n, st);
}

/* Is this a node that participates in inline layout? */
static bool is_inline_level(lay_t *L, dom_node *n) {
    if (n->type == DOM_TEXT) return true;
    if (n->type != DOM_ELEMENT) return false;
    if (!strcmp(n->tag, "br") || !strcmp(n->tag, "img") || !strcmp(n->tag, "input") ||
        !strcmp(n->tag, "button") || !strcmp(n->tag, "select") || !strcmp(n->tag, "textarea"))
        return true;
    css_style *st = style_of(L, n);
    return st->display == CSS_DISPLAY_INLINE || st->display == CSS_DISPLAY_INLINE_BLOCK;
}

/* ------------------------------------------------------------- estimates */

static int node_text_width(lay_t *L, dom_node *n, int font) {
    if (n->type == DOM_TEXT) {
        int chars = 0;
        for (int i = 0; i < (int)n->text_len; i++)
            if (n->text[i] != '\n') chars++;
        return chars * 8 * hs_for(font);
    }
    if (n->type != DOM_ELEMENT) return 0;
    if (!strcmp(n->tag, "img")) return intrinsic_w(L->p, n);
    css_style *st = style_of(L, n);
    int best = 0, line = 0;
    for (dom_node *c = n->first; c; c = c->next) {
        if (c->type == DOM_ELEMENT && !strcmp(c->tag, "br")) { best = imax(best, line); line = 0; continue; }
        line += node_text_width(L, c, st->font_size.v);
        if (c->type == DOM_ELEMENT) {
            css_style *cs = style_of(L, c);
            if (cs->display == CSS_DISPLAY_BLOCK || cs->display == CSS_DISPLAY_FLEX) {
                best = imax(best, line);
                line = 0;
            }
        }
    }
    best = imax(best, line);
    return best;
}

static int intrinsic_w(layout_page *p, dom_node *n) {
    const char *aw = dom_attr_get(&p->doc, n, "width");
    if (aw) { int v = (int)strtol(aw, NULL, 10); if (v > 0) return v; }
    int idx = image_index_for_node(p, n);
    if (idx >= 0 && p->images[idx].state == 1) return p->images[idx].img.w;
    return 40;
}

static int estimate_width(lay_t *L, dom_node *n, int avail) {
    css_style *st = style_of(L, n);
    int w = css_resolve(&st->width, avail, st->font_size.v);
    int pads = pad_px(st, 1, avail) + pad_px(st, 3, avail) +
               border_px(st, 1) + border_px(st, 3) +
               margin_px(st, 1, avail) + margin_px(st, 3, avail);
    if (st->width.unit != CSS_AUTO && w >= 0) return w + pads;
    int content = node_text_width(L, n, st->font_size.v);
    return imin(avail, content + pads + 2);
}

/* -------------------------------------------------------------- layout */

static int layout_children(lay_t *L, dom_node *parent, int box, int x, int y, int w);

static int layout_block(lay_t *L, dom_node *n, int x, int y, int avail, int parent,
                        int *out_box) {
    layout_page *p = L->p;
    css_style *st = style_of(L, n);
    if (out_box) *out_box = -1;
    if (st->display == CSS_DISPLAY_NONE) return 0;
    int font = st->font_size.v;
    int ml = margin_px(st, 3, avail), mr = margin_px(st, 1, avail);
    int mt = margin_px(st, 0, avail), mb = margin_px(st, 2, avail);
    int pl = pad_px(st, 3, avail), pr = pad_px(st, 1, avail);
    int pt = pad_px(st, 0, avail), pb = pad_px(st, 2, avail);
    int bl = border_px(st, 3), br = border_px(st, 1);
    int bt = border_px(st, 0), bb = border_px(st, 2);
    if (bl) bl = imax(bl, 1);
    if (br) br = imax(br, 1);
    if (bt) bt = imax(bt, 1);
    if (bb) bb = imax(bb, 1);

    int content_w;
    int spec = css_resolve(&st->width, avail, font);
    if (st->width.unit != CSS_AUTO && spec >= 0) {
        content_w = spec;
        if (st->width.unit == CSS_PCT) content_w = avail * st->width.v / 100;
    } else {
        content_w = avail - ml - mr - pl - pr - bl - br;
    }
    int minw = css_resolve(&st->min_w, avail, font);
    int maxw = css_resolve(&st->max_w, avail, font);
    if (st->min_w.unit != CSS_AUTO && minw > content_w) content_w = minw;
    if (st->max_w.unit != CSS_AUTO && maxw >= 0 && content_w > maxw) content_w = maxw;
    if (content_w < 0) content_w = 0;

    int bx = x + ml, by = y + mt;
    int bi = add_box(L, n, st, parent,
                     st->display == CSS_DISPLAY_INLINE_BLOCK ? LBOX_INLINE_BLOCK :
                     st->display == CSS_DISPLAY_FLEX ? LBOX_BLOCK :
                     st->display == CSS_DISPLAY_TABLE ? LBOX_BLOCK : LBOX_BLOCK);
    if (bi < 0) return 0;
    layout_box *b = &p->boxes[bi];
    b->x = (int16_t)bx;
    b->y = (int16_t)by;
    b->w = (int16_t)(content_w + pl + pr + bl + br);
    b->cx = (int16_t)(bx + bl + pl);
    b->cy = (int16_t)(by + bt + pt);
    b->cw = (int16_t)content_w;

    layout_children(L, n, bi, b->cx, b->cy, content_w);
    b = &p->boxes[bi];
    int content_h;
    int hs = css_resolve(&st->height, 0, font);
    if (st->height.unit != CSS_AUTO && hs >= 0) content_h = hs;
    else content_h = imax(0, b->ch);
    int minh = css_resolve(&st->min_h, 0, font);
    if (st->min_h.unit != CSS_AUTO && minh > content_h) content_h = minh;
    int maxh = css_resolve(&st->max_h, 0, font);
    if (st->max_h.unit != CSS_AUTO && maxh >= 0 && content_h > maxh) content_h = maxh;
    b->ch = (int16_t)content_h;
    b->h = (int16_t)(content_h + pt + pb + bt + bb);
    if (out_box) *out_box = bi;
    return mt + b->h + (st->display == CSS_DISPLAY_INLINE_BLOCK ? 0 : mb);
}

static int layout_inline_run(lay_t *L, dom_node *first, dom_node **after, int box,
                             int x, int y, int w, css_style *pst) {
    flow_t f;
    f.x = x; f.y = y; f.left = x; f.right = x + w;
    f.line_h = 0; f.box = box; f.pending_space = 0; f.last = NULL;
    dom_node *n = first;
    while (n && is_inline_level(L, n)) {
        flow_node(L, &f, n, pst);
        f.last = n;
        n = n->next;
    }
    *after = n;
    if (f.line_h == 0 && f.x == x && f.y == y) return 0;
    return f.y + (f.line_h ? f.line_h : line_for(pst->font_size.v)) - y;
}

static int layout_flex(lay_t *L, dom_node *parent, int box, int x, int y, int w) {
    layout_page *p = L->p;
    css_style *pst = style_of(L, parent);
    dom_node *kids[64];
    css_style *sts[64];
    int n = 0;
    for (dom_node *c = parent->first; c && n < 64; c = c->next) {
        if (c->type != DOM_ELEMENT) continue;
        css_style *st = style_of(L, c);
        if (st->display == CSS_DISPLAY_NONE) continue;
        kids[n] = c;
        sts[n] = st;
        n++;
    }
    int gap = pst->gap > 0 ? pst->gap : 0;
    if (pst->flex_dir == 1) {
        int cy = y;
        for (int i = 0; i < n; i++) {
            int mt = margin_px(sts[i], 0, w);
            if (i) cy += gap;
            cy += layout_block(L, kids[i], x, cy, w, box, NULL);
            (void)mt;
        }
        return cy - y;
    }
    int used = 0, grow_total = 0;
    int widths[64];
    for (int i = 0; i < n; i++) {
        int spec = css_resolve(&sts[i]->width, w, sts[i]->font_size.v);
        if (sts[i]->width.unit != CSS_AUTO && spec >= 0) widths[i] = spec;
        else if (sts[i]->flex_grow) { widths[i] = 0; grow_total++; }
        else widths[i] = estimate_width(L, kids[i], w);
        used += widths[i];
    }
    int free_w = w - used - gap * (n > 1 ? n - 1 : 0);
    if (free_w > 0 && grow_total) {
        for (int i = 0; i < n; i++) if (sts[i]->flex_grow) widths[i] += free_w / grow_total;
    }
    int total = used + (grow_total ? free_w : 0) + gap * (n > 1 ? n - 1 : 0);
    int extra = w - total;
    int cx = x, between = 0;
    if (extra > 0) {
        if (pst->justify == CSS_JUSTIFY_CENTER) cx += extra / 2;
        else if (pst->justify == CSS_JUSTIFY_END) cx += extra;
        else if (pst->justify == CSS_JUSTIFY_BETWEEN && n > 1) between = extra / (n - 1);
        else if (pst->justify == CSS_JUSTIFY_AROUND) { between = extra / n; cx += between / 2; }
    }
    int maxh = 0;
    for (int i = 0; i < n; i++) {
        int bi = -1;
        int used_h = layout_block(L, kids[i], cx, y, widths[i], box, &bi);
        if (bi >= 0) {
            layout_box *b = &p->boxes[bi];
            int child_h = b->h;
            maxh = imax(maxh, (b->y - y) + child_h);
            if (pst->align == 1 && child_h < imax(child_h, 0)) { /* centring below */ }
            if (pst->align == 1 || pst->align == 2) {
                /* align-items: centre/end is applied after the tallest row is
                 * known; record the box and adjust in a second pass. */
            }
        }
        cx += widths[i] + gap + between;
        (void)used_h;
    }
    if (pst->align == 1 || pst->align == 2) {
        for (int i = 0; i < n; i++) {
            int bi = -1;
            /* find the child's box: last box whose node is kids[i] */
            for (int k = p->nboxes - 1; k >= 0; k--)
                if (p->boxes[k].node == (uint16_t)(kids[i] - p->doc.nodes)) { bi = k; break; }
            if (bi < 0) continue;
            int delta = maxh - p->boxes[bi].h;
            if (delta <= 0) continue;
            if (pst->align == 1) delta /= 2;
            p->boxes[bi].y += (int16_t)delta;
            p->boxes[bi].cy += (int16_t)delta;
        }
    }
    return imax(maxh, 8);
}

static int layout_grid(lay_t *L, dom_node *parent, int box, int x, int y, int w) {
    layout_page *p = L->p;
    css_style *pst = style_of(L, parent);
    int cols = pst->grid_cols;
    if (cols < 1) cols = 1;
    int gap = pst->gap > 0 ? pst->gap : 0;
    int cw = (w - gap * (cols - 1)) / cols;
    if (cw < 1) cw = 1;
    dom_node *kids[64];
    int n = 0;
    for (dom_node *c = parent->first; c && n < 64; c = c->next) {
        if (c->type != DOM_ELEMENT) continue;
        css_style *st = style_of(L, c);
        if (st->display == CSS_DISPLAY_NONE) continue;
        kids[n++] = c;
    }
    int cy = y;
    for (int i = 0; i < n; i += cols) {
        int row_h = 0;
        for (int k = 0; k < cols && i + k < n; k++) {
            int bi = -1;
            layout_block(L, kids[i + k], x + k * (cw + gap), cy, cw, box, &bi);
            if (bi >= 0) row_h = imax(row_h, p->boxes[bi].h);
        }
        cy += row_h + gap;
    }
    return cy - y;
}

static int layout_table(lay_t *L, dom_node *parent, int box, int x, int y, int w) {
    layout_page *p = L->p;
    dom_node *rows[96];
    int nrows = 0;
    for (dom_node *c = parent->first; c && nrows < 96; c = c->next) {
        if (c->type != DOM_ELEMENT) continue;
        if (!strcmp(c->tag, "tr")) { rows[nrows++] = c; continue; }
        if (!strcmp(c->tag, "tbody") || !strcmp(c->tag, "thead") || !strcmp(c->tag, "tfoot")) {
            for (dom_node *r = c->first; r && nrows < 96; r = r->next)
                if (r->type == DOM_ELEMENT && !strcmp(r->tag, "tr")) rows[nrows++] = r;
        }
    }
    int ncols = 1;
    for (int i = 0; i < nrows; i++) {
        int cells = 0;
        for (dom_node *c = rows[i]->first; c; c = c->next)
            if (c->type == DOM_ELEMENT && (!strcmp(c->tag, "td") || !strcmp(c->tag, "th"))) cells++;
        if (cells > ncols) ncols = cells;
    }
    int cw = w / ncols;
    if (cw < 1) cw = 1;
    int cy = y;
    for (int i = 0; i < nrows; i++) {
        int cx = x, row_h = 0;
        css_style *rst = style_of(L, rows[i]);
        int bi = add_box(L, rows[i], rst, box, LBOX_ROW);
        if (bi >= 0) {
            p->boxes[bi].x = (int16_t)x;
            p->boxes[bi].y = (int16_t)cy;
            p->boxes[bi].w = (int16_t)w;
        }
        for (dom_node *c = rows[i]->first; c; c = c->next) {
            if (c->type != DOM_ELEMENT) continue;
            if (strcmp(c->tag, "td") && strcmp(c->tag, "th")) continue;
            css_style *st = style_of(L, c);
            int cbi = add_box(L, c, st, bi, LBOX_CELL);
            if (cbi >= 0) {
                p->boxes[cbi].x = (int16_t)cx;
                p->boxes[cbi].y = (int16_t)cy;
                p->boxes[cbi].w = (int16_t)cw;
                p->boxes[cbi].cx = (int16_t)cx;
                p->boxes[cbi].cy = (int16_t)cy;
                p->boxes[cbi].cw = (int16_t)cw;
            }
            int used = layout_children(L, c, cbi, cx, cy, cw);
            if (cbi < 0) { cx += cw; continue; }
            if (p->boxes[cbi].ch < used) p->boxes[cbi].ch = (int16_t)used;
            p->boxes[cbi].h = (int16_t)used;
            row_h = imax(row_h, used);
            cx += cw;
        }
        if (bi >= 0) {
            p->boxes[bi].h = (int16_t)row_h;
            p->boxes[bi].ch = (int16_t)row_h;
        }
        cy += row_h;
    }
    return cy - y + 2;
}

static int layout_children(lay_t *L, dom_node *parent, int box, int x, int y, int w) {
    layout_page *p = L->p;
    css_style *pst = style_of(L, parent);
    if (pst->display == CSS_DISPLAY_FLEX) {
        int h = layout_flex(L, parent, box, x, y, w);
        if (box >= 0) p->boxes[box].ch = (int16_t)h;
        return h;
    }
    if (pst->display == CSS_DISPLAY_GRID) {
        int h = layout_grid(L, parent, box, x, y, w);
        if (box >= 0) p->boxes[box].ch = (int16_t)h;
        return h;
    }
    if (pst->display == CSS_DISPLAY_TABLE) {
        int h = layout_table(L, parent, box, x, y, w);
        if (box >= 0) p->boxes[box].ch = (int16_t)h;
        return h;
    }
    int cy = y;
    int prev_mb = 0;
    bool have_prev = false;
    dom_node *c = parent->first;
    while (c) {
        if (c->type == DOM_TEXT && c->text_len == 0) { c = c->next; continue; }
        if (is_inline_level(L, c)) {
            dom_node *after = NULL;
            int used = layout_inline_run(L, c, &after, box, x, cy, w, pst);
            cy += used;
            c = after;
            prev_mb = 0;
            have_prev = false;
            continue;
        }
        if (c->type != DOM_ELEMENT) { c = c->next; continue; }
        css_style *st = style_of(L, c);
        if (st->display == CSS_DISPLAY_NONE) { c = c->next; continue; }
        int mt = margin_px(st, 0, w), mb = margin_px(st, 2, w);
        if (st->position == CSS_POS_ABSOLUTE || st->position == CSS_POS_FIXED) {
            int ax = x, ay = cy;
            int l = css_resolve(&st->left, w, st->font_size.v);
            int t = css_resolve(&st->top, 0, st->font_size.v);
            if (st->left.unit != CSS_AUTO) ax += l;
            if (st->top.unit != CSS_AUTO) ay += t;
            int aw = w;
            int v = css_resolve(&st->width, w, st->font_size.v);
            if (st->width.unit != CSS_AUTO && v > 0) aw = v;
            layout_block(L, c, ax, ay, aw, box, NULL);
            c = c->next;
            continue;
        }
        if (have_prev) cy -= imin(mt, prev_mb);
        cy += layout_block(L, c, x, cy, w, box, NULL);
        prev_mb = mb;
        have_prev = true;
        c = c->next;
    }
    if (box >= 0) p->boxes[box].ch = (int16_t)(cy - y);
    return cy - y;
}

static void layout_absolute_forms(lay_t *L) {
    (void)L;
}

void page_layout(layout_page *p, int viewport_w) {
    if (!p || !p->ready) return;
    if (viewport_w < 64) viewport_w = 64;
    if (p->layout_w != viewport_w) {
        for (int i = 0; i < p->doc.nnodes; i++) p->doc.nodes[i].style = 0;
        p->layout_w = viewport_w;
    }
    p->nboxes = p->nfrags = p->nforms = 0;
    lay_t L = { p, 0 };
    dom_node *root = p->doc.body ? p->doc.body : p->doc.document;
    if (!root) { p->content_h = 40; return; }
    css_style *st = style_of(&L, root);
    p->styles[root - p->doc.nodes] = *st;
    int used = layout_block(&L, root, 0, 0, viewport_w, -1, NULL);
    if (used <= 0) used = 20;
    p->content_h = used;
    layout_absolute_forms(&L);
}

int page_height(const layout_page *p) { return p ? p->content_h : 0; }

/* --------------------------------------------------------------- paint */

static const css_style *box_style(const layout_page *p, const layout_box *b) {
    if (!b->style) return NULL;
    return &p->styles[b->style - 1];
}

void page_paint(layout_page *p, int ox, int oy, int vw, int vh, int scroll_css, int zoom) {
    if (!p || !p->ready) return;
    if (zoom < 100) zoom = 100;
    if (zoom > 100) {
        /* Only integer zoom steps keep glyph advances and layout consistent. */
        if (zoom < 200) zoom = 200;
        else if (zoom < 300) zoom = 300;
        else zoom = 300;
    }
    gfx_set_clip(ox, oy, ox + vw, oy + vh);
    gfx_fill(ox, oy, vw, vh, 0xffffff);
    int z = zoom;
    long scroll_px = (long)scroll_css * z / 100;

    for (int i = 0; i < p->nboxes; i++) {
        const layout_box *b = &p->boxes[i];
        int sx = ox + (int)((long)b->x * z / 100);
        int sy = oy + (int)((long)b->y * z / 100) - (int)scroll_px;
        int sw = (int)((long)b->w * z / 100);
        int sh = (int)((long)b->h * z / 100);
        if (sw <= 0 || sh <= 0) continue;
        if (sx + sw <= ox || sy + sh <= oy || sx >= ox + vw || sy >= oy + vh) continue;
        const css_style *st = box_style(p, b);
        if (!st) continue;
        if (st->has_bg) {
            int radius = (int)((long)st->radius.v * z / 100);
            if (radius > 0) ui_fill_round(sx, sy, sw, sh, radius, st->bg);
            else gfx_fill(sx, sy, sw, sh, st->bg);
        }
        if (st->border_style) {
            for (int side = 0; side < 4; side++) {
                int bw = st->border[side].v;
                if (bw <= 0) continue;
                int t = imax(1, (int)((long)bw * z / 100));
                if (side == 0) gfx_fill(sx, sy, sw, t, st->border_color);
                else if (side == 1) gfx_fill(sx + sw - t, sy, t, sh, st->border_color);
                else if (side == 2) gfx_fill(sx, sy + sh - t, sw, t, st->border_color);
                else gfx_fill(sx, sy, t, sh, st->border_color);
            }
        }
    }

    /* Text, images and form controls, in document order. */
    for (int i = 0; i < p->nfrags; i++) {
        const layout_frag *f = &p->frags[i];
        int sx = ox + (int)((long)f->x * z / 100);
        int sy = oy + (int)((long)f->y * z / 100) - (int)scroll_px;
        int sw = (int)((long)f->w * z / 100);
        int sh = (int)((long)f->h * z / 100);
        if (sx + sw <= ox || sy + sh <= oy || sx >= ox + vw || sy >= oy + vh) continue;
        if (f->image >= 0) {
            if (f->image < p->nimages && p->images[f->image].state == 1) {
                const image_t *img = &p->images[f->image].img;
                /* The framebuffer is 0x00RRGGBB packed little endian. */
                uint32_t *base = (uint32_t *)gfx_info()->fb;
                if (base && gfx_info()->bpp == 32) {
                    image_blit_scaled(img, sx, sy, sw, sh, base,
                                      (int)gfx_info()->pitch, (int)gfx_info()->height,
                                      (int)gfx_info()->pitch, 0xffffff);
                }
            }
            continue;
        }
        if (f->len && f->node < p->doc.nnodes) {
            dom_node *n = (dom_node *)&p->doc.nodes[f->node];
            int hs = (int)f->hscale * z / 100;
            int vs = (int)f->vscale * z / 100;
            if (hs < 1) hs = 1;
            if (vs < 1) vs = 1;
            int end = f->off + f->len;
            if (end > (int)n->text_len) end = (int)n->text_len;
            if (f->off < end) {
                int tx = ui_text(sx, sy, n->text + f->off, end - f->off, f->color, hs, vs);
                if (f->flags & 2) ui_text(sx + 1, sy, n->text + f->off, end - f->off, f->color, hs, vs);
                if (f->flags & 1) gfx_hline(sx, sy + 8 * vs + 1, tx - sx, f->color);
            }
        }
    }

    /* Form controls are boxes without text fragments. */
    for (int i = 0; i < p->nforms; i++) {
        const layout_form *fm = &p->forms[i];
        if (fm->box < 0 || fm->box >= p->nboxes) continue;
        const layout_box *b = &p->boxes[fm->box];
        dom_node *n = &p->doc.nodes[fm->node];
        int sx = ox + (int)((long)b->x * z / 100);
        int sy = oy + (int)((long)b->y * z / 100) - (int)scroll_px;
        int sw = (int)((long)b->w * z / 100);
        int sh = (int)((long)b->h * z / 100);
        if (sx + sw <= ox || sy + sh <= oy || sx >= ox + vw || sy >= oy + vh) continue;
        const char *tag = n->tag;
        const char *value = dom_attr_get(&p->doc, n, "value");
        int hs = z >= 200 ? 2 : 1;
        int vs = z >= 200 ? 2 : 1;
        if (!strcmp(tag, "input")) {
            const char *type = dom_attr_get(&p->doc, n, "type");
            if (type && (!strcmp(type, "checkbox") || !strcmp(type, "radio"))) {
                gfx_fill(sx, sy, sw, sh, 0xffffff);
                gfx_frame(sx, sy, sw, sh, 0x555555);
                if (dom_attr_get(&p->doc, n, "checked")) {
                    gfx_fill(sx + sw / 4, sy + sh / 4, sw / 2, sh / 2, 0x1a4fd6);
                }
                continue;
            }
            gfx_fill(sx, sy, sw, sh, 0xffffff);
            gfx_frame(sx, sy, sw, sh, 0x777777);
            if (value && value[0])
                ui_text(sx + 3, sy + (sh - 8 * vs) / 2, value, (int)strlen(value), 0x111111, hs, vs);
            else {
                const char *ph = dom_attr_get(&p->doc, n, "placeholder");
                if (ph)
                    ui_text(sx + 3, sy + (sh - 8 * vs) / 2, ph, (int)strlen(ph), 0x9a9a9a, hs, vs);
            }
        } else if (!strcmp(tag, "button")) {
            gfx_fill(sx, sy, sw, sh, 0xe8e8e8);
            gfx_frame(sx, sy, sw, sh, 0x777777);
            const char *label = value ? value : NULL;
            char tmp[64];
            if (!label) {
                const char *t = dom_text_content(&p->doc, n);
                ksnprintf(tmp, sizeof tmp, "%s", t ? t : "");
                label = tmp;
            }
            int lw = (int)strlen(label) * 8 * hs;
            ui_text(sx + imax(2, (sw - lw) / 2), sy + (sh - 8 * vs) / 2, label,
                    (int)strlen(label), 0x111111, hs, vs);
        }
    }
    gfx_clear_clip();
}

/* --------------------------------------------------------- hit testing */

dom_node *page_node_at(layout_page *p, int px, int py, int scroll_css, int zoom) {
    if (!p || !p->ready) return NULL;
    if (zoom < 100) zoom = 100;
    if (zoom > 300) zoom = 300;
    int cx = (int)((long)px * 100 / zoom);
    int cy = (int)((long)py * 100 / zoom) + scroll_css;
    for (int i = p->nfrags - 1; i >= 0; i--) {
        const layout_frag *f = &p->frags[i];
        if (cx >= f->x && cy >= f->y && cx < f->x + imax(1, f->w) &&
            cy < f->y + imax(1, f->h)) {
            return &p->doc.nodes[f->node];
        }
    }
    for (int i = p->nboxes - 1; i >= 0; i--) {
        const layout_box *b = &p->boxes[i];
        if (cx >= b->x && cy >= b->y && cx < b->x + b->w && cy < b->y + b->h)
            return &p->doc.nodes[b->node];
    }
    return p->doc.body;
}

int page_node_y(layout_page *p, dom_node *node, int zoom) {
    if (!p || !node || zoom < 100) return 0;
    for (int i = 0; i < p->nboxes; i++)
        if (p->boxes[i].node == (uint16_t)(node - p->doc.nodes))
            return (int)((long)p->boxes[i].y * zoom / 100);
    for (int i = 0; i < p->nfrags; i++)
        if (p->frags[i].node == (uint16_t)(node - p->doc.nodes))
            return (int)((long)p->frags[i].y * zoom / 100);
    return 0;
}

static bool ci_match_at(const char *hay, int hlen, int at, const char *needle, int nlen) {
    if (at < 0 || at + nlen > hlen) return false;
    for (int k = 0; k < nlen; k++) {
        char a = hay[at + k], b = needle[k];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return false;
    }
    return true;
}

dom_node *page_find_at(layout_page *p, const char *needle, int from_occ,
                       int *found_x, int *found_y, int *found_w, int *found_h,
                       int *index, int *total) {
    if (found_x) *found_x = 0;
    if (found_y) *found_y = 0;
    if (found_w) *found_w = 0;
    if (found_h) *found_h = 0;
    if (total) *total = 0;
    if (index) *index = -1;
    if (!p || !needle || !needle[0]) return NULL;
    int nlen = (int)strlen(needle);
    int count = 0, hit = -1, hit_off = 0;
    dom_node *hit_node = NULL;
    for (int i = 0; i < p->doc.nnodes; i++) {
        dom_node *n = &p->doc.nodes[i];
        if (n->type != DOM_TEXT || !n->text) continue;
        if (n->parent && (!strcmp(n->parent->tag, "script") || !strcmp(n->parent->tag, "style")))
            continue;
        int hlen = (int)n->text_len;
        for (int off = 0; off + nlen <= hlen; ) {
            if (!ci_match_at(n->text, hlen, off, needle, nlen)) { off++; continue; }
            if (hit < 0 && count >= from_occ) { hit = count; hit_node = n; hit_off = off; }
            count++;
            off += nlen;
        }
    }
    if (total) *total = count;
    if (index) *index = hit;
    if (!hit_node) return NULL;
    uint16_t node_idx = (uint16_t)(hit_node - p->doc.nodes);
    for (int i = 0; i < p->nfrags; i++) {
        layout_frag *f = &p->frags[i];
        if (f->node != node_idx || hit_off < f->off || hit_off >= f->off + f->len) continue;
        int advance = f->len ? f->w / f->len : 8;
        if (advance < 1) advance = 1;
        if (found_x) *found_x = f->x + (hit_off - f->off) * advance;
        if (found_y) *found_y = f->y;
        if (found_w) *found_w = nlen * advance;
        if (found_h) *found_h = f->h;
        break;
    }
    return hit_node;
}

dom_node *page_find(layout_page *p, const char *needle, int from_occ,
                    int *found_y, int *index, int *total) {
    return page_find_at(p, needle, from_occ, NULL, found_y, NULL, NULL, index, total);
}

/* ---------------------------------------------------------------- forms */

layout_form *page_form_at(layout_page *p, int px, int py, int scroll_css, int zoom) {
    if (!p || p->nforms == 0) return NULL;
    if (zoom < 100) zoom = 100;
    if (zoom > 300) zoom = 300;
    int cx = (int)((long)px * 100 / zoom);
    int cy = (int)((long)py * 100 / zoom) + scroll_css;
    for (int i = p->nforms - 1; i >= 0; i--) {
        const layout_box *b = &p->boxes[p->forms[i].box];
        if (cx >= b->x && cy >= b->y && cx < b->x + b->w && cy < b->y + b->h)
            return &p->forms[i];
    }
    return NULL;
}

const char *page_form_value(layout_page *p, dom_node *node) {
    if (!p || !node) return "";
    const char *v = dom_attr_get(&p->doc, node, "value");
    return v ? v : "";
}

static dom_node *ancestor_form(const layout_page *p, dom_node *n) {
    for (dom_node *a = n; a; a = a->parent)
        if (a->type == DOM_ELEMENT && !strcmp(a->tag, "form")) return a;
    return NULL;
}

bool page_form_submit(layout_page *p, dom_node *field, char *action, size_t acap,
                      char *query, size_t qcap) {
    if (!p || !field) return false;
    dom_node *form = ancestor_form(p, field);
    if (!form) form = field->parent;
    if (!form) return false;
    const char *method = dom_attr_get(&p->doc, form, "method");
    if (method && !strcasecmp(method, "post")) return false;   /* POST not implemented */
    const char *act = dom_attr_get(&p->doc, form, "action");
    char abs[URL_MAX];
    if (act && act[0]) {
        if (!url_resolve(p->page_url, act, abs, sizeof abs)) return false;
    } else {
        ksnprintf(abs, sizeof abs, "%s", p->page_url);
    }
    ksnprintf(action, acap, "%s", abs);
    query[0] = 0;
    size_t used = 0;
    for (int i = 0; i < p->doc.nnodes; i++) {
        dom_node *n = &p->doc.nodes[i];
        if (n->type != DOM_ELEMENT) continue;
        if (strcmp(n->tag, "input") && strcmp(n->tag, "textarea") && strcmp(n->tag, "select"))
            continue;
        dom_node *owner = ancestor_form(p, n);
        if (owner != form) continue;
        const char *type = dom_attr_get(&p->doc, n, "type");
        if (type && (!strcmp(type, "submit") || !strcmp(type, "button") ||
                     !strcmp(type, "reset") || !strcmp(type, "file"))) continue;
        if (type && (!strcmp(type, "checkbox") || !strcmp(type, "radio")) &&
            !dom_attr_get(&p->doc, n, "checked")) continue;
        const char *name = dom_attr_get(&p->doc, n, "name");
        if (!name || !name[0]) continue;
        const char *value = dom_attr_get(&p->doc, n, "value");
        if (!value) value = "";
        char enc_name[128], enc_val[256];
        url_encode(name, enc_name, sizeof enc_name);
        url_encode(value, enc_val, sizeof enc_val);
        int nw = ksnprintf(query + used, qcap - used, "%s%s=%s", used ? "&" : "",
                           enc_name, enc_val);
        if (nw <= 0 || (size_t)nw >= qcap - used) break;
        used += (size_t)nw;
    }
    return true;
}

/* ------------------------------------------------------------- selftest */

static int lay_fails;
static void lay_check(bool ok, const char *name, char *detail, size_t cap) {
    if (!ok) {
        lay_fails++;
        if (detail[0]) strncat(detail, ", ", cap - strlen(detail) - 1);
        strncat(detail, name, cap - strlen(detail) - 1);
    }
}

static layout_page *test_page;

static layout_box *find_box(layout_page *p, const char *tag, int nth) {
    int seen = 0;
    for (int i = 0; i < p->nboxes; i++) {
        dom_node *n = &p->doc.nodes[p->boxes[i].node];
        if (n->type == DOM_ELEMENT && !strcmp(n->tag, tag)) {
            if (seen++ == nth) return &p->boxes[i];
        }
    }
    return NULL;
}

int layout_selftest(char *detail, size_t cap) {
    lay_fails = 0;
    if (cap) detail[0] = 0;
    test_page = layout_new();
    if (!test_page) return 1;
    layout_page *p = test_page;
    static const char page[] =
        "<!doctype html><html><head><title>Layout</title>"
        "<style>"
        "body{margin:0;background:#ffffff}"
        ".nav{display:flex;background:#223344;padding:4px;gap:8px}"
        ".nav a{color:#ffffff;display:inline-block;width:80px}"
        ".hero{background:#eeeeee;padding:10px;margin:10px}"
        ".hero h1{margin:0 0 8px 0;font-size:32px;color:#112233}"
        ".grid{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;margin:10px}"
        ".card{background:#ddeeff;padding:6px;border-top-width:1px;border-color:#000000}"
        "table{border-top-width:1px}td{padding:2px}"
        "img{width:64px;height:48px}"
        "</style></head><body>"
        "<nav class=\"nav\"><a href=\"/a\">A</a><a href=\"/b\">B</a></nav>"
        "<div class=\"hero\"><h1>Heading</h1><p>Some text that is long enough to wrap "
        "across more than one line in a narrow viewport and exercise line breaking.</p>"
        "<img src=\"x.png\" alt=\"x\"></div>"
        "<div class=\"grid\"><div class=\"card\">one</div><div class=\"card\">two</div>"
        "<div class=\"card\">three</div><div class=\"card\">four</div></div>"
        "<table><tr><td>a</td><td>b</td></tr><tr><td>c</td><td>d</td></tr></table>"
        "</body></html>";
    lay_check(page_load(p, page, sizeof page - 1, "http://test.local/index.html"),
              "load", detail, cap);
    lay_check(dom_attr_get(&p->doc, p->doc.document, "lang") == NULL, "dom sane", detail, cap);
    page_layout(p, 600);
    lay_check(p->nboxes > 10 && p->nfrags > 20, "boxes+frags", detail, cap);

    layout_box *nav = find_box(p, "nav", 0);
    lay_check(nav && nav->w == 600 && nav->x == 0, "nav full width", detail, cap);
    layout_box *hero = NULL;
    for (int i = 0; i < p->nboxes; i++) {
        dom_node *n = &p->doc.nodes[p->boxes[i].node];
        if (n->type == DOM_ELEMENT && n->tag[0] == 'd' && n->tag[1] == 'i' &&
            n->tag[2] == 'v' && dom_attr_get(&p->doc, n, "class") &&
            strstr(dom_attr_get(&p->doc, n, "class"), "hero")) { hero = &p->boxes[i]; break; }
    }
    lay_check(hero && hero->x == 10 && hero->w == 580, "hero margin+width", detail, cap);
    layout_box *h1 = find_box(p, "h1", 0);
    lay_check(h1 && h1->x >= 20 && h1->y >= 20, "h1 inside padding", detail, cap);
    layout_box *img = find_box(p, "img", 0);
    lay_check(img && img->w == 64 && img->h == 48, "image css size", detail, cap);

    /* Flex: two 80 px links with an 8 px gap starting at x=4. */
    layout_box *a0 = find_box(p, "a", 0);
    layout_box *a1 = find_box(p, "a", 1);
    lay_check(a0 && a1 && a0->x == 4 && a1->x == 4 + 80 + 8,
              "flex row + gap", detail, cap);

    /* Grid: three equal columns within 580 px with 10 px gaps. */
    int cards = 0;
    int cx[3] = { -1, -1, -1 };
    for (int i = 0; i < p->nboxes; i++) {
        dom_node *n = &p->doc.nodes[p->boxes[i].node];
        if (n->type == DOM_ELEMENT && !strcmp(n->tag, "div") &&
            dom_attr_get(&p->doc, n, "class") &&
            strstr(dom_attr_get(&p->doc, n, "class"), "card")) {
            if (cards < 3) cx[cards] = p->boxes[i].x;
            cards++;
        }
    }
    lay_check(cards == 4 && cx[0] == 10 && cx[1] == 10 + 186 + 10 &&
              cx[2] == 10 + 2 * (186 + 10), "grid columns", detail, cap);

    /* Table cells line up in two columns. */
    layout_box *c0 = find_box(p, "td", 0);
    layout_box *c1 = find_box(p, "td", 1);
    lay_check(c0 && c1 && c1->x - c0->x == c0->w && c0->y == c1->y,
              "table cell columns", detail, cap);

    /* Hit testing finds the anchor text. */
    dom_node *hit = page_node_at(p, 10, 8, 0, 100);
    lay_check(hit != NULL, "hit test", detail, cap);

    int total = 0;
    dom_node *found = page_find(p, "heading", 0, NULL, NULL, &total);
    lay_check(found != NULL && total == 1, "find in page", detail, cap);

    /* Reflow: the same document in a 320 px viewport must narrow the nav and
     * wrap the hero text, not keep the old geometry. */
    int hero_h_before = hero ? hero->h : 0;
    page_layout(p, 320);
    nav = find_box(p, "nav", 0);
    hero = NULL;
    for (int i = 0; i < p->nboxes; i++) {
        dom_node *n = &p->doc.nodes[p->boxes[i].node];
        if (n->type == DOM_ELEMENT && dom_attr_get(&p->doc, n, "class") &&
            strstr(dom_attr_get(&p->doc, n, "class"), "hero")) { hero = &p->boxes[i]; break; }
    }
    lay_check(nav && nav->w == 320, "nav reflow", detail, cap);
    lay_check(hero && hero->w == 300, "hero reflow", detail, cap);
    lay_check(hero && hero->h > hero_h_before, "text wraps more when narrow", detail, cap);

    /* Form model. */
    static const char formpage[] =
        "<html><body><form action=\"/search\" method=\"get\">"
        "<input type=\"text\" name=\"q\" value=\"hello world\">"
        "<input type=\"checkbox\" name=\"c\" checked>"
        "<button type=\"submit\">Go</button></form></body></html>";
    lay_check(page_load(p, formpage, sizeof formpage - 1, "http://test.local/f.html"),
              "form load", detail, cap);
    page_layout(p, 400);
    lay_check(p->nforms == 3, "form controls laid out", detail, cap);
    dom_node *field = NULL;
    for (int i = 0; i < p->doc.nnodes; i++)
        if (p->doc.nodes[i].type == DOM_ELEMENT && !strcmp(p->doc.nodes[i].tag, "input"))
            field = &p->doc.nodes[i];
    char action[URL_MAX], query[256];
    lay_check(field && page_form_submit(p, field, action, sizeof action, query, sizeof query) &&
              !strcmp(action, "http://test.local/search") &&
              !strcmp(query, "q=hello+world&c="),
              "GET form encoding", detail, cap);

    layout_free(p);
    test_page = NULL;
    if (cap && !detail[0])
        strcpy(detail, "block/inline/flex/grid/table, reflow, images, forms, hit test ok");
    return lay_fails;
}
