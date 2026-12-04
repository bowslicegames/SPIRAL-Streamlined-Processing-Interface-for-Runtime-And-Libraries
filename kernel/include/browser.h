/* Spiral - the graphical browser
 *
 * One browser object owns three tabs, each with its own DOM, style, box tree
 * and scroll position.  Navigation is a real HTTP/1.1 request over the
 * kernel's TCP stack, with TLS 1.3/1.2 when the URL is https, redirects,
 * cookies, gzip content coding and subresource loading (stylesheets and
 * images) before the page is laid out and painted.
 *
 * The browser never trusts the page: parsing is bounded by fixed arenas,
 * scripts are not executed, downloads are written to a fixed directory and
 * page memory is freed when a tab closes.
 */
#ifndef SPIRAL_BROWSER_H
#define SPIRAL_BROWSER_H

#include "kernel.h"
#include "layout.h"

#define BROWSER_TABS 3
#define BROWSER_VIEWPORT_MAX 1280

typedef struct browser browser_t;

typedef struct {
    char url[256];
    char title[128];
    char status[160];
    char cipher[48];
    bool loading, failed, secure, can_back, can_fwd, find_open;
    int  tabs, active, zoom, scroll, content_h, viewport_w, viewport_h;
    int  find_pos, find_total;
    int  marks, downloads;
    char tab_title[BROWSER_TABS][56];
} browser_view_t;

browser_t        *browser_new(void);
void              browser_destroy(browser_t *b);
void              browser_set_viewport(browser_t *b, int w, int h);
void              browser_set_pump(browser_t *b, void (*pump)(void *), void *ctx);

/* Navigation.  `input` may be a URL or a search phrase. */
void browser_go(browser_t *b, const char *input);
void browser_back(browser_t *b);
void browser_forward(browser_t *b);
void browser_reload(browser_t *b);
void browser_stop(browser_t *b);
void browser_home(browser_t *b);
void browser_new_tab(browser_t *b);
void browser_close_tab(browser_t *b);
void browser_select_tab(browser_t *b, int idx);

/* Content interaction, in viewport-local pixels. */
void browser_click(browser_t *b, int x, int y);
void browser_wheel(browser_t *b, int delta);
void browser_key(browser_t *b, const in_event *ev);
void browser_type(browser_t *b, char c);
void browser_scroll_to(browser_t *b, int y);
void browser_zoom(browser_t *b, int step);
void browser_paint(browser_t *b, int x, int y, int w, int h);

/* Find in page. */
void browser_find_open(browser_t *b, bool open);
void browser_find_set(browser_t *b, const char *needle);
void browser_find_next(browser_t *b);
const char *browser_find_text(browser_t *b);

/* Bookmarks, history and downloads. */
bool browser_bookmarked(browser_t *b);
void browser_toggle_bookmark(browser_t *b);
int  browser_mark_count(browser_t *b);
const char *browser_mark_title(browser_t *b, int i);
void browser_open_mark(browser_t *b, int i);
void browser_download(browser_t *b);
const char *browser_download_name(browser_t *b, int i);
int  browser_download_count(browser_t *b);

/* Load HTML directly (start page and error pages); no network. */
void browser_load_local(browser_t *b, const char *html, const char *label);

const browser_view_t *browser_view(browser_t *b);
bool browser_busy(browser_t *b);

/* Parsing helpers exposed for the kernel self-test. */
int browser_selftest(char *detail, size_t cap);

#endif /* SPIRAL_BROWSER_H */
