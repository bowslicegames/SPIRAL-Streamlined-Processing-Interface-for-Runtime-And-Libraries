/* Spiral - CSS parsing, selector matching and the cascade
 *
 * This is a real stylesheet engine, not a colour lookup: rules are parsed
 * into selectors + declarations, selected elements are matched right to left
 * (type/class/id/attribute, descendant and child combinators), and the
 * cascade orders matches by importance, specificity and source order before
 * inheritance is applied.  The user-agent stylesheet is itself CSS parsed by
 * the same code, so page rules override it the way a browser does.
 *
 * Deliberately out of scope (reported, never silently faked): pseudo-classes
 * and pseudo-elements, @supports, calc(), custom properties, transforms and
 * animations.  A selector containing ':' is skipped rather than matched as if
 * the pseudo-class were absent, because the latter changes page appearance.
 */
#ifndef SPIRAL_CSS_H
#define SPIRAL_CSS_H

#include "kernel.h"
#include "dom.h"

#define CSS_MAX_RULES 640
#define CSS_MAX_DECLS 4096
#define CSS_SEL_PARTS 3

/* A length that may still need a containing block or font size to resolve. */
typedef struct {
    int16_t v;      /* px, percent, or percent-of-font-size for EM */
    uint8_t unit;   /* CSS_PX / CSS_PCT / CSS_EM / CSS_AUTO / CSS_NONE */
} css_len;

enum { CSS_PX = 0, CSS_PCT, CSS_EM, CSS_AUTO, CSS_NONE };

#define CSS_LEN_PX(v) ((css_len){ (int16_t)(v), CSS_PX })

enum {
    CSS_P_COLOR = 1, CSS_P_BACKGROUND, CSS_P_FONT_SIZE, CSS_P_FONT_WEIGHT,
    CSS_P_FONT_FAMILY, CSS_P_TEXT_ALIGN, CSS_P_TEXT_DECORATION, CSS_P_WHITE_SPACE,
    CSS_P_WIDTH, CSS_P_HEIGHT, CSS_P_MIN_WIDTH, CSS_P_MAX_WIDTH, CSS_P_MIN_HEIGHT,
    CSS_P_MAX_HEIGHT, CSS_P_MARGIN_TOP, CSS_P_MARGIN_RIGHT, CSS_P_MARGIN_BOTTOM,
    CSS_P_MARGIN_LEFT, CSS_P_PADDING_TOP, CSS_P_PADDING_RIGHT, CSS_P_PADDING_BOTTOM,
    CSS_P_PADDING_LEFT, CSS_P_BORDER_TOP_WIDTH, CSS_P_BORDER_RIGHT_WIDTH,
    CSS_P_BORDER_BOTTOM_WIDTH, CSS_P_BORDER_LEFT_WIDTH, CSS_P_BORDER_COLOR,
    CSS_P_BORDER_RADIUS, CSS_P_DISPLAY, CSS_P_POSITION, CSS_P_TOP, CSS_P_RIGHT,
    CSS_P_BOTTOM, CSS_P_LEFT, CSS_P_OVERFLOW, CSS_P_VISIBILITY, CSS_P_FLEX_DIRECTION,
    CSS_P_JUSTIFY_CONTENT, CSS_P_ALIGN_ITEMS, CSS_P_GAP, CSS_P_FLEX_GROW,
    CSS_P_GRID_COLUMNS, CSS_P_LIST_STYLE, CSS_P_BORDER_STYLE,
};

typedef struct {
    uint8_t  prop;
    uint8_t  important;
    uint8_t  unit;
    int16_t  v;
    uint32_t color;
} css_decl;

typedef struct {
    char    tag[16];
    char    id[18];
    char    cls[2][18];
    uint8_t ncls;
    char    attr[14];
    char    attr_val[24];
    uint8_t has_attr;
    uint8_t combinator;   /* relation to the previous part: 1 descendant, 2 child */
} css_sel_part;

typedef struct {
    css_sel_part parts[CSS_SEL_PARTS];
    uint8_t  nparts;
    uint16_t first, count;   /* declaration range in css_sheet.decls */
    uint16_t order;
    uint16_t specificity;    /* ids*100 + classes*10 + tags, capped */
    int16_t  media_min_w;
    int16_t  media_max_w;
} css_rule;

typedef struct {
    css_rule rules[CSS_MAX_RULES];
    css_decl decls[CSS_MAX_DECLS];
    int      nrules, ndecls;
    int      errors;         /* declarations skipped as unsupported */
} css_sheet;

typedef struct {
    uint32_t color, bg, border_color;
    css_len  font_size, width, height, min_w, max_w, min_h, max_h;
    css_len  margin[4], padding[4], border[4], radius, top, right, bottom, left;
    uint8_t  display, position, text_align, font_family, decoration,
             white_space, overflow, visibility, list_style, flex_dir, justify, align,
             grid_cols, border_style, has_bg, flex_grow, underline;
    uint16_t font_weight;
    int16_t  gap;
} css_style;

enum { CSS_DISPLAY_NONE = 0, CSS_DISPLAY_BLOCK, CSS_DISPLAY_INLINE,
       CSS_DISPLAY_INLINE_BLOCK, CSS_DISPLAY_FLEX, CSS_DISPLAY_GRID,
       CSS_DISPLAY_TABLE, CSS_DISPLAY_TABLE_ROW, CSS_DISPLAY_TABLE_CELL,
       CSS_DISPLAY_LIST_ITEM };

enum { CSS_POS_STATIC = 0, CSS_POS_RELATIVE, CSS_POS_ABSOLUTE, CSS_POS_FIXED };
enum { CSS_ALIGN_LEFT = 0, CSS_ALIGN_CENTER, CSS_ALIGN_RIGHT };
enum { CSS_JUSTIFY_START = 0, CSS_JUSTIFY_CENTER, CSS_JUSTIFY_END,
       CSS_JUSTIFY_BETWEEN, CSS_JUSTIFY_AROUND };

void css_sheet_reset(css_sheet *s);
/* Parse a stylesheet.  Returns false only when nothing usable was found. */
bool css_parse(css_sheet *s, const char *css, size_t len);
/* The browser's own defaults, as a stylesheet. */
const char *css_ua_stylesheet(void);

void css_style_init(css_style *st);
/* Full cascade for one element: UA sheet matches are already in `sheet`. */
void css_compute_style(const css_sheet *sheet, const dom_doc *doc, dom_node *node,
                       const css_style *parent, int viewport_w, css_style *out);

/* Resolve a length against a containing block and font size.  AUTO/NONE
 * return -1 so callers can distinguish "0px" from "not specified". */
int css_resolve(const css_len *l, int basis, int font_px);

int css_selftest(char *detail, size_t cap);

#endif /* SPIRAL_CSS_H */
