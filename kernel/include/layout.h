/* Spiral - page layout and painting
 *
 * A page is parsed into a DOM, styled by the CSS engine, then laid out into
 * boxes (block, inline formatting, flex, grid, table) with text fragments.
 * Painting walks those boxes and fragments into the framebuffer with real
 * clipping, so a window resize or a zoom change reflows the document instead
 * of scaling a bitmap.
 *
 * The engine is deliberately a discrete-pixel engine: SPIRAL's font is a
 * bitmap font, so glyph advances are exact multiples of 8 horizontal pixels.
 * Text is still measured, wrapped, aligned and clipped like a browser's.
 */
#ifndef SPIRAL_LAYOUT_H
#define SPIRAL_LAYOUT_H

#include "kernel.h"
#include "dom.h"
#include "css.h"
#include "image.h"

#define LAYOUT_MAX_BOXES  4096
#define LAYOUT_MAX_FRAGS  12288
#define LAYOUT_MAX_IMAGES 6
#define LAYOUT_MAX_FORMS  24

enum { LBOX_BLOCK = 0, LBOX_INLINE, LBOX_INLINE_BLOCK, LBOX_IMAGE,
       LBOX_ROW, LBOX_CELL, LBOX_TEXTBLOCK };

typedef struct {
    int16_t  x, y, w, h;        /* border box, CSS pixels */
    int16_t  cx, cy, cw, ch;    /* content box */
    uint16_t node;              /* dom_doc node index */
    uint8_t  kind;
    uint8_t  has_bg;
    uint8_t  style;             /* 1-based index into layout_page.styles */
    int16_t  parent, first, next;
} layout_box;

typedef struct {
    int16_t  x, y, w, h;        /* used by image fragments */
    uint16_t node;
    uint16_t off, len;          /* bytes into node->text */
    uint8_t  hscale, vscale;
    uint8_t  flags;             /* 1 underline, 2 bold, 4 pre */
    int16_t  image;             /* LAYOUT image index or -1 */
    uint32_t color;
} layout_frag;

typedef struct {
    char     url[192];
    image_t  img;
    uint8_t  state;             /* 0 pending, 1 decoded, 2 failed */
    int32_t  bytes;
} layout_image;

typedef struct {
    int16_t  box;
    uint16_t node;
} layout_form;

typedef struct {
    dom_doc      doc;
    css_sheet    sheet;
    css_style   *styles;        /* DOM_MAX_NODES entries */
    layout_box  *boxes;
    layout_frag *frags;
    layout_image images[LAYOUT_MAX_IMAGES];
    layout_form  forms[LAYOUT_MAX_FORMS];
    int      nboxes, nfrags, nimages, nforms;
    int      content_h, layout_w;
    int      errors;            /* failed subresource count */
    char     page_url[256];
    char     base_url[256];
    char     style_links[4][192];
    int      nstyle;
    bool     ready;
    uint8_t *scratch;           /* transient, 64 KiB */
} layout_page;

layout_page *layout_new(void);
void layout_free(layout_page *p);
bool page_load(layout_page *p, const char *html, size_t len, const char *url);
void page_add_css(layout_page *p, const char *css, size_t len);
void page_layout(layout_page *p, int viewport_w);
int  page_height(const layout_page *p);

void page_paint(layout_page *p, int ox, int oy, int vw, int vh,
                int scroll_css, int zoom);
dom_node *page_node_at(layout_page *p, int px, int py, int scroll_css, int zoom);
int  page_node_y(layout_page *p, dom_node *node, int zoom);
dom_node *page_find(layout_page *p, const char *needle, int from_occ,
                    int *found_y, int *index, int *total);
/* Occurrence-level find: from_occ is a zero-based match number, and the hit
 * reports the exact fragment box so the caller can outline the word. */
dom_node *page_find_at(layout_page *p, const char *needle, int from_occ,
                       int *found_x, int *found_y, int *found_w, int *found_h,
                       int *index, int *total);

/* Subresources. */
int  page_style_links(const layout_page *p);
const char *page_style_link(const layout_page *p, int i);
int  page_image_count(const layout_page *p);
const char *page_image_url(const layout_page *p, int i);
dom_node *page_image_node(layout_page *p, int i);
void page_image_set(layout_page *p, int i, image_t *img);
void page_image_failed(layout_page *p, int i);
void page_evict_images(layout_page *p);

/* Forms. */
layout_form *page_form_at(layout_page *p, int px, int py, int scroll_css, int zoom);
const char *page_form_value(layout_page *p, dom_node *node);
bool page_form_submit(layout_page *p, dom_node *field, char *action, size_t acap,
                      char *query, size_t qcap);

/* Paint one glyph run (also used by the browser chrome). */
int  ui_text(int x, int y, const char *s, int len, uint32_t color, int hs, int vs);
int  ui_text_width(const char *s, int len, int hs);
void ui_fill_round(int x, int y, int w, int h, int r, uint32_t color);

int  layout_selftest(char *detail, size_t cap);

#endif /* SPIRAL_LAYOUT_H */
