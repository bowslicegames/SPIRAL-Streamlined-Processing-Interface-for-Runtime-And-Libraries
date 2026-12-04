/* Spiral - HTML parsing and the document object model
 *
 * A real tree builder, not a tag stripper: the tokenizer handles quoted
 * attributes, comments, doctypes, raw-text elements (script/style) and
 * character references; the tree builder implements the implied-end-tag and
 * implied-element rules that ordinary pages rely on (p/li/dd/dt/option/
 * table cells, html/head/body), plus a recovery rule for stray end tags.
 *
 * All storage comes from a fixed arena inside dom_doc, so a page cannot leak
 * kernel memory: dom_free() resets the document in one step.
 */
#ifndef SPIRAL_DOM_H
#define SPIRAL_DOM_H

#include "kernel.h"

#define DOM_MAX_NODES   2048
#define DOM_MAX_ATTRS   4096
#define DOM_ARENA_SIZE  (192 * 1024)
#define DOM_MAX_DEPTH   96

typedef enum { DOM_ELEMENT = 1, DOM_TEXT = 2, DOM_COMMENT = 3 } dom_type;

typedef struct dom_node dom_node;
struct dom_node {
    dom_type  type;
    dom_node *parent, *first, *last, *prev, *next;
    char     *tag;          /* element: lower-case tag name, text: NULL */
    char     *text;         /* text: decoded UTF-8, NUL terminated */
    uint32_t  text_len;
    uint16_t  nattr;
    uint16_t  attr_first;   /* index into doc->attrs */
    /* Filled in by the style engine; the DOM never reads it. */
    uint32_t  style;        /* index into the computed-style array, 0 = none */
};

typedef struct {
    char *name;
    char *value;
} dom_attr;

typedef struct {
    dom_node  nodes[DOM_MAX_NODES];
    int       nnodes;
    dom_attr  attrs[DOM_MAX_ATTRS];
    int       nattrs;
    char      arena[DOM_ARENA_SIZE];
    size_t    arena_used;
    dom_node *document;     /* <html> */
    dom_node *head;
    dom_node *body;
    dom_node *title;
    char      title_text[160];
    bool      truncated;
} dom_doc;

/* Parse a document.  Returns false only when the input is empty or the arena
 * is exhausted; a malformed page still produces a usable tree. */
bool dom_parse(dom_doc *doc, const char *html, size_t len);
void dom_reset(dom_doc *doc);

dom_node *dom_create_element(dom_doc *doc, const char *tag);
dom_node *dom_create_text(dom_doc *doc, const char *text);
void      dom_append(dom_doc *doc, dom_node *parent, dom_node *child);
void      dom_remove(dom_node *node);
const char *dom_attr_get(const dom_doc *doc, const dom_node *node, const char *name);
bool      dom_attr_set(dom_doc *doc, dom_node *node, const char *name, const char *value);
const char *dom_text_content(const dom_doc *doc, dom_node *node); /* arena copy */

/* Tag helpers with the HTML semantics the layout engine needs. */
bool dom_tag_is(const dom_node *n, const char *tag);
bool dom_is_block_tag(const dom_node *n);

/* Depth-first traversal; return false from `fn` to stop. */
typedef bool (*dom_visit_fn)(dom_doc *doc, dom_node *node, void *arg);
void dom_walk(dom_doc *doc, dom_node *root, dom_visit_fn fn, void *arg);

/* Decode UTF-8 + HTML character references into a fresh arena string.
 * Unknown named references are left verbatim, numeric ones become UTF-8. */
char *dom_decode_entities(dom_doc *doc, const char *s, size_t len);

/* Parser and DOM tests: implied tags, raw text, entities, attributes,
 * malformed nesting and deep-recursion rejection. */
int dom_selftest(char *detail, size_t cap);

#endif /* SPIRAL_DOM_H */
