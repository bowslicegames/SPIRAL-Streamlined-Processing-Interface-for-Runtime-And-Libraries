/* Spiral - desktop environment
 *
 * Design constraints, in order:
 *
 *   1. Minimum resources.  There is no back buffer: the compositor draws
 *      straight into the linear framebuffer and repaints only dirty
 *      rectangles.  A moving cursor costs one 16x20 block save/restore, not a
 *      frame.  Static state is the terminal grid (2 x 128 x 128 bytes), the
 *      file list and the editor buffer.
 *   2. One input model.  Mouse, keyboard and touch all arrive as in_pointer /
 *      in_event records, so a widget does not know which device clicked it.
 *   3. Cooperative in the kernel.  User processes are timer-preempted, but a
 *      long kernel/desktop command holds the CPU; the compositor is pumped
 *      from the output path, so the screen keeps updating while output is
 *      produced.
 *
 * Windows: terminal, files, editor, system monitor, sections, network,
 * browser and settings.  The launcher (taskbar APPS button) is the same registry the `app`
 * command uses, so a package installed from the shell appears in the grid
 * immediately.  Network and Browser add their own fixed buffers for address
 * fields, socket rows, the page text and link table.
 */
#include "desktop.h"
#include "gfx.h"
#include "subsys.h"
#include "shell.h"
#include "proc.h"
#include "compat.h"
#include "store.h"
#include "installer.h"
#include "block.h"
#include "apps.h"
#include "ata.h"
#include "net.h"
#include "firewall.h"
#include "browser.h"

#define PANEL_H    40
#define TITLE_H    30
#define TERM_LINES 128
#define TERM_COLS  128
#define TERM_LH    10
#define DIRTY_MAX  12
#define CUR_W      16
#define CUR_H      20
#define RESIZE_BAND 8          /* edge/corner grab band, in pixels */
#define TITLE_BTN   20         /* title button hit box */
#define GRIP        14         /* bottom-right resize grip */
#define SETTINGS_PATH "/home/user/.config/desktop.conf"

/* palette */
#define C_WALL_TOP 0x070c15
#define C_WALL_BOT 0x142034
#define C_PANEL    0x0a0f18
#define C_BORDER   0x26344a
#define C_BORDER_F 0x3c5876
#define C_CARD     0x101826
#define C_TITLE    0x131d2c
#define C_TITLEF   0x1b2b40
#define C_TEXT     0xe4ecf6
#define C_DIM      0x8394a8
#define C_MUTED    0x55657a
#define C_ACCENT   0x62c9f5
#define C_ACCENT2  0x8b7cf6
#define C_OK       0x56d68b
#define C_WARN     0xf0c060
#define C_ERR      0xf07178
#define C_TERM     0x080d14
#define C_BTN      0x1b2635
#define C_BTNH     0x2a3c54
#define C_TOAST    0x1b2a3d

enum { W_TERM = 0, W_FILES, W_EDITOR, W_SYS, W_SECTIONS, W_NET, W_BROWSER,
       W_SETTINGS, W_COUNT };

typedef struct { int x, y, w, h; } rect_t;

typedef struct {
    const char *id;
    const char *title;
    int x, y, w, h;
    int rx, ry, rw, rh;         /* restore rect for maximize */
    bool open;
    bool maximized;
    int scroll;
    bool minimized;
    int min_w, min_h;
} window_t;

typedef struct {
    char    text[TERM_LINES][TERM_COLS];
    uint8_t color[TERM_LINES][TERM_COLS];
    int     line;
    int     col;
    int     cols, rows;
    char    input[TERM_COLS];
    int     ilen, icur;
    int     hist_pos;
    uint8_t cur_color;
    bool    bold;
    int     an_state, an_n, an_cur;
    bool    an_have;
    int     an_val[4];
} term_t;

static bool      ready;
static window_t  wins[W_COUNT];
static int       zorder[W_COUNT];
static int       zcount;
static int       focus = W_TERM;
static int       sw, sh;
static rect_t    dirty[DIRTY_MAX];
static int       ndirty;
static bool      full_dirty;
static bool      osk_open;
static bool      osk_shift;
static uint64_t  frame_count, pixel_count;
static int       drag_win = -1, drag_dx, drag_dy;
static rect_t    drag_origin;   /* rect before a title drag, for a snap */
static int       resize_win = -1, resize_edges;
static int       resize_start_x, resize_start_y;
static rect_t    resize_base;
static int       snap_preview;     /* 1 left half, 2 right half, 3 maximized */
static int       cursor_kind;      /* 0 arrow, 1 horizontal, 2 vertical, 3/4 diagonal */
static bool      in_command;
static int       want_x, want_y;
static int       cursor_x, cursor_y;
static bool      cursor_on;
static uint8_t   cursor_bg[CUR_W * CUR_H * 4];
static bool      snap_enabled = true;
static bool      settings_persist = true;   /* off while the self-test clicks */
static int       settings_saved = -1;       /* -1 none yet, 0 failed, 1 saved */
static int       hover_win = -1, hover_part;
static uint64_t  last_clock, last_sys, last_blink, net_seen_ms;
static char      clock_text[16] = "00:00";
static char      date_text[16] = "0000-00-00";
static char      uptime_text[20] = "up 0s";
static term_t    term;
static bool      term_ready;

static bool      launcher_open;
static char      launcher_query[28];
static int       launcher_sel;

/* taskbar geometry, rebuilt by panel_layout() */
static rect_t    apps_btn, kbd_btn, set_btn, clock_rect, disk_rect;
static rect_t    win_btn[W_COUNT];

/* settings window rows */
static rect_t    set_touch_btn, set_osk_btn, set_snap_btn, set_reset_btn;

/* files app */
static char      files_path[256] = "/home/user";
static fs_node  *files_list[96];
static int       files_count, files_sel, files_scroll, files_rows;
static rect_t    files_up_btn, files_home_btn, files_new_btn;
static rect_t    files_mkdir_btn, files_del_btn, files_install_btn, files_rename_btn;
static rect_t    files_copy_btn, files_cut_btn, files_paste_btn;
static bool      files_rename_active;
static char      files_rename_buf[FS_NAME_MAX];
static char      files_clip[256];
static bool      files_clip_cut;

/* editor */
static char      editor_path[256];
static char      editor_buf[16384];
static size_t    editor_len;
static int       editor_cursor, editor_scroll, editor_rows, editor_cols;
static bool      editor_modified;
static rect_t    editor_save_btn, editor_new_btn;

/* toasts */
static char      toast_msg[96];
static uint64_t  toast_until;
static bool      toast_active;
static rect_t    toast_rect;
static rect_t    sys_reboot_btn, sys_power_btn;

static void toast(const char *msg);
static void open_window(int idx);
static void panel_layout(void);
static void dirty_win(const window_t *w);
static void launcher_build(void);
static bool ui_hit(rect_t r, int x, int y);
static void net_button(rect_t r, const char *label, uint32_t color);
static void net_field_draw(rect_t r, const char *text, bool active);
static void layout(void);
static void reset_window_layout(void);
static void settings_save(void);

/* on-screen keyboard geometry (drawn last, above every window) */
typedef struct { int x, y, w, h; char ch; const char *label; int code; } osk_key_t;
static int  osk_layout(osk_key_t *keys, int *x, int *y, int *w, int *h);
static bool osk_hit(int px, int py);
static void draw_osk(void);

static const uint32_t ansi_pal[16] = {
    0x080d14, 0xf07178, 0x56d68b, 0xf0c060, 0x6ea8fe, 0xc792ea, 0x56c8d8, 0xc8d3de,
    0x6b7a8c, 0xff9494, 0x8fe8b0, 0xffd48a, 0x9dc4ff, 0xdcb2ff, 0x8ee8f8, 0xffffff,
};

void desktop_present(void);
void rtc_now(int *hh, int *mm, int *ss);

/* ---------------------------------------------------------------- dirty */

static void dirty_full(void) { full_dirty = true; ndirty = 0; }

static void dirty_add(int x, int y, int w, int h) {
    if (!ready || w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return;
    if (w > sw - 8 || h > sh - 8 || ndirty >= DIRTY_MAX) { dirty_full(); return; }
    dirty[ndirty].x = x; dirty[ndirty].y = y;
    dirty[ndirty].w = w; dirty[ndirty].h = h;
    ndirty++;
}

static void dirty_win(const window_t *w) {
    dirty_add(w->x - 2, w->y - 2, w->w + 12, w->h + 14);
}

/* Bring a window to the top of the stacking order, adding it if needed. */
static void raise_window(int idx) {
    if (idx < 0 || idx >= W_COUNT) return;
    for (int i = 0; i < zcount; i++) {
        if (zorder[i] == idx) {
            memmove(zorder + i, zorder + i + 1,
                    (size_t)(zcount - i - 1) * sizeof zorder[0]);
            zcount--;
            break;
        }
    }
    if (zcount < W_COUNT) zorder[zcount++] = idx;
}

/* -------------------------------------------------------------- settings */

/* One "key<TAB>0|1" line.  Kept pure so the self-test can prove the parser
 * without touching /home. */
static bool settings_parse_line(const char *line, bool *touch, bool *snap, bool *osk) {
    bool *dst = NULL;
    const char *p = NULL;
    if (!strncmp(line, "touch\t", 6)) { p = line + 6; dst = touch; }
    else if (!strncmp(line, "snap\t", 5)) { p = line + 5; dst = snap; }
    else if (!strncmp(line, "osk\t", 4)) { p = line + 4; dst = osk; }
    else return false;
    if (*p != '0' && *p != '1') return false;
    *dst = *p == '1';
    return true;
}

static void settings_save(void) {
    if (!settings_persist) return;
    settings_saved = false;
    if (fs_mkdir_p("/home/user/.config") < 0 && !fs_lookup("/home/user/.config"))
        return;
    fs_node *f = fs_lookup(SETTINGS_PATH);
    if (!f && fs_create(SETTINGS_PATH, &f) < 0) return;
    if (!f) return;
    fs_truncate(f);
    char buf[96];
    ksnprintf(buf, sizeof buf, "touch\t%d\nsnap\t%d\nosk\t%d\n",
              input_touch_enabled() ? 1 : 0, snap_enabled ? 1 : 0, osk_open ? 1 : 0);
    ssize_t n = fs_write(f, 0, buf, strlen(buf));
    settings_saved = n == (ssize_t)strlen(buf) ? 1 : 0;
}

/* Loaded once, when the desktop section first starts.  A missing file keeps
 * the defaults (touch on, snapping on, keyboard hidden). */
static void settings_load(void) {
    bool touch = true, snap = true, osk = false;
    fs_node *f = fs_lookup(SETTINGS_PATH);
    if (f && f->type == FS_FILE && f->size) {
        char buf[256];
        size_t want = f->size < sizeof buf - 1 ? f->size : sizeof buf - 1;
        ssize_t n = fs_read(f, 0, buf, want);
        if (n > 0) {
            buf[n] = 0;
            char *line = buf;
            while (line && *line) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = 0;
                settings_parse_line(line, &touch, &snap, &osk);
                if (!nl) break;
                line = nl + 1;
            }
        }
    }
    snap_enabled = snap;
    osk_open = osk;
    input_set_touch_enabled(touch);
}

static void set_osk(bool on) {
    if (osk_open == on) return;
    osk_open = on;
    settings_save();
    dirty_full();
}

/* --------------------------------------------------------------- drawing */

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

/* ------------------------------------------------------------- resizing */

#define EDGE_LEFT   1
#define EDGE_RIGHT  2
#define EDGE_TOP    4
#define EDGE_BOTTOM 8

/* Which border of `w` is under the pointer?  An 8 px band inside the frame
 * (plus the 2 px outside) is the hit area, and corners report two edges. */
static int win_edge_at(const window_t *w, int x, int y) {
    if (x < w->x - 2 || x > w->x + w->w + 2 || y < w->y - 2 || y > w->y + w->h + 2)
        return 0;
    int e = 0;
    if (x <= w->x + RESIZE_BAND) e |= EDGE_LEFT;
    else if (x >= w->x + w->w - RESIZE_BAND - 1) e |= EDGE_RIGHT;
    if (y <= w->y + RESIZE_BAND) e |= EDGE_TOP;
    else if (y >= w->y + w->h - RESIZE_BAND - 1) e |= EDGE_BOTTOM;
    return e;
}

/* Title bar buttons, left to right: minimise, maximise, close.  The same
 * rectangles drive drawing, hover and hit testing, so they cannot drift. */
static void title_button_rects(const window_t *w, rect_t out[3]) {
    int y = w->y + (TITLE_H - TITLE_BTN) / 2;
    int x = w->x + w->w - 8 - TITLE_BTN;
    out[0] = (rect_t){ x - 48, y, TITLE_BTN, TITLE_BTN };
    out[1] = (rect_t){ x - 24, y, TITLE_BTN, TITLE_BTN };
    out[2] = (rect_t){ x, y, TITLE_BTN, TITLE_BTN };
}

/* 1 minimise, 2 maximise, 3 close, 0 elsewhere. */
static int title_button_at(const window_t *w, int x, int y) {
    rect_t b[3];
    title_button_rects(w, b);
    for (int i = 0; i < 3; i++) if (ui_hit(b[i], x, y)) return i + 1;
    return 0;
}

static bool grip_hit(const window_t *w, int x, int y) {
    return x >= w->x + w->w - GRIP - 6 && y >= w->y + w->h - GRIP - 6 &&
           x < w->x + w->w && y < w->y + w->h;
}

/* Tile targets: 1 left half, 2 right half, 3 whole work area. */
static void snap_rect(int which, int min_w, rect_t *out) {
    int x = 8, y = 8, w = sw - 16, h = sh - PANEL_H - 16;
    if (which == 1 || which == 2) {
        w = sw / 2 - 12;
        if (w < min_w) w = min_w;
        if (w > sw - 16) w = sw - 16;
        x = which == 1 ? 8 : sw - 8 - w;
    }
    if (h < 80) h = 80;
    out->x = x; out->y = y; out->w = w; out->h = h;
}

/* Apply a tile target and remember the pre-tile rectangle.  Without this a
 * full-screen snap would mark the window maximised with rx/ry/rw/rh still
 * zero, and the next drag would restore it to full size instead of back to
 * the size it had before it was snapped. */
static void apply_snap(window_t *w, int target, const rect_t *from) {
    rect_t r;
    snap_rect(target, w->min_w, &r);
    /* The window has already followed the pointer to the drop point, so a
     * title drag passes the rectangle captured before the drag started. */
    if (from) {
        w->rx = from->x; w->ry = from->y; w->rw = from->w; w->rh = from->h;
    } else {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
    }
    w->x = r.x; w->y = r.y; w->w = r.w; w->h = r.h;
    w->maximized = target == 3;
}

/* Undo a maximised (or full-screen-snapped) window, either back at its
 * stored position or under the pointer that is about to drag it.  The
 * proportion of the title bar under the pointer is preserved so the window
 * does not jump when the drag starts. */
static void restore_from_maximized(window_t *w, bool under_pointer, int px, int py) {
    if (!w->maximized) return;
    int rw = w->rw > 0 ? w->rw : w->w;
    int rh = w->rh > 0 ? w->rh : w->h;
    if (rw > sw) rw = sw;
    if (rh > sh - PANEL_H - 4) rh = sh - PANEL_H - 4;
    int x = w->rx, y = w->ry;
    if (under_pointer) {
        int ow = w->w > 0 ? w->w : 1;
        int oh = w->h > 0 ? w->h : 1;
        int relx = (int)((long)(px - w->x) * rw / ow);
        int rely = (int)((long)(py - w->y) * rh / oh);
        if (relx < 0) relx = 0;
        if (relx > rw - 80) relx = rw > 80 ? rw - 80 : 0;
        if (rely < 0) rely = 0;
        if (rely > TITLE_H - 6) rely = TITLE_H - 6;
        x = px - relx;
        y = py - rely;
    }
    if (x > sw - rw) x = sw - rw;
    if (x < 0) x = 0;
    if (y > sh - PANEL_H - rh) y = sh - PANEL_H - rh;
    if (y < 4) y = 4;
    w->x = x; w->y = y; w->w = rw; w->h = rh;
    w->maximized = false;
}

/* A resize that starts on a maximised border picks the restored window's
 * nearest edge instead of always snapping to the bottom-right corner. */
static int nearest_edge(const window_t *w, int x, int y, int orig) {
    int e = 0;
    if (orig & (EDGE_LEFT | EDGE_RIGHT)) {
        int dl = x - w->x; if (dl < 0) dl = -dl;
        int dr = w->x + w->w - x; if (dr < 0) dr = -dr;
        e |= dl <= dr ? EDGE_LEFT : EDGE_RIGHT;
    }
    if (orig & (EDGE_TOP | EDGE_BOTTOM)) {
        int dt = y - w->y; if (dt < 0) dt = -dt;
        int db = w->y + w->h - y; if (db < 0) db = -db;
        e |= dt <= db ? EDGE_TOP : EDGE_BOTTOM;
    }
    return e ? e : (EDGE_RIGHT | EDGE_BOTTOM);
}

/* Pure geometry so the self-test can prove every edge and corner rule. */
static void resize_calc(int edges, int dx, int dy, int minw, int minh,
                        const rect_t *base, rect_t *out) {
    int x = base->x, y = base->y, w = base->w, h = base->h;
    if (edges & EDGE_LEFT) {
        int nx = base->x + dx;
        int nw = base->w - dx;
        if (nw < minw) { nw = minw; nx = base->x + base->w - minw; }
        x = nx; w = nw;
    }
    if (edges & EDGE_RIGHT) {
        w = base->w + dx;
        if (w < minw) w = minw;
    }
    if (edges & EDGE_TOP) {
        int ny = base->y + dy;
        int nh = base->h - dy;
        if (nh < minh) { nh = minh; ny = base->y + base->h - minh; }
        y = ny; h = nh;
    }
    if (edges & EDGE_BOTTOM) {
        h = base->h + dy;
        if (h < minh) h = minh;
    }
    /* Keep the window on the screen: shrink rather than slide off the left
     * or top edge, and never grow past the work area. */
    if (x < 0) { w += x; x = 0; }
    if (y < 4) { h += y - 4; y = 4; }
    if (w < minw) w = minw;
    if (h < minh) h = minh;
    if (x + w > sw) w = sw - x;
    if (y + h > sh - PANEL_H) h = sh - PANEL_H - y;
    if (w > sw) w = sw;
    out->x = x; out->y = y; out->w = w; out->h = h;
}

/* One mapping for hover and for an active resize, so the arrow keeps
 * matching the edge being dragged as the window grows under the pointer. */
static int edge_cursor_kind(int e) {
    if (!e) return 0;
    if ((e & (EDGE_LEFT | EDGE_RIGHT)) && (e & (EDGE_TOP | EDGE_BOTTOM)))
        return (((e & EDGE_LEFT) && (e & EDGE_TOP)) ||
                ((e & EDGE_RIGHT) && (e & EDGE_BOTTOM))) ? 3 : 4;
    if (e & (EDGE_LEFT | EDGE_RIGHT)) return 1;
    return 2;
}

static void resize_apply(int px, int py) {
    if (resize_win < 0) return;
    cursor_kind = edge_cursor_kind(resize_edges);
    window_t *w = &wins[resize_win];
    rect_t r;
    int minw = w->min_w > 0 ? w->min_w : 260;
    int minh = w->min_h > 0 ? w->min_h : 160;
    resize_calc(resize_edges, px - resize_start_x, py - resize_start_y,
                minw, minh, &resize_base, &r);
    if (r.x == w->x && r.y == w->y && r.w == w->w && r.h == w->h) return;
    dirty_win(w);
    w->x = r.x; w->y = r.y; w->w = r.w; w->h = r.h;
    w->maximized = false;
    dirty_win(w);
    desktop_present();   /* repaint just the old + new window rectangles */
}

bool desktop_resize_selftest(void) {
    rect_t base = { 100, 100, 400, 300 }, o;
    int save_w = sw, save_h = sh;
    sw = 1280;
    sh = 800;                      /* a work area independent of the boot display */
    bool ok = true;
    resize_calc(EDGE_RIGHT, 50, 0, 200, 120, &base, &o);
    ok = ok && o.x == 100 && o.w == 450 && o.h == 300;
    resize_calc(EDGE_LEFT, -50, 0, 200, 120, &base, &o);
    ok = ok && o.x == 50 && o.w == 450;
    resize_calc(EDGE_LEFT, 500, 0, 200, 120, &base, &o);
    ok = ok && o.w == 200 && o.x == 300;
    resize_calc(EDGE_BOTTOM, 0, 40, 200, 120, &base, &o);
    ok = ok && o.h == 340;
    resize_calc(EDGE_TOP, 0, 40, 200, 120, &base, &o);
    ok = ok && o.y == 140 && o.h == 260;
    resize_calc(EDGE_RIGHT | EDGE_BOTTOM, 20, 30, 200, 120, &base, &o);
    ok = ok && o.w == 420 && o.h == 330;
    resize_calc(EDGE_LEFT | EDGE_TOP, -30, -20, 200, 120, &base, &o);
    ok = ok && o.x == 70 && o.y == 80 && o.w == 430 && o.h == 320;
    /* Dragging the left edge past the screen edge must clamp to x=0 and
     * shrink the window by exactly the part that left the screen. */
    resize_calc(EDGE_LEFT, -150, 0, 200, 120, &base, &o);
    ok = ok && o.x == 0 && o.w == 500;
    /* Growing past the right and bottom work-area edges is clamped. */
    resize_calc(EDGE_RIGHT, 1000, 0, 200, 120, &base, &o);
    ok = ok && o.w == sw - base.x;
    resize_calc(EDGE_BOTTOM, 0, 1000, 200, 120, &base, &o);
    ok = ok && o.h == sh - PANEL_H - base.y;
    /* A tiny work area wins over the per-window minimum. */
    sw = 320;
    sh = 240;
    base = (rect_t){ 10, 10, 300, 220 };
    resize_calc(EDGE_RIGHT | EDGE_BOTTOM, -500, -500, 340, 260, &base, &o);
    ok = ok && o.w == 310 && o.h == sh - PANEL_H - 10 && o.x == 10 && o.y == 10;
    sw = 1280;
    sh = 800;

    /* Title buttons and the grip are hit-tested from one shared geometry. */
    window_t probe = { .id = "probe", .title = "Probe", .x = 100, .y = 100,
                       .w = 400, .h = 300, .open = true };
    rect_t tb[3];
    title_button_rects(&probe, tb);
    ok = ok && title_button_at(&probe, tb[0].x + 2, tb[0].y + 2) == 1;
    ok = ok && title_button_at(&probe, tb[1].x + 2, tb[1].y + 2) == 2;
    ok = ok && title_button_at(&probe, tb[2].x + 2, tb[2].y + 2) == 3;
    ok = ok && title_button_at(&probe, 150, 150) == 0;
    ok = ok && grip_hit(&probe, 495, 395) && !grip_hit(&probe, 300, 300);
    ok = ok && edge_cursor_kind(0) == 0 && edge_cursor_kind(EDGE_RIGHT) == 1 &&
         edge_cursor_kind(EDGE_TOP) == 2 &&
         edge_cursor_kind(EDGE_RIGHT | EDGE_BOTTOM) == 3 &&
         edge_cursor_kind(EDGE_LEFT | EDGE_BOTTOM) == 4;

    /* Snap tiles leave an 8 px gap and use the whole work area. */
    rect_t sr;
    snap_rect(1, 300, &sr);
    ok = ok && sr.x == 8 && sr.w == sw / 2 - 12;
    snap_rect(2, 300, &sr);
    ok = ok && sr.x == sw / 2 + 4 && sr.w == sw / 2 - 12;
    snap_rect(3, 300, &sr);
    ok = ok && sr.x == 8 && sr.w == sw - 16 && sr.h == sh - PANEL_H - 16;

    /* A full snap keeps the pre-snap rectangle for the next drag. */
    window_t snapw = { .x = 4, .y = 4, .w = 420, .h = 310,
                       .min_w = 260, .min_h = 160 };
    rect_t origin = { 100, 90, 420, 310 };
    apply_snap(&snapw, 3, &origin);
    ok = ok && snapw.maximized && snapw.rx == 100 && snapw.ry == 90 &&
         snapw.rw == 420 && snapw.rh == 310 && snapw.x == 8 && snapw.w == sw - 16;

    /* The right cluster keeps KBD and SET on a 640 px frame, and eight open
     * windows must not push a pill under it (the extra one gets no pill). */
    bool save_open[W_COUNT];
    for (int i = 0; i < W_COUNT; i++) { save_open[i] = wins[i].open; wins[i].open = true; }
    sw = 640; sh = 480;
    panel_layout();
    int shown = 0;
    bool pills_inside = true;
    for (int i = 0; i < W_COUNT; i++) {
        if (win_btn[i].w <= 0) continue;
        shown++;
        if (win_btn[i].x < apps_btn.x + apps_btn.w ||
            win_btn[i].x + win_btn[i].w > kbd_btn.x)
            pills_inside = false;
    }
    ok = ok && kbd_btn.x >= apps_btn.x + apps_btn.w &&
         set_btn.x >= kbd_btn.x + kbd_btn.w &&
         clock_rect.x >= set_btn.x + set_btn.w &&
         clock_rect.x + clock_rect.w <= sw &&
         pills_inside && shown > 0 && shown < W_COUNT;
    for (int i = 0; i < W_COUNT; i++) wins[i].open = save_open[i];
    sw = 1280; sh = 800;
    panel_layout();

    /* The settings file parser accepts only the known keys and values. */
    bool touch = true, snap = true, osk = false;
    ok = ok && settings_parse_line("touch\t0", &touch, &snap, &osk) && !touch;
    ok = ok && settings_parse_line("snap\t0", &touch, &snap, &osk) && !snap;
    ok = ok && settings_parse_line("osk\t1", &touch, &snap, &osk) && osk;
    ok = ok && !settings_parse_line("unknown\t1", &touch, &snap, &osk);
    ok = ok && !settings_parse_line("touch\t2", &touch, &snap, &osk);

    /* The manual touchscreen switch round-trips through the input layer. */
    bool had_touch = input_touch_enabled();
    input_set_touch_enabled(false);
    ok = ok && !input_touch_enabled();
    input_set_touch_enabled(had_touch);
    ok = ok && input_touch_enabled() == had_touch;

    sw = save_w;
    sh = save_h;
    panel_layout();   /* the 640 px probe must not leave its buttons behind */
    return ok;
}

static void fill_round(int x, int y, int w, int h, int r, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int i = 0; i < r; i++) {
        int inset = r - i - 1;
        gfx_hline(x + inset, y + i, w - 2 * inset, color);
        gfx_hline(x + inset, y + h - 1 - i, w - 2 * inset, color);
    }
    gfx_fill(x, y + r, w, h - 2 * r, color);
}

static void draw_wallpaper(void) {
    int h = sh - PANEL_H;
    for (int y = 0; y < h; y++) {
        int t = h > 1 ? y * 255 / (h - 1) : 0;
        int r = ((C_WALL_TOP >> 16) & 0xFF) * (255 - t) / 255 + ((C_WALL_BOT >> 16) & 0xFF) * t / 255;
        int g = ((C_WALL_TOP >> 8) & 0xFF) * (255 - t) / 255 + ((C_WALL_BOT >> 8) & 0xFF) * t / 255;
        int b = (C_WALL_TOP & 0xFF) * (255 - t) / 255 + (C_WALL_BOT & 0xFF) * t / 255;
        gfx_hline(0, y, sw, GFX_RGB(r, g, b));
    }
    int tw = gfx_text_width("SPIRAL", 4);
    gfx_text(sw - tw - 34, sh - PANEL_H - 56, "SPIRAL", 0x1a2940, 4);
    gfx_text(20, sh - PANEL_H - 24, "Spiral OS " SPIRAL_VERSION "  -  compatibility-first desktop",
             0x2c3d55, 1);
}

/* --------------------------------------------------------------- helpers */

static uint32_t icon_color(const char *key) {
    static const uint32_t pal[] = { 0x5ec8f2, 0x8b7cf6, 0x56d68b, 0xf0a050,
                                    0xe06c9c, 0x56c8d8, 0xb0d060, 0xd080f0 };
    uint32_t h = 2166136261u;
    for (const char *p = key; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return pal[h % ARRAY_LEN(pal)];
}

static void text_fit(int x, int y, const char *s, uint32_t color, int maxw) {
    char buf[80];
    size_t maxc = (size_t)(maxw / 8);
    if (maxc >= sizeof buf) maxc = sizeof buf - 1;
    size_t n = strlen(s);
    if (n > maxc) {
        n = maxc;
        if (n >= 2) { buf[n - 1] = '.'; buf[n - 2] = '.'; }
    }
    memcpy(buf, s, n);
    buf[n] = 0;
    gfx_text(x, y, buf, color, 1);
}

static void draw_square_icon(int x, int y, int size, uint32_t color, char glyph) {
    fill_round(x, y, size, size, 4, color);
    char s[2] = { glyph, 0 };
    gfx_text(x + (size - 8) / 2, y + (size - 8) / 2, s, 0x071018, 1);
}

static void draw_x_glyph(int x, int y, uint32_t color) {
    for (int i = 0; i < 6; i++) {
        gfx_put(x + i, y + i, color);
        gfx_put(x + 5 - i, y + i, color);
    }
}

/* --------------------------------------------------------------- terminal */

static void term_clear_line(int line) {
    memset(term.text[line], 0, TERM_COLS);
    memset(term.color[line], 7, TERM_COLS);
}

static int term_tlo = 1 << 30, term_thi = -1;
static uint64_t last_output_frame;

static void term_touch(int line) {
    if (line < 0) { term_tlo = -1; return; }
    if (term_tlo < 0) return;
    if (term_thi < 0) { term_tlo = term_thi = line; return; }
    if (line < term_tlo) term_tlo = line;
    else if (line > term_thi) term_thi = line;
}

static void term_dirty_flush(void) {
    window_t *w = &wins[W_TERM];
    int lo = term_tlo, hi = term_thi;
    term_tlo = 1 << 30;
    term_thi = -1;
    if (!ready || !w->open) return;
    if (lo < 0 || term.rows <= 0) { dirty_win(w); return; }
    if (term.line < lo) lo = term.line;
    if (term.line > hi) hi = term.line;
    int base = term.line - term.rows + 1;
    if (base < 0) base = 0;
    int a = lo - base, b = hi - base;
    if (a < 0) a = 0;
    if (b < a) return;
    if (b >= term.rows) { dirty_win(w); return; }
    int y = w->y + TITLE_H + 4 + a * TERM_LH;
    int h = (b - a + 1) * TERM_LH;
    dirty_add(w->x + 1, y - 2, w->w - 2, h + 4);
}

static void term_newline(void) {
    term.col = 0;
    term.line++;
    if (term.line >= TERM_LINES) {
        memmove(term.text[0], term.text[1], (TERM_LINES - 1) * TERM_COLS);
        memmove(term.color[0], term.color[1], (TERM_LINES - 1) * TERM_COLS);
        term.line = TERM_LINES - 1;
        term_tlo = -1;
    }
    term_clear_line(term.line);
    term_touch(term.line);
}

static void term_reset_grid(void) {
    memset(&term, 0, sizeof term);
    term.cur_color = 7;
    term.cols = 80;
    term.rows = 24;
    term_tlo = -1;
    term_thi = -1;
    for (int i = 0; i < TERM_LINES; i++) term_clear_line(i);
    term.line = 0;
    term.hist_pos = -1;
    term_ready = true;
}

static void term_put(char c) {
    if (!term_ready) return;
    if (term.col >= TERM_COLS) term_newline();
    term_touch(term.line);
    term.text[term.line][term.col] = c;
    term.color[term.line][term.col] = term.cur_color;
    term.col++;
}

static void sgr(void) {
    if (term.an_n == 0) { term.cur_color = 7; term.bold = false; return; }
    for (int i = 0; i < term.an_n; i++) {
        int p = term.an_val[i];
        if (p == 0) { term.cur_color = 7; term.bold = false; }
        else if (p == 1) term.bold = true;
        else if (p == 2 || p == 22) term.bold = false;
        else if (p >= 30 && p <= 37) term.cur_color = (uint8_t)(p - 30 + (term.bold ? 8 : 0));
        else if (p >= 90 && p <= 97) term.cur_color = (uint8_t)(p - 90 + 8);
        else if (p == 39) term.cur_color = 7;
    }
}

static void term_feed(char c) {
    if (!term_ready) return;
    switch (term.an_state) {
    case 0:
        if (c == 0x1B) { term.an_state = 1; return; }
        break;
    case 1:
        if (c == '[') {
            term.an_state = 2;
            term.an_n = 0; term.an_cur = 0; term.an_have = false;
        } else term.an_state = 0;
        return;
    case 2:
        if (c >= '0' && c <= '9') {
            term.an_cur = term.an_cur * 10 + (c - '0');
            term.an_have = true;
            return;
        }
        if (c == ';') {
            if (term.an_n < 4) term.an_val[term.an_n++] = term.an_have ? term.an_cur : 0;
            term.an_cur = 0; term.an_have = false;
            return;
        }
        if (term.an_have || term.an_n > 0)
            if (term.an_n < 4) term.an_val[term.an_n++] = term.an_have ? term.an_cur : 0;
        term.an_state = 0;
        if (c == 'm') {
            sgr();
        } else if (c == 'J') {
            int mode = term.an_n ? term.an_val[0] : 0;
            if (mode >= 2) {
                for (int i = 0; i < TERM_LINES; i++) term_clear_line(i);
                term.line = 0; term.col = 0;
                term_tlo = -1; term_thi = -1;
            }
        } else if (c == 'K') {
            term_touch(term.line);
            for (int i = term.col; i < TERM_COLS; i++) {
                term.text[term.line][i] = 0;
                term.color[term.line][i] = 7;
            }
        } else if (c == 'H') {
            term.line = 0; term.col = 0;
        }
        return;
    default:
        term.an_state = 0;
        return;
    }
    if (c == '\n') { term_newline(); return; }
    if (c == '\r') { term.col = 0; return; }
    if (c == '\b') { if (term.col > 0) term.col--; return; }
    if (c == '\t') {
        int next = (term.col + 8) & ~7;
        while (term.col < next) term_put(' ');
        return;
    }
    if ((unsigned char)c < 0x20) return;
    term_put(c);
}

void desktop_stream_write(void *ctx, const char *buf, size_t len) {
    (void)ctx;
    if (!term_ready || !ready) return;
    for (size_t i = 0; i < len; i++) term_feed(buf[i]);
    console_write(buf, len);
    term_dirty_flush();
    if (in_command) {
        uint64_t now = arch_ticks_ms();
        if (now - last_output_frame >= 16) {
            last_output_frame = now;
            desktop_present();
        }
    }
}

stream_t *desktop_terminal_stream(void) {
    static stream_t *s;
    if (!s) s = stream_for_window(NULL);
    return s;
}

static void term_text(const char *s) {
    if (!term_ready) return;
    for (const char *p = s; *p; p++) term_feed(*p);
}

static void term_serial_echo(bool newline) {
    if (!ready || !term_ready) return;
    char p[320];
    shell_prompt(p, sizeof p);
    console_write("\r\033[K", 4);
    console_write(p, strlen(p));
    if (term.ilen > 0) console_write(term.input, (size_t)term.ilen);
    if (newline) console_write("\n", 1);
}

static void term_prompt(void) {
    char p[320];
    shell_prompt(p, sizeof p);
    term_text(p);
    if (ready && term_ready) console_write(p, strlen(p));
}

static void term_execute(void) {
    if (term.ilen == 0) {
        term_newline();
        if (ready && term_ready) console_write("\n", 1);
        term_prompt();
        term_dirty_flush();
        return;
    }
    char line[TERM_COLS + 1];
    int len = term.ilen;
    if (len < 0) len = 0;
    if (len >= TERM_COLS) len = TERM_COLS - 1;
    for (int i = 0; i < len; i++) line[i] = term.input[i];
    line[len] = 0;

    term_serial_echo(true);
    for (int i = 0; i < len; i++) term_feed(term.input[i]);
    term_newline();
    term.input[0] = 0;
    term.ilen = term.icur = 0;
    term.hist_pos = -1;

    shell_history_add(line);
    in_command = true;
    shell_exec_line(line, stream_null(), desktop_terminal_stream(), desktop_terminal_stream());
    in_command = false;
    term_prompt();
    term_dirty_flush();
}

static void term_key(const in_event *ev) {
    bool echo_line = true;
    switch (ev->type) {
    case IN_CHAR:
        if (term.ilen + 1 >= TERM_COLS) break;
        if (term.icur == term.ilen) {
            term.input[term.ilen++] = ev->ch;
            term.icur = term.ilen;
            term.input[term.ilen] = 0;
        } else {
            memmove(term.input + term.icur + 1, term.input + term.icur,
                    (size_t)(term.ilen - term.icur) + 1);
            term.input[term.icur] = ev->ch;
            term.ilen++;
            term.icur++;
        }
        break;
    case IN_ENTER:
        echo_line = false;
        term_execute();
        break;
    case IN_BACKSPACE:
        if (term.icur > 0) {
            memmove(term.input + term.icur - 1, term.input + term.icur,
                    (size_t)(term.ilen - term.icur) + 1);
            term.icur--; term.ilen--;
        }
        break;
    case IN_DELETE:
        if (term.icur < term.ilen) {
            memmove(term.input + term.icur, term.input + term.icur + 1,
                    (size_t)(term.ilen - term.icur));
            term.ilen--;
        }
        break;
    case IN_LEFT:  if (term.icur > 0) term.icur--; break;
    case IN_RIGHT: if (term.icur < term.ilen) term.icur++; break;
    case IN_HOME:  term.icur = 0; break;
    case IN_END:   term.icur = term.ilen; break;
    case IN_UP: {
        int n = shell_history_count();
        if (n > 0 && term.hist_pos < n - 1) {
            term.hist_pos++;
            const char *h = shell_history_line(n - 1 - term.hist_pos);
            strncpy(term.input, h, TERM_COLS - 1);
            term.input[TERM_COLS - 1] = 0;
            term.ilen = term.icur = (int)strlen(term.input);
        }
        break;
    }
    case IN_DOWN:
        if (term.hist_pos > 0) {
            term.hist_pos--;
            const char *h = shell_history_line(shell_history_count() - 1 - term.hist_pos);
            strncpy(term.input, h, TERM_COLS - 1);
            term.input[TERM_COLS - 1] = 0;
            term.ilen = term.icur = (int)strlen(term.input);
        } else if (term.hist_pos == 0) {
            term.hist_pos = -1;
            term.ilen = term.icur = 0;
            term.input[0] = 0;
        }
        break;
    case IN_CTRL_C:
        term.ilen = term.icur = 0;
        term.input[0] = 0;
        term_text("^C\n");
        if (ready && term_ready) console_write("^C\n", 3);
        term_prompt();
        input_clear_ctrl_c();
        break;
    case IN_CTRL_L:
        for (int i = 0; i < TERM_LINES; i++) term_clear_line(i);
        term.line = 0; term.col = 0;
        term_tlo = -1;
        if (ready && term_ready) console_write("\033[2J\033[H", 7);
        term_prompt();
        break;
    default:
        break;
    }
    if (echo_line) term_serial_echo(false);
    term_dirty_flush();
}

static void draw_term(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_TERM);

    int cols = (cw - 14) / 8;
    if (cols > TERM_COLS) cols = TERM_COLS;
    if (cols < 8) cols = 8;
    int rows = (ch - 8) / TERM_LH;
    if (rows < 2) rows = 2;
    term.cols = cols;
    term.rows = rows;

    int start = term.line - rows + 1;
    if (start < 0) start = 0;

    for (int r = 0; r < rows; r++) {
        int li = start + r;
        if (li > term.line) break;
        int y = cy + 4 + r * TERM_LH;
        int limit = (li == term.line) ? term.col : cols;
        if (limit > cols) limit = cols;
        for (int c = 0; c < limit; c++) {
            char ch2 = term.text[li][c];
            if (!ch2) continue;
            char s[2] = { ch2, 0 };
            gfx_text(cx + 7 + c * 8, y, s, ansi_pal[term.color[li][c] & 15], 1);
        }
        if (li == term.line) {
            int ic = term.col;
            for (int i = 0; i < term.ilen && ic < cols; i++, ic++) {
                char s[2] = { term.input[i], 0 };
                gfx_text(cx + 7 + ic * 8, y, s, C_TEXT, 1);
            }
            if (!in_command && w->open && focus == W_TERM &&
                ((arch_ticks_ms() / 500) & 1)) {
                int b = term.col + term.icur;
                if (b < cols) gfx_fill(cx + 7 + b * 8, y, 6, 8, 0xb9c7d6);
            }
        }
    }
}

/* ---------------------------------------------------------------- files */

static int name_cmp(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return ca < cb ? -1 : 1;
        a++; b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

static void files_rebuild(void) {
    fs_node *dir = fs_resolve(fs_root(), files_path);
    if (!dir || dir->type != FS_DIR) {
        strcpy(files_path, "/");
        dir = fs_root();
    }
    files_count = 0;
    for (fs_node *c = dir->children; c && files_count < (int)ARRAY_LEN(files_list); c = c->next)
        files_list[files_count++] = c;

    for (int i = 1; i < files_count; i++) {
        fs_node *key = files_list[i];
        int j = i - 1;
        while (j >= 0) {
            fs_node *a = files_list[j];
            bool a_dir = a->type == FS_DIR, k_dir = key->type == FS_DIR;
            int cmp;
            if (a_dir != k_dir) cmp = a_dir ? -1 : 1;
            else cmp = name_cmp(a->name, key->name);
            if (cmp <= 0) break;
            files_list[j + 1] = a;
            j--;
        }
        files_list[j + 1] = key;
    }
    files_sel = 0;
    files_scroll = 0;
}

static void files_set_path(const char *path) {
    strncpy(files_path, path, sizeof files_path - 1);
    files_path[sizeof files_path - 1] = 0;
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    desktop_present();
}

static void files_go_up(void) {
    char tmp[256];
    strncpy(tmp, files_path, sizeof tmp - 1);
    tmp[sizeof tmp - 1] = 0;
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) strcpy(tmp, "/");
    else *slash = 0;
    files_set_path(tmp);
}

static bool editor_open(const char *path);
static void editor_save(void);

static bool looks_text(fs_node *n) {
    static const char *const ext[] = { ".txt", ".md", ".conf", ".log", ".sh", ".c", ".h", ".ini" };
    for (size_t i = 0; i < ARRAY_LEN(ext); i++) {
        size_t el = strlen(ext[i]), nl = strlen(n->name);
        if (nl >= el && !strcmp(n->name + nl - el, ext[i])) return true;
    }
    if (n->size == 0) return true;
    uint8_t head[256];
    size_t take = n->size < sizeof head ? n->size : sizeof head;
    fs_read(n, 0, head, take);
    for (size_t i = 0; i < take; i++)
        if (head[i] == 0 || (head[i] < 0x09)) return false;
    return true;
}

static void run_command(const char *cmd);

static void files_new_folder(void) {
    char path[256];
    for (int i = 1; i < 100; i++) {
        if (i == 1) ksnprintf(path, sizeof path, "%s/folder", files_path);
        else ksnprintf(path, sizeof path, "%s/folder-%d", files_path, i);
        if (!fs_lookup(path)) break;
    }
    if (fs_mkdir_p(path) < 0) {
        toast("Cannot create a folder here");
        return;
    }
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    toast("Folder created");
}

static void files_delete_selected(void) {
    if (files_sel < 0 || files_sel >= files_count) return;
    char path[256], msg[96], name[FS_NAME_MAX];
    fs_node *n = files_list[files_sel];
    strncpy(name, n->name, sizeof name - 1);
    name[sizeof name - 1] = 0;
    if (fs_path(n, path, sizeof path) < 0) return;
    if (!strcmp(path, "/home/user") || !strcmp(path, "/home") || !strcmp(path, "/")) {
        toast("That folder is needed");
        return;
    }
    if (fs_unlink(path) < 0) {
        toast("Delete failed: folder is not empty");
        return;
    }
    if (editor_path[0] && !strcmp(editor_path, path)) {
        editor_path[0] = 0;
        editor_modified = false;
    }
    ksnprintf(msg, sizeof msg, "Deleted %s", name);
    if (files_sel > 0) files_sel--;
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    toast(msg);
}

/* /apps/<slug> itself is an installed package: the action row can remove it. */
static bool files_current_app(char *slug, size_t cap) {
    const char *p = files_path;
    if (strncmp(p, "/apps/", 6)) return false;
    const char *s = p + 6;
    if (!*s || strchr(s, '/') || strlen(s) >= cap) return false;
    strcpy(slug, s);
    return true;
}

static void files_begin_rename(void) {
    if (files_sel < 0 || files_sel >= files_count) return;
    fs_node *n = files_list[files_sel];
    strncpy(files_rename_buf, n->name, sizeof files_rename_buf - 1);
    files_rename_buf[sizeof files_rename_buf - 1] = 0;
    files_rename_active = true;
    dirty_win(&wins[W_FILES]);
}

static void files_clipboard(bool cut) {
    if (files_sel < 0 || files_sel >= files_count) return;
    fs_node *n = files_list[files_sel];
    if (n->type != FS_FILE) {
        toast("Copy/Cut works on files");
        return;
    }
    if (fs_path(n, files_clip, sizeof files_clip) < 0) return;
    files_clip_cut = cut;
    toast(cut ? "Cut: choose a folder and Paste" : "Copied: choose a folder and Paste");
}

static void files_paste(void) {
    if (!files_clip[0]) {
        toast("Clipboard is empty");
        return;
    }
    const char *base = strrchr(files_clip, '/');
    base = base ? base + 1 : files_clip;
    if (!*base) return;
    char to[320];
    if (!strcmp(files_path, "/"))
        ksnprintf(to, sizeof to, "/%s", base);
    else
        ksnprintf(to, sizeof to, "%s/%s", files_path, base);
    if (fs_lookup(to)) {
        toast("A file with that name is already here");
        return;
    }
    if (fs_copy_file(files_clip, to) < 0) {
        toast("Copy failed");
        return;
    }
    if (files_clip_cut && fs_unlink(files_clip) < 0)
        toast("Copied, but the original could not be removed");
    else {
        if (files_clip_cut) files_clip[0] = 0;
        toast(files_clip_cut ? "Moved here" : "Pasted here");
    }
    files_rebuild();
    dirty_win(&wins[W_FILES]);
}

static void files_commit_rename(void) {
    if (!files_rename_active) return;
    files_rename_active = false;
    if (!files_rename_buf[0] || strchr(files_rename_buf, '/')) {
        toast("That is not a file name");
        dirty_win(&wins[W_FILES]);
        return;
    }
    if (files_sel < 0 || files_sel >= files_count) return;
    char from[256], to[320], msg[96];
    if (fs_path(files_list[files_sel], from, sizeof from) < 0) return;
    if (!strcmp(files_path, "/"))
        ksnprintf(to, sizeof to, "/%s", files_rename_buf);
    else
        ksnprintf(to, sizeof to, "%s/%s", files_path, files_rename_buf);
    if (strcmp(from, to) && fs_rename(from, to) < 0) {
        toast("Rename failed");
        dirty_win(&wins[W_FILES]);
        return;
    }
    if (editor_path[0] && !strcmp(editor_path, from)) {
        strncpy(editor_path, to, sizeof editor_path - 1);
        editor_path[sizeof editor_path - 1] = 0;
    }
    ksnprintf(msg, sizeof msg, "Renamed to %s", files_rename_buf);
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    toast(msg);
}

static void files_install_selected(void) {
    char slug[FS_NAME_MAX];
    if (files_current_app(slug, sizeof slug)) {
        stream_t *out = stream_null();
        if (apps_remove(slug, out, out) < 0) {
            toast("Could not remove that app");
            return;
        }
        files_set_path("/apps");
        toast("App removed");
        return;
    }
    if (files_sel < 0 || files_sel >= files_count) return;
    char path[256];
    if (fs_path(files_list[files_sel], path, sizeof path) < 0) return;
    stream_t *out = stream_null();
    int rc = apps_install(path, out, out);
    if (rc < 0) {
        toast("Not an app bundle (app.conf or .apk)");
        return;
    }
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    launcher_build();
    toast("App installed");
}

static void files_new_file(void) {
    char path[256];
    for (int i = 1; i < 100; i++) {
        if (i == 1) ksnprintf(path, sizeof path, "%s/untitled.txt", files_path);
        else ksnprintf(path, sizeof path, "%s/untitled-%d.txt", files_path, i);
        if (!fs_lookup(path)) break;
    }
    fs_node *f = NULL;
    if (fs_create(path, &f) < 0 || !f) {
        toast("Cannot create a file here");
        return;
    }
    fs_truncate(f);
    files_rebuild();
    dirty_win(&wins[W_FILES]);
    editor_open(path);
}

static void files_open(int idx) {
    if (idx < 0 || idx >= files_count) return;
    fs_node *n = files_list[idx];
    if (n->type == FS_DIR) {
        char path[256];
        if (fs_path(n, path, sizeof path) == 0) files_set_path(path);
        return;
    }
    ident_t id;
    identify_file(n, &id);
    char path[256];
    fs_path(n, path, sizeof path);
    if (id.runnable) {
        char cmd[300];
        ksnprintf(cmd, sizeof cmd, "run %s", path);
        run_command(cmd);
        toast("Launching a native program");
        return;
    }
    if (looks_text(n)) {
        editor_open(path);
        return;
    }
    char msg[96];
    ksnprintf(msg, sizeof msg, "No handler for %s (%s)", n->name, id.name);
    toast(msg);
}

static void draw_files(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_CARD);

    files_up_btn = (rect_t){ cx + 8, cy + 6, 46, 20 };
    files_home_btn = (rect_t){ cx + 60, cy + 6, 52, 20 };
    files_new_btn = (rect_t){ cx + 118, cy + 6, 46, 20 };
    gfx_fill(files_up_btn.x, files_up_btn.y, files_up_btn.w, files_up_btn.h, C_BTN);
    gfx_round_frame(files_up_btn.x, files_up_btn.y, files_up_btn.w, files_up_btn.h, C_BORDER);
    gfx_text(files_up_btn.x + 10, files_up_btn.y + 6, "Up", C_TEXT, 1);
    gfx_fill(files_home_btn.x, files_home_btn.y, files_home_btn.w, files_home_btn.h, C_BTN);
    gfx_round_frame(files_home_btn.x, files_home_btn.y, files_home_btn.w, files_home_btn.h, C_BORDER);
    gfx_text(files_home_btn.x + 7, files_home_btn.y + 6, "Home", C_TEXT, 1);
    gfx_fill(files_new_btn.x, files_new_btn.y, files_new_btn.w, files_new_btn.h, C_BTN);
    gfx_round_frame(files_new_btn.x, files_new_btn.y, files_new_btn.w, files_new_btn.h, C_BORDER);
    gfx_text(files_new_btn.x + 7, files_new_btn.y + 6, "New", C_TEXT, 1);

    text_fit(cx + 174, cy + 10, files_path, C_ACCENT, cw - 184);
    gfx_hline(cx + 1, cy + 30, cw - 2, 0x1e2a3b);

    /* Actions on the selected item: folder, rename, delete, install/remove. */
    if (files_rename_active) {
        gfx_fill(cx + 8, cy + 34, cw - 16, 20, 0x0c1622);
        gfx_round_frame(cx + 8, cy + 34, cw - 16, 20, C_ACCENT);
        gfx_text(cx + 14, cy + 40, "Rename:", C_MUTED, 1);
        net_field_draw((rect_t){ cx + 68, cy + 36, cw - 150, 16 }, files_rename_buf, true);
        gfx_text(cx + cw - 74, cy + 40, "Enter/Esc", C_DIM, 1);
    } else {
        int aw = (cw - 24) / 4;
        char slug[FS_NAME_MAX];
        bool app = files_current_app(slug, sizeof slug);
        files_mkdir_btn = (rect_t){ cx + 8, cy + 34, aw, 20 };
        files_rename_btn = (rect_t){ cx + 12 + aw, cy + 34, aw, 20 };
        files_del_btn = (rect_t){ cx + 16 + aw * 2, cy + 34, aw, 20 };
        files_install_btn = (rect_t){ cx + 20 + aw * 3, cy + 34, aw, 20 };
        net_button(files_mkdir_btn, "New folder", C_BTN);
        net_button(files_rename_btn, "Rename", C_BTN);
        net_button(files_del_btn, "Delete", C_BTN);
        net_button(files_install_btn, app ? "Uninstall" : "Install", C_BTN);
    }
    gfx_hline(cx + 1, cy + 58, cw - 2, 0x1e2a3b);

    int bw = (cw - 20) / 3;
    files_copy_btn = (rect_t){ cx + 8, cy + 58, bw, 20 };
    files_cut_btn = (rect_t){ cx + 12 + bw, cy + 58, bw, 20 };
    files_paste_btn = (rect_t){ cx + 16 + bw * 2, cy + 58, bw, 20 };
    net_button(files_copy_btn, "Copy", C_BTN);
    net_button(files_cut_btn, "Cut", C_BTN);
    net_button(files_paste_btn, "Paste", C_BTN);
    gfx_hline(cx + 1, cy + 82, cw - 2, 0x1e2a3b);

    int list_y = cy + 86;
    int footer = 18;
    int rows = (ch - 86 - footer - 6) / 20;
    if (rows < 1) rows = 1;
    files_rows = rows;
    if (files_sel < files_scroll) files_scroll = files_sel;
    if (files_sel >= files_scroll + rows) files_scroll = files_sel - rows + 1;

    for (int i = 0; i < rows; i++) {
        int idx = files_scroll + i;
        if (idx >= files_count) break;
        fs_node *n = files_list[idx];
        int y = list_y + i * 20;
        bool sel = idx == files_sel;
        if (sel) gfx_fill(cx + 4, y, cw - 8, 20, 0x1d2c40);
        uint32_t c = n->type == FS_DIR ? C_ACCENT : 0xa8b8cc;
        char glyph = n->name[0];
        if (glyph >= 'a' && glyph <= 'z') glyph = (char)(glyph - 'a' + 'A');
        draw_square_icon(cx + 10, y + 3, 14, c, glyph);
        gfx_text(cx + 32, y + 5, n->name, sel ? 0xffffff : C_TEXT, 1);
        if (n->type == FS_FILE) {
            char size[24];
            if (n->size < 1024) ksnprintf(size, sizeof size, "%lu B", (unsigned long)n->size);
            else ksnprintf(size, sizeof size, "%lu.%lu K", (unsigned long)(n->size / 1024),
                           (unsigned long)((n->size % 1024) * 10 / 1024));
            int tw = gfx_text_width(size, 1);
            gfx_text(cx + cw - tw - 10, y + 5, size, C_MUTED, 1);
        }
    }

    char foot[64];
    ksnprintf(foot, sizeof foot, "%d item%s", files_count, files_count == 1 ? "" : "s");
    gfx_text(cx + 8, cy + ch - 16, foot, C_MUTED, 1);
    const store_info_t *si = store_info();
    const char *right = !store_ready() ? "RAM only" : si->last_ok ? "auto-save on" : "save failed";
    int rw = gfx_text_width(right, 1);
    gfx_text(cx + cw - rw - 8, cy + ch - 16, right, C_MUTED, 1);
}

static void files_click(window_t *w, int x, int y) {
    if (files_rename_active) return;
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    if (y >= files_up_btn.y && y < files_up_btn.y + files_up_btn.h) {
        if (x >= files_up_btn.x && x < files_up_btn.x + files_up_btn.w) { files_go_up(); return; }
        if (x >= files_home_btn.x && x < files_home_btn.x + files_home_btn.w) { files_set_path("/home/user"); return; }
        if (x >= files_new_btn.x && x < files_new_btn.x + files_new_btn.w) { files_new_file(); return; }
    }
    if (ui_hit(files_mkdir_btn, x, y)) { files_new_folder(); return; }
    if (ui_hit(files_rename_btn, x, y)) { files_begin_rename(); return; }
    if (ui_hit(files_del_btn, x, y)) { files_delete_selected(); return; }
    if (ui_hit(files_install_btn, x, y)) { files_install_selected(); return; }
    if (ui_hit(files_copy_btn, x, y)) { files_clipboard(false); return; }
    if (ui_hit(files_cut_btn, x, y)) { files_clipboard(true); return; }
    if (ui_hit(files_paste_btn, x, y)) { files_paste(); return; }
    int list_y = cy + 86;
    int idx = (y - list_y) / 20;
    if (y >= list_y && idx >= 0 && idx < files_rows) {
        idx += files_scroll;
        if (idx < files_count) {
            files_sel = idx;
            files_open(idx);
            dirty_win(&wins[W_FILES]);
        }
    }
    (void)cx; (void)cw; (void)ch;
}

static void files_key(const in_event *ev) {
    if (files_rename_active) {
        size_t len = strlen(files_rename_buf);
        if (ev->type == IN_ESC) {
            files_rename_active = false;
        } else if (ev->type == IN_ENTER) {
            files_commit_rename();
            return;
        } else if (ev->type == IN_BACKSPACE) {
            if (len) files_rename_buf[len - 1] = 0;
        } else if (ev->type == IN_CHAR && ev->ch >= 0x20 &&
                   len + 1 < sizeof files_rename_buf) {
            files_rename_buf[len] = ev->ch;
            files_rename_buf[len + 1] = 0;
        } else {
            return;
        }
        dirty_win(&wins[W_FILES]);
        return;
    }
    switch (ev->type) {
    case IN_UP: if (files_sel > 0) files_sel--; break;
    case IN_DOWN: if (files_sel + 1 < files_count) files_sel++; break;
    case IN_ENTER: files_open(files_sel); break;
    case IN_DELETE: files_delete_selected(); break;
    case IN_BACKSPACE: files_go_up(); break;
    default: return;
    }
    dirty_win(&wins[W_FILES]);
}

/* --------------------------------------------------------------- editor */

static int editor_line_start(int index) {
    int start = 0;
    for (int i = 0; i < index; i++) if (editor_buf[i] == '\n') start = i + 1;
    return start;
}

static int editor_line_index(int index) {
    int line = 0;
    for (int i = 0; i < index; i++) if (editor_buf[i] == '\n') line++;
    return line;
}

static void editor_ensure_visible(void) {
    if (editor_rows < 1) return;
    int line = editor_line_index(editor_cursor);
    if (line < editor_scroll) editor_scroll = line;
    if (line >= editor_scroll + editor_rows) editor_scroll = line - editor_rows + 1;
    if (editor_scroll < 0) editor_scroll = 0;
}

static bool editor_open(const char *path) {
    if (editor_modified && editor_path[0]) {
        editor_save();
        if (editor_modified) return false;   /* never discard an unsaved buffer */
    }
    fs_node *f = fs_lookup(path);
    if (!f || f->type != FS_FILE) return false;
    if (f->size >= sizeof editor_buf) {
        toast("File is too large for the editor");
        return false;
    }
    size_t n = f->size;
    fs_read(f, 0, editor_buf, n);
    editor_len = n;
    editor_cursor = 0;
    editor_scroll = 0;
    editor_modified = false;
    strncpy(editor_path, path, sizeof editor_path - 1);
    editor_path[sizeof editor_path - 1] = 0;
    wins[W_EDITOR].open = true;
    wins[W_EDITOR].minimized = false;
    wins[W_EDITOR].scroll = 0;
    focus = W_EDITOR;
    raise_window(W_EDITOR);
    dirty_full();
    desktop_present();
    return true;
}

static void editor_new(void) {
    char path[128];
    for (int i = 1; i < 100; i++) {
        if (i == 1) ksnprintf(path, sizeof path, "/home/user/untitled.txt");
        else ksnprintf(path, sizeof path, "/home/user/untitled-%d.txt", i);
        if (!fs_lookup(path)) break;
    }
    fs_node *f = NULL;
    if (fs_create(path, &f) < 0 || !f) { toast("Cannot create a new file"); return; }
    fs_truncate(f);
    editor_open(path);
    toast("New file created");
}

static void editor_save(void) {
    if (!editor_path[0]) return;
    fs_node *f = NULL;
    if (fs_create(editor_path, &f) < 0 || !f) { toast("Save failed: cannot create file"); return; }
    fs_truncate(f);
    if (editor_len && fs_write(f, 0, editor_buf, editor_len) != (ssize_t)editor_len) {
        toast("Save failed: write error");
        return;
    }
    editor_modified = false;
    if (store_ready()) {
        bool ok = store_sync(true);
        toast(ok ? "Saved to disk" : "Saved in RAM (disk write failed)");
    } else {
        toast("Saved in RAM (no disk attached)");
    }
    dirty_win(&wins[W_EDITOR]);
    desktop_present();
}

static void editor_insert(char c) {
    if (editor_len + 1 >= sizeof editor_buf) { toast("Editor buffer is full"); return; }
    memmove(editor_buf + editor_cursor + 1, editor_buf + editor_cursor,
            editor_len - (size_t)editor_cursor);
    editor_buf[editor_cursor++] = c;
    editor_len++;
    editor_modified = true;
}

static void editor_key(const in_event *ev) {
    switch (ev->type) {
    case IN_CHAR:
        editor_insert(ev->ch);
        break;
    case IN_ENTER:
        editor_insert('\n');
        break;
    case IN_BACKSPACE:
        if (editor_cursor > 0) {
            memmove(editor_buf + editor_cursor - 1, editor_buf + editor_cursor,
                    editor_len - (size_t)editor_cursor);
            editor_cursor--;
            editor_len--;
            editor_modified = true;
        }
        break;
    case IN_DELETE:
        if (editor_cursor < (int)editor_len) {
            memmove(editor_buf + editor_cursor, editor_buf + editor_cursor + 1,
                    editor_len - (size_t)editor_cursor - 1);
            editor_len--;
            editor_modified = true;
        }
        break;
    case IN_LEFT: if (editor_cursor > 0) editor_cursor--; break;
    case IN_RIGHT: if (editor_cursor < (int)editor_len) editor_cursor++; break;
    case IN_UP:
    case IN_DOWN: {
        int index = editor_cursor;
        int line = editor_line_index(index);
        int start = editor_line_start(index);
        int col = index - start;
        if (ev->type == IN_UP && line > 0) {
            int prev_start = editor_line_start(start - 1);
            int prev_len = (start - 1) - prev_start;
            editor_cursor = prev_start + imin(col, prev_len);
        } else if (ev->type == IN_DOWN) {
            int next_start = start;
            while (next_start < (int)editor_len && editor_buf[next_start] != '\n') next_start++;
            if (next_start < (int)editor_len) {
                next_start++;
                int next_end = next_start;
                while (next_end < (int)editor_len && editor_buf[next_end] != '\n') next_end++;
                editor_cursor = next_start + imin(col, next_end - next_start);
            }
        }
        break;
    }
    case IN_HOME: editor_cursor = editor_line_start(editor_cursor); break;
    case IN_END: {
        int i = editor_cursor;
        while (i < (int)editor_len && editor_buf[i] != '\n') i++;
        editor_cursor = i;
        break;
    }
    case IN_CTRL_S:
        editor_save();
        return;
    default:
        return;
    }
    editor_ensure_visible();
    dirty_win(&wins[W_EDITOR]);
}

static void editor_click(window_t *w, int x, int y) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    if (y >= editor_save_btn.y && y < editor_save_btn.y + editor_save_btn.h) {
        if (x >= editor_save_btn.x && x < editor_save_btn.x + editor_save_btn.w) { editor_save(); return; }
        if (x >= editor_new_btn.x && x < editor_new_btn.x + editor_new_btn.w) { editor_new(); return; }
    }
    int text_y = cy + 34;
    int line = editor_scroll + (y - text_y) / TERM_LH;
    if (line < 0) line = 0;
    int start = 0, cur = 0;
    while (cur < (int)editor_len && start < line) {
        if (editor_buf[cur] == '\n') start++;
        cur++;
    }
    int col = (x - (cx + 8)) / 8;
    if (col < 0) col = 0;
    int end = cur;
    while (end < (int)editor_len && editor_buf[end] != '\n') end++;
    editor_cursor = cur + imin(col, end - cur);
    editor_ensure_visible();
    dirty_win(&wins[W_EDITOR]);
}

static void draw_editor(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, 0x0c131d);

    editor_save_btn = (rect_t){ cx + 8, cy + 5, 50, 20 };
    editor_new_btn = (rect_t){ cx + 64, cy + 5, 48, 20 };
    gfx_fill(editor_save_btn.x, editor_save_btn.y, editor_save_btn.w, editor_save_btn.h, 0x1d3a52);
    gfx_round_frame(editor_save_btn.x, editor_save_btn.y, editor_save_btn.w, editor_save_btn.h, 0x2f5f7e);
    gfx_text(editor_save_btn.x + 9, editor_save_btn.y + 6, "Save", C_ACCENT, 1);
    gfx_fill(editor_new_btn.x, editor_new_btn.y, editor_new_btn.w, editor_new_btn.h, C_BTN);
    gfx_round_frame(editor_new_btn.x, editor_new_btn.y, editor_new_btn.w, editor_new_btn.h, C_BORDER);
    gfx_text(editor_new_btn.x + 8, editor_new_btn.y + 6, "New", C_TEXT, 1);

    gfx_text(cx + 124, cy + 10, editor_path[0] ? editor_path : "(no file)", C_DIM, 1);
    if (editor_modified) gfx_text(cx + cw - 20, cy + 10, "*", C_WARN, 1);
    gfx_hline(cx + 1, cy + 31, cw - 2, 0x1e2a3b);

    int text_x = cx + 8, text_y = cy + 36;
    editor_rows = (ch - 40) / TERM_LH;
    editor_cols = (cw - 20) / 8;
    if (editor_rows < 2) editor_rows = 2;
    if (editor_cols < 8) editor_cols = 8;
    editor_ensure_visible();

    int line = 0, i = 0, drawn = 0;
    while (i <= (int)editor_len && drawn < editor_rows) {
        int start = i;
        while (i < (int)editor_len && editor_buf[i] != '\n') i++;
        if (line >= editor_scroll) {
            int y = text_y + drawn * TERM_LH;
            int n = i - start;
            if (n > editor_cols) n = editor_cols;
            for (int c = 0; c < n; c++) {
                char s[2] = { editor_buf[start + c], 0 };
                if ((unsigned char)s[0] < 0x20) s[0] = ' ';
                gfx_text(text_x + c * 8, y, s, C_TEXT, 1);
            }
            if (line == editor_line_index(editor_cursor)) {
                int col = editor_cursor - editor_line_start(editor_cursor);
                if (col <= editor_cols)
                    gfx_fill(text_x + col * 8, y, 1, 8, C_ACCENT);
            }
            drawn++;
        }
        line++;
        if (i < (int)editor_len) i++;
        else break;
    }

    char foot[80];
    ksnprintf(foot, sizeof foot, "%lu bytes   Ctrl+S saves   %s",
              (unsigned long)editor_len, editor_modified ? "modified" : "saved");
    gfx_text(cx + 8, cy + ch - 16, foot, C_MUTED, 1);
}

/* --------------------------------------------------------------- system */

static void draw_sys(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_CARD);
    uint64_t hu, hp, hf, fu, ft;
    heap_stats(&hu, &hp, &hf);
    page_stats(&fu, &ft);
    const gfx_info_t *gi = gfx_info();
    const store_info_t *si = store_info();
    char line[128];
    int y = cy + 12;

    gfx_text(cx + 14, y, "Spiral OS " SPIRAL_VERSION, C_TEXT, 2);
    y += 22;
    gfx_text(cx + 14, y, "a compatibility-first desktop", C_DIM, 1);
    y += 22;

    gfx_text(cx + 14, y, "SYSTEM", C_ACCENT, 1); y += 14;
    ksnprintf(line, sizeof line, "cpu     %s", cpu_brand());
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "display %lux%lux%lu %s", (unsigned long)gi->width,
              (unsigned long)gi->height, (unsigned long)gi->bpp, gi->source);
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "memory  %lu KiB used, %lu peak, %lu free",
              (unsigned long)(hu / 1024), (unsigned long)(hp / 1024), (unsigned long)(hf / 1024));
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "frames  %lu drawn, %lu Kpx",
              (unsigned long)frame_count, (unsigned long)(pixel_count / 1000));
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 14;

    gfx_text(cx + 14, y, "STORAGE", C_ACCENT2, 1); y += 14;
    if (store_ready()) {
        const block_dev_t *bd = block_primary();
        ksnprintf(line, sizeof line, "%.32s", bd ? bd->model : "disk");
        gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
        ksnprintf(line, sizeof line, "%lu MiB disk, snapshot %lu KiB, gen %lu",
                  (unsigned long)(bd ? bd->sectors / 2048 : 0),
                  (unsigned long)(si->bytes / 1024), (unsigned long)si->generation);
        gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
        ksnprintf(line, sizeof line, "auto-save on, %lu packages",
                  (unsigned long)apps_count());
        gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    } else {
        gfx_text(cx + 14, y, "no disk: /home is volatile", C_WARN, 1); y += 12;
        gfx_text(cx + 14, y, "attach a disk to keep files", C_DIM, 1); y += 12;
    }
    ksnprintf(line, sizeof line, "apps    %d packages under /apps", apps_count());
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "uptime  %s", uptime_text + 3);
    gfx_text(cx + 14, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "pages   %lu of %lu frames in use",
              (unsigned long)fu, (unsigned long)ft);
    gfx_text(cx + 14, y, line, C_MUTED, 1);

    int by = cy + ch - 38;
    int bw = (cw - 40) / 2;
    sys_reboot_btn = (rect_t){ cx + 14, by, bw, 26 };
    sys_power_btn = (rect_t){ cx + 26 + bw, by, bw, 26 };
    net_button(sys_reboot_btn, "Restart", 0x1d3a52);
    net_button(sys_power_btn, "Power off", 0x4a2a2a);
}

/* -------------------------------------------------------------- sections */

static void restart_from_ui(const char *id) {
    if (subsys_busy()) return;
    term_text("\n");
    subsys_restart_by_name(id, desktop_terminal_stream());
    dirty_full();
}

static void draw_sections(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_CARD);
    gfx_text(cx + 14, cy + 10, "Restart one section without resetting the machine.",
             C_DIM, 1);
    int y = cy + 34;
    for (int i = 0; i < subsys_count(); i++) {
        const subsys_t *s = subsys_at(i);
        int st = subsys_state_at(i);
        uint32_t c = s->core ? C_MUTED : (st == SUBSYS_UP ? C_OK : st == SUBSYS_FAILED ? C_ERR : C_WARN);
        if (i == 0) gfx_text(cx + 14, y - 2, "SECTION", C_MUTED, 1);
        fill_round(cx + 17, y + 4, 6, 6, 3, c);
        char line[96];
        ksnprintf(line, sizeof line, "%-9s %-7s", s->id, subsys_state_name((subsys_state_t)st));
        gfx_text(cx + 32, y, line, s->core ? C_DIM : C_TEXT, 1);
        if (!s->core) {
            ksnprintf(line, sizeof line, "%lu us", (unsigned long)subsys_last_us(i));
            gfx_text(cx + cw - 76, y, line, C_MUTED, 1);
        }
        y += 20;
    }
    int by = cy + ch - 40;
    gfx_fill(cx + 14, by, cw - 28, 26, 0x1d3a52);
    gfx_round_frame(cx + 14, by, cw - 28, 26, 0x2f5f7e);
    gfx_text(cx + 28, by + 9, "Rolling restart", C_ACCENT, 1);
}

static void sections_click(window_t *w, int x, int y) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    int ry = cy + 34;
    for (int i = 0; i < subsys_count(); i++) {
        if (y >= ry && y < ry + 20 && x >= cx && x < cx + cw) {
            const subsys_t *s = subsys_at(i);
            if (s->core) toast("The core has no restart path");
            else restart_from_ui(s->id);
            return;
        }
        ry += 20;
    }
    int by = cy + ch - 40;
    if (y >= by && y < by + 26 && x >= cx + 14 && x < cx + cw - 14) {
        term_text("\nrolling restart from the desktop\n");
        subsys_rolling_restart(desktop_terminal_stream());
        toast("All sections restarted");
        dirty_full();
    }
}

/* -------------------------------------------------------------- settings */

static void settings_pill(rect_t r, const char *label, bool on) {
    fill_round(r.x, r.y, r.w, r.h, 13, on ? 0x1b4a36 : 0x232d3b);
    gfx_round_frame(r.x, r.y, r.w, r.h, on ? 0x2f7a55 : 0x38475a);
    fill_round(r.x + 7, r.y + 9, 8, 8, 4, on ? C_OK : 0x5b6a7d);
    gfx_text(r.x + 21, r.y + 9, label, on ? 0xd7ffe6 : C_DIM, 1);
}

static void settings_row(int left, int right, int y, const char *label,
                         const char *detail, const char *value, bool on,
                         rect_t *btn) {
    int width = right - left;
    gfx_fill(left, y, width, 46, 0x0e1724);
    gfx_hline(left, y + 46, width, 0x1c2737);
    gfx_text(left + 10, y + 8, label, C_TEXT, 1);
    text_fit(left + 10, y + 24, detail, C_MUTED, width - 126);
    *btn = (rect_t){ right - 88, y + 10, 78, 26 };
    settings_pill(*btn, value, on);
}

static void draw_settings(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_CARD);
    int left = cx + 16, right = cx + cw - 16;
    int width = right - left;
    int y = cy + 10;

    gfx_text(left, y, "INPUT", C_ACCENT, 1);
    y += 16;
    settings_row(left, right, y, "Touchscreen",
                 "COM2 panel: tap, drag and long-press",
                 input_touch_enabled() ? "On" : "Off", input_touch_enabled(),
                 &set_touch_btn);
    y += 50;
    settings_row(left, right, y, "On-screen keyboard",
                 "same as F1 or the KBD taskbar button",
                 osk_open ? "Shown" : "Hidden", osk_open, &set_osk_btn);
    y += 54;

    gfx_text(left, y, "WINDOW MANAGER", C_ACCENT2, 1);
    y += 16;
    settings_row(left, right, y, "Snap to screen edges",
                 "drag a title to an edge to tile",
                 snap_enabled ? "On" : "Off", snap_enabled, &set_snap_btn);
    y += 50;

    gfx_fill(left, y, width, 46, 0x0e1724);
    gfx_hline(left, y + 46, width, 0x1c2737);
    gfx_text(left + 10, y + 8, "Window layout", C_TEXT, 1);
    text_fit(left + 10, y + 24, "restore opening positions",
             C_MUTED, width - 126);
    set_reset_btn = (rect_t){ right - 96, y + 10, 88, 26 };
    fill_round(set_reset_btn.x, set_reset_btn.y, set_reset_btn.w, set_reset_btn.h, 6, C_BTN);
    gfx_round_frame(set_reset_btn.x, set_reset_btn.y, set_reset_btn.w, set_reset_btn.h, 0x2b3f57);
    gfx_text(set_reset_btn.x + 26, set_reset_btn.y + 9, "Reset", C_TEXT, 1);
    y += 54;

    char line[128];
    ksnprintf(line, sizeof line, "touch reports %lu   pointer %s",
              (unsigned long)input_touch_events(), input_pointer_source());
    text_fit(left, y, line, C_DIM, width);
    y += 14;
    const char *status = settings_saved > 0 ? "saved to /home/user/.config/desktop.conf"
                       : settings_saved == 0 ? "not saved: /home is not writable"
                                            : "settings file /home/user/.config/desktop.conf";
    text_fit(left, y, status, C_MUTED, width);
    y += 14;
    text_fit(left, y, "Tap a pill to change it; changes apply immediately.",
             C_MUTED, width);
}

static void settings_click(window_t *w, int x, int y) {
    if (ui_hit(set_touch_btn, x, y)) {
        bool on = !input_touch_enabled();
        input_set_touch_enabled(on);
        settings_save();
        toast(on ? "Touchscreen input on" : "Touchscreen input off");
        dirty_win(w);
        return;
    }
    if (ui_hit(set_osk_btn, x, y)) {
        set_osk(!osk_open);
        toast(osk_open ? "On-screen keyboard shown" : "On-screen keyboard hidden");
        dirty_win(w);
        return;
    }
    if (ui_hit(set_snap_btn, x, y)) {
        snap_enabled = !snap_enabled;
        settings_save();
        toast(snap_enabled ? "Edge snapping on" : "Edge snapping off");
        dirty_win(w);
        return;
    }
    if (ui_hit(set_reset_btn, x, y)) {
        reset_window_layout();
        toast("Window layout reset");
        return;
    }
}

/* ----------------------------------------------------------- network window */

static int  net_field;                 /* 0 none, 1 ip, 2 gateway, 3 host, 4 port */
static char net_ip_buf[28];
static char net_gw_buf[24];
static char net_dns_buf[24];
static char net_host_buf[NET_HOST_MAX];
static char net_port_buf[8];
static char net_root_buf[120];
static char net_msg[100];
static rect_t net_dhcp_btn, net_apply_btn, net_fw_in_btn, net_fw_icmp_btn;
static rect_t net_ping_btn, net_srv_btn, net_browser_btn;
static rect_t net_root_field, net_root_btn, net_fw_out_btn;
static rect_t net_ip_field, net_gw_field, net_dns_field, net_host_field, net_port_field;

static bool ui_hit(rect_t r, int x, int y) {
    return r.w > 0 && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static int net_prefix_len(const uint8_t m[4]) {
    int p = 0;
    for (int i = 0; i < 4; i++) {
        for (int b = 7; b >= 0; b--) {
            if (m[i] & (1u << b)) p++;
            else return p;
        }
    }
    return p;
}

static void net_fields_reset(void) {
    const net_info_t *n = net_info();
    char ip[20], gw[20];
    bool have_ip = n->ip[0] | n->ip[1] | n->ip[2] | n->ip[3];
    bool have_gw = n->gw[0] | n->gw[1] | n->gw[2] | n->gw[3];
    net_format_ip(ip, sizeof ip, n->ip);
    net_format_ip(gw, sizeof gw, n->gw);
    int prefix = have_ip && (n->mask[0] | n->mask[1] | n->mask[2] | n->mask[3])
                     ? net_prefix_len(n->mask) : 24;
    if (have_ip) ksnprintf(net_ip_buf, sizeof net_ip_buf, "%s/%d", ip, prefix);
    else strcpy(net_ip_buf, "10.0.2.15/24");
    strcpy(net_gw_buf, have_gw ? gw : "10.0.2.2");
    char dns[20];
    net_format_ip(dns, sizeof dns, n->dns);
    strcpy(net_dns_buf, (n->dns[0] | n->dns[1] | n->dns[2] | n->dns[3]) ? dns : "10.0.2.3");
    if (!net_host_buf[0]) strcpy(net_host_buf, "10.0.2.2");
    if (!net_port_buf[0]) strcpy(net_port_buf, "8080");
    strncpy(net_root_buf, http_server_root(), sizeof net_root_buf - 1);
    net_root_buf[sizeof net_root_buf - 1] = 0;
}

static uint16_t net_port_value(void) {
    long p = strtol(net_port_buf, NULL, 10);
    return (p > 0 && p < 65536) ? (uint16_t)p : 8080;
}

static void net_button(rect_t r, const char *label, uint32_t color) {
    fill_round(r.x, r.y, r.w, r.h, 6, color);
    gfx_round_frame(r.x, r.y, r.w, r.h, color == C_BTN ? 0x2b3f57 : color);
    int tw = gfx_text_width(label, 1);
    int tx = r.x + (r.w - tw) / 2;
    if (tx < r.x + 4) tx = r.x + 4;
    gfx_text(tx, r.y + (r.h - 8) / 2, label, C_TEXT, 1);
}

static void net_field_draw(rect_t r, const char *text, bool active) {
    fill_round(r.x, r.y, r.w, r.h, 5, active ? 0x0c1622 : 0x0a121c);
    gfx_round_frame(r.x, r.y, r.w, r.h, active ? C_ACCENT : 0x2b3f57);
    int maxw = r.w - 10;
    int len = (int)strlen(text);
    int cols = maxw / 8;
    const char *shown = text;
    if (len > cols && cols > 0) shown = text + len - cols;
    gfx_text(r.x + 5, r.y + (r.h - 8) / 2, shown, C_TEXT, 1);
    if (active) {
        int w = (int)strlen(shown) * 8;
        gfx_fill(r.x + 5 + w + 1, r.y + 4, 1, r.h - 8, C_ACCENT);
    }
}

static void draw_net(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    int left = cx + 14, right = cx + cw - 14;
    gfx_fill(cx, cy, cw, ch, C_CARD);
    const net_info_t *n = net_info();
    char line[160], a[20], b[20], c[20];

    int y = cy + 10;
    gfx_text(left, y, "NETWORK", C_ACCENT, 1);
    y += 15;
    if (!n->present) {
        gfx_text(left, y, "No supported network adapter found on this machine.", C_WARN, 1);
        gfx_text(left, y + 14, "Use an e1000 or RTL8139 NIC (make run uses e1000).", C_MUTED, 1);
        (void)right; (void)line; (void)a; (void)b; (void)c;
        return;
    }
    ksnprintf(line, sizeof line, "%s  %02x:%02x:%02x:%02x:%02x:%02x  link %s  irq %u",
              n->model, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5],
              n->link_up ? "up" : "down", n->irq);
    gfx_text(left, y, line, C_TEXT, 1); y += 13;
    net_format_ip(a, sizeof a, n->ip);
    net_format_ip(b, sizeof b, n->mask);
    net_format_ip(c, sizeof c, n->gw);
    ksnprintf(line, sizeof line, "address  %s / %s   %s", a, b, n->dhcp_state);
    gfx_text(left, y, line, (n->ip[0] | n->ip[1] | n->ip[2] | n->ip[3]) ? C_TEXT : C_WARN, 1);
    y += 13;
    net_format_ip(b, sizeof b, n->dns);
    ksnprintf(line, sizeof line, "gateway  %s   dns  %s   lease %lu s", c, b,
              (unsigned long)n->lease_s);
    gfx_text(left, y, line, C_DIM, 1); y += 13;
    ksnprintf(line, sizeof line, "traffic  rx %lu pkts / %lu KiB   tx %lu pkts / %lu KiB   %lu dropped",
              (unsigned long)n->rx_packets, (unsigned long)(n->rx_bytes / 1024),
              (unsigned long)n->tx_packets, (unsigned long)(n->tx_bytes / 1024),
              (unsigned long)n->rx_dropped);
    gfx_text(left, y, line, C_DIM, 1); y += 17;

    gfx_hline(left, y, cw - 28, 0x1c2737); y += 9;
    gfx_text(left, y, "CONFIGURATION", C_ACCENT2, 1); y += 13;
    int apply_w = 58, gap = 8;
    int fw = (cw - 28 - apply_w - gap * 3) / 3;
    net_ip_field = (rect_t){ left, y, fw, 22 };
    net_gw_field = (rect_t){ left + fw + gap, y, fw, 22 };
    net_dns_field = (rect_t){ left + (fw + gap) * 2, y, fw, 22 };
    net_apply_btn = (rect_t){ right - apply_w, y, apply_w, 22 };
    net_field_draw(net_ip_field, net_ip_buf, net_field == 1);
    net_field_draw(net_gw_field, net_gw_buf, net_field == 2);
    net_field_draw(net_dns_field, net_dns_buf, net_field == 5);
    net_button(net_apply_btn, "Apply", 0x1d3a52);
    y += 27;
    net_dhcp_btn = (rect_t){ left, y, 116, 22 };
    net_button(net_dhcp_btn, "Renew DHCP", 0x1d3a52);
    gfx_text(left + 126, y + 7, "click a field, type, Enter applies", C_MUTED, 1);
    y += 30;

    gfx_text(left, y, "FIREWALL", C_ACCENT2, 1); y += 13;
    int fwg = 8;
    int fww = (cw - 28 - fwg * 2) / 3;
    net_fw_in_btn = (rect_t){ left, y, fww, 22 };
    net_fw_icmp_btn = (rect_t){ left + fww + fwg, y, fww, 22 };
    net_fw_out_btn = (rect_t){ left + (fww + fwg) * 2, y, fww, 22 };
    bool in_blocked = !fw_default(FW_DIR_IN);
    bool icmp_blocked = fw_icmp_blocked();
    bool out_blocked = !fw_default(FW_DIR_OUT);
    ksnprintf(line, sizeof line, "Inbound: %s", in_blocked ? "blocked" : "open");
    net_button(net_fw_in_btn, line, in_blocked ? 0x4a2a2a : 0x1d3a52);
    ksnprintf(line, sizeof line, "ICMP: %s", icmp_blocked ? "blocked" : "allowed");
    net_button(net_fw_icmp_btn, line, icmp_blocked ? 0x4a2a2a : 0x1d3a52);
    ksnprintf(line, sizeof line, "Outbound: %s", out_blocked ? "blocked" : "open");
    net_button(net_fw_out_btn, line, out_blocked ? 0x4a2a2a : 0x1d3a52);
    y += 30;

    gfx_text(left, y, "PING", C_ACCENT2, 1); y += 13;
    net_host_field = (rect_t){ left, y, cw - 28 - 66, 22 };
    net_ping_btn = (rect_t){ right - 58, y, 58, 22 };
    net_field_draw(net_host_field, net_host_buf, net_field == 3);
    net_button(net_ping_btn, "Ping", 0x1d3a52);
    y += 17;
    if (net_msg[0]) gfx_text(left, y, net_msg, C_DIM, 1);
    y += 16;

    gfx_text(left, y, "WEB SERVER", C_ACCENT2, 1); y += 13;
    uint16_t sport = 0;
    bool running = http_server_running(&sport);
    net_srv_btn = (rect_t){ left, y, 96, 22 };
    net_button(net_srv_btn, running ? "Stop" : "Start", running ? 0x4a2a2a : 0x1d3a52);
    net_port_field = (rect_t){ left + 104, y, 52, 22 };
    net_field_draw(net_port_field, net_port_buf, net_field == 4);
    ksnprintf(line, sizeof line, "%s  -  %lu hits",
              running ? "listening" : "stopped", (unsigned long)http_server_hits());
    gfx_text(left + 164, y + 7, line, running ? C_OK : C_DIM, 1);
    y += 26;
    gfx_text(left, y + 7, "root", C_MUTED, 1);
    net_root_field = (rect_t){ left + 38, y, cw - 38 - 14 - 70, 22 };
    net_root_btn = (rect_t){ right - 64, y, 64, 22 };
    net_field_draw(net_root_field, net_root_buf, net_field == 6);
    net_button(net_root_btn, "Set", 0x1d3a52);
    y += 27;

    gfx_text(left, y, "CONNECTIONS", C_ACCENT2, 1); y += 12;
    net_sock_row_t rows[NET_MAX_SOCKETS];
    int count = net_sockets_snapshot(rows, NET_MAX_SOCKETS);
    if (!count) gfx_text(left, y, "none open", C_MUTED, 1);
    static const char *const states[] = { "closed", "syn-sent", "syn-rcvd",
        "estab", "fin-wait", "close-wait", "last-ack", "listen" };
    for (int i = 0; i < count && y + 10 < cy + ch - 40; i++) {
        char peer[20];
        net_format_ip(peer, sizeof peer, rows[i].peer);
        if (rows[i].type == NET_TCP && rows[i].state == TCP_LISTEN)
            ksnprintf(line, sizeof line, "tcp  port %u   listen", rows[i].lport);
        else if (rows[i].peer[0] | rows[i].peer[1] | rows[i].peer[2] | rows[i].peer[3])
            ksnprintf(line, sizeof line, "%s  %u -> %s:%u   %s",
                      rows[i].type == NET_TCP ? "tcp" : "udp", rows[i].lport, peer,
                      rows[i].rport,
                      rows[i].type == NET_TCP ? states[rows[i].state & 7] : "dgram");
        else
            ksnprintf(line, sizeof line, "%s  port %u",
                      rows[i].type == NET_TCP ? "tcp" : "udp", rows[i].lport);
        gfx_text(left + 6, y, line, C_TEXT, 1);
        y += 11;
    }
    net_browser_btn = (rect_t){ right - 110, cy + ch - 30, 110, 22 };
    net_button(net_browser_btn, "Open Browser", 0x1d3a52);
}

static void net_apply_static(void) {
    char tmp[28];
    strncpy(tmp, net_ip_buf, sizeof tmp - 1);
    tmp[sizeof tmp - 1] = 0;
    char *slash = strchr(tmp, '/');
    int prefix = 24;
    if (slash) {
        *slash = 0;
        prefix = (int)strtol(slash + 1, NULL, 10);
        if (prefix < 0 || prefix > 32) { strcpy(net_msg, "prefix must be 0-32"); return; }
    }
    uint8_t ip[4], mask[4], gw[4];
    if (!net_parse_ip(tmp, ip) || !net_parse_ip(net_gw_buf, gw)) {
        strcpy(net_msg, "enter ADDRESS/PREFIX and GATEWAY");
        return;
    }
    for (int i = 0; i < 4; i++) {
        int bits = prefix - i * 8;
        mask[i] = bits >= 8 ? 255 : bits <= 0 ? 0 : (uint8_t)(0xFFu << (8 - bits));
    }
    if (!net_set_static(ip, mask, gw)) {
        strcpy(net_msg, "no network adapter");
        return;
    }
    uint8_t dns[4];
    if (net_parse_ip(net_dns_buf, dns)) net_set_dns(dns);
    net_fields_reset();
    ksnprintf(net_msg, sizeof net_msg, "static address applied");
}

static void net_do_ping(void) {
    if (!net_host_buf[0]) { strcpy(net_msg, "enter a host to ping"); return; }
    uint8_t ip[4];
    if (!net_parse_ip(net_host_buf, ip) && net_resolve(net_host_buf, ip, 3000) < 0) {
        ksnprintf(net_msg, sizeof net_msg, "cannot resolve %s", net_host_buf);
        return;
    }
    uint32_t rtt = 0;
    int replies = net_ping(ip, 3, &rtt, NULL);
    if (replies > 0)
        ksnprintf(net_msg, sizeof net_msg, "%d of 3 replies, average %lu ms", replies,
                  (unsigned long)rtt);
    else
        strcpy(net_msg, "no replies (host down, filtered, or no route)");
    dirty_win(&wins[W_NET]);
}

static void net_click(window_t *w, int x, int y) {
    (void)w;
    if (ui_hit(net_ip_field, x, y)) { net_field = 1; return; }
    if (ui_hit(net_gw_field, x, y)) { net_field = 2; return; }
    if (ui_hit(net_dns_field, x, y)) { net_field = 5; return; }
    if (ui_hit(net_host_field, x, y)) { net_field = 3; return; }
    if (ui_hit(net_port_field, x, y)) { net_field = 4; return; }
    if (ui_hit(net_root_field, x, y)) { net_field = 6; return; }
    net_field = 0;
    if (ui_hit(net_apply_btn, x, y)) { net_apply_static(); return; }
    if (ui_hit(net_root_btn, x, y)) {
        http_server_set_root(net_root_buf[0] ? net_root_buf : "/home/user/www");
        toast("HTTP server root updated");
        return;
    }
    if (ui_hit(net_dhcp_btn, x, y)) {
        toast("Requesting a DHCP lease...");
        bool ok = net_dhcp();
        net_fields_reset();
        toast(ok ? "DHCP lease renewed" : "DHCP: no lease");
        return;
    }
    if (ui_hit(net_fw_in_btn, x, y)) {
        bool block = fw_default(FW_DIR_IN);
        net_set_firewall(block, fw_icmp_blocked());
        toast(block ? "Inbound blocked" : "Inbound open");
        return;
    }
    if (ui_hit(net_fw_icmp_btn, x, y)) {
        bool block = !fw_icmp_blocked();
        net_set_firewall(!fw_default(FW_DIR_IN), block);
        toast(block ? "ICMP blocked" : "ICMP allowed");
        return;
    }
    if (ui_hit(net_fw_out_btn, x, y)) {
        bool block = fw_default(FW_DIR_OUT);
        net_set_firewall_out(block);
        toast(block ? "Outbound blocked" : "Outbound open");
        return;
    }
    if (ui_hit(net_ping_btn, x, y)) { net_do_ping(); return; }
    if (ui_hit(net_srv_btn, x, y)) {
        if (http_server_running(NULL)) {
            http_server_stop();
            toast("HTTP server stopped");
        } else if (http_server_start(net_port_value(),
                                     net_root_buf[0] ? net_root_buf : "/home/user/www") < 0) {
            toast("HTTP server could not listen");
        } else {
            toast("HTTP server listening");
        }
        return;
    }
    if (ui_hit(net_browser_btn, x, y)) { open_window(W_BROWSER); return; }
}

static void net_key(const in_event *ev) {
    if (!net_field) return;
    char *buf = net_ip_buf;
    size_t cap = sizeof net_ip_buf;
    if (net_field == 2) { buf = net_gw_buf; cap = sizeof net_gw_buf; }
    else if (net_field == 5) { buf = net_dns_buf; cap = sizeof net_dns_buf; }
    else if (net_field == 3) { buf = net_host_buf; cap = sizeof net_host_buf; }
    else if (net_field == 4) { buf = net_port_buf; cap = sizeof net_port_buf; }
    else if (net_field == 6) { buf = net_root_buf; cap = sizeof net_root_buf; }
    size_t len = strlen(buf);
    if (ev->type == IN_CHAR) {
        if (len + 1 < cap) { buf[len] = ev->ch; buf[len + 1] = 0; }
    } else if (ev->type == IN_BACKSPACE) {
        if (len) buf[len - 1] = 0;
    } else if (ev->type == IN_ENTER) {
        int f = net_field;
        net_field = 0;
        if (f == 1 || f == 2 || f == 5) net_apply_static();
        else if (f == 3) net_do_ping();
        else if (f == 4) {
            if (http_server_start(net_port_value(),
                                  net_root_buf[0] ? net_root_buf : "/home/user/www") < 0)
                toast("HTTP server could not listen");
            else toast("HTTP server listening");
        } else if (f == 6) {
            http_server_set_root(net_root_buf[0] ? net_root_buf : "/home/user/www");
            toast("HTTP server root updated");
        }
    } else if (ev->type == IN_ESC) {
        net_field = 0;
    }
    dirty_win(&wins[W_NET]);
}

/* ------------------------------------------------------------- browser window */

static browser_t *br;
static char      br_field[256];
static bool      br_field_active;
static bool      br_find_active;
static char      br_find_buf[64];
static rect_t    br_tab_rect[BROWSER_TABS], br_newtab_btn;
static rect_t    br_back_btn, br_fwd_btn, br_reload_btn, br_home_btn;
static rect_t    br_url_rect, br_go_btn, br_star_btn, br_find_btn, br_dl_btn;
static rect_t    br_dl_panel;
static bool      br_dl_open;
static rect_t    br_page_rect, br_scroll_rect;
static rect_t    br_findbar, br_findfield_rect, br_findnext_btn, br_findclose_btn;
static rect_t    br_mark_rect[3];
static int       br_mark_n;

static void br_pump(void *ctx) { (void)ctx; desktop_present(); }

static void browser_ensure(void) {
    if (br) return;
    br = browser_new();
    if (!br) return;
    browser_set_pump(br, br_pump, NULL);
    br_field[0] = 0;
    br_field_active = false;
}

static const browser_view_t *brv(void) { return br ? browser_view(br) : NULL; }

static void text_fit_x(int x, int y, const char *s, uint32_t color, int maxw) {
    char buf[96];
    int maxc = maxw / 8;
    if (maxc < 1) return;
    if (maxc > (int)sizeof buf - 1) maxc = (int)sizeof buf - 1;
    int n = 0;
    for (const char *p = s; *p && n < maxc; p++) buf[n++] = *p;
    buf[n] = 0;
    gfx_text(x, y, buf, color, 1);
}

static void browser_scroll_by(int d) {
    const browser_view_t *v = brv();
    if (!v) return;
    browser_scroll_to(br, v->scroll + d * 40);
}

static void draw_browser(window_t *w) {
    browser_ensure();
    const browser_view_t *v = brv();
    if (!v) {
        gfx_fill(w->x + 1, w->y + TITLE_H, w->w - 2, w->h - TITLE_H - 1, C_CARD);
        gfx_text(w->x + 20, w->y + TITLE_H + 20, "The browser could not start (out of memory)",
                 C_ERR, 1);
        return;
    }
    wins[W_BROWSER].title = v->title;
    int cx = w->x + 1, cy = w->y + TITLE_H, cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_CARD);
    int y = cy + 4;

    /* tabs */
    int tabw = (cw - 34) / BROWSER_TABS;
    if (tabw < 60) tabw = 60;
    for (int i = 0; i < BROWSER_TABS; i++) {
        br_tab_rect[i] = (rect_t){ cx + 4 + i * tabw, y, tabw - 4, 22 };
        if (i >= v->tabs) { br_tab_rect[i].w = 0; continue; }
        bool act = i == v->active;
        gfx_fill(br_tab_rect[i].x, br_tab_rect[i].y, br_tab_rect[i].w, 22,
                 act ? 0x223a52 : 0x141e2c);
        gfx_hline(br_tab_rect[i].x, br_tab_rect[i].y + 21, br_tab_rect[i].w,
                  act ? C_ACCENT : 0x26344a);
        text_fit_x(br_tab_rect[i].x + 6, br_tab_rect[i].y + 7, v->tab_title[i],
                   act ? 0xffffff : C_DIM, br_tab_rect[i].w - 26);
        if (act) draw_x_glyph(br_tab_rect[i].x + br_tab_rect[i].w - 13,
                              br_tab_rect[i].y + 8, C_DIM);
    }
    br_newtab_btn = (rect_t){ cx + 4 + v->tabs * tabw, y, 22, 22 };
    gfx_fill(br_newtab_btn.x, br_newtab_btn.y, 22, 22, 0x141e2c);
    gfx_text(br_newtab_btn.x + 7, br_newtab_btn.y + 7, "+", C_ACCENT, 1);
    y += 25;

    /* toolbar */
    br_back_btn = (rect_t){ cx + 6, y, 24, 22 };
    br_fwd_btn = (rect_t){ cx + 33, y, 24, 22 };
    br_reload_btn = (rect_t){ cx + 60, y, 26, 22 };
    br_home_btn = (rect_t){ cx + 89, y, 30, 22 };
    net_button(br_back_btn, "<", v->can_back ? 0x24425e : 0x151f2c);
    net_button(br_fwd_btn, ">", v->can_fwd ? 0x24425e : 0x151f2c);
    net_button(br_reload_btn, "R", 0x1d3a52);
    net_button(br_home_btn, "H", 0x1d3a52);
    br_star_btn = (rect_t){ cx + cw - 92, y, 24, 22 };
    br_dl_btn = (rect_t){ cx + cw - 122, y, 26, 22 };
    br_find_btn = (rect_t){ cx + cw - 64, y, 26, 22 };
    br_go_btn = (rect_t){ cx + cw - 34, y, 28, 22 };
    br_url_rect = (rect_t){ cx + 124, y, cw - 124 - 130, 22 };
    net_button(br_star_btn, browser_bookmarked(br) ? "*" : ".", 0x1d3a52);
    net_button(br_dl_btn, "DL", 0x1d3a52);
    net_button(br_find_btn, "F", 0x1d3a52);
    net_button(br_go_btn, "Go", 0x1d3a52);
    const char *bar = br_field_active ? br_field : v->url;
    net_field_draw(br_url_rect, bar, br_field_active);
    if (!bar[0])
        gfx_text(br_url_rect.x + 5, br_url_rect.y + 7,
                 "Search or type a web address", C_MUTED, 1);
    /* A padlock is drawn only when the connection really authenticated. */
    if (v->secure)
        gfx_text(br_url_rect.x + br_url_rect.w - 11, br_url_rect.y + 7, "S", C_OK, 1);
    y += 27;

    /* status */
    char status[220];
    ksnprintf(status, sizeof status, "%s", v->status);
    gfx_text(cx + 8, y, status, v->failed ? C_ERR : (v->secure ? C_OK : C_DIM), 1);
    if (v->secure && v->cipher[0])
        gfx_text(cx + cw - 8 - (int)strlen(v->cipher) * 8, y, v->cipher, C_OK, 1);
    y += 13;

    /* bookmarks strip */
    br_mark_n = browser_mark_count(br);
    int shown = br_mark_n < 3 ? br_mark_n : 3;
    for (int i = 0; i < shown; i++) {
        int mw = (cw - 16) / shown;
        br_mark_rect[i] = (rect_t){ cx + 8 + i * mw, y, mw - 4, 16 };
        gfx_fill(br_mark_rect[i].x, br_mark_rect[i].y, br_mark_rect[i].w, 16, 0x121b28);
        text_fit_x(br_mark_rect[i].x + 4, br_mark_rect[i].y + 4,
                   browser_mark_title(br, i), C_ACCENT, br_mark_rect[i].w - 8);
    }
    if (shown) y += 19;

    br_page_rect = (rect_t){ cx + 1, y, cw - 2, cy + ch - y - 1 };
    if (br_page_rect.h < 40) br_page_rect.h = 40;
    if (br_page_rect.w < 40) br_page_rect.w = 40;
    browser_set_viewport(br, br_page_rect.w, br_page_rect.h);
    browser_paint(br, br_page_rect.x, br_page_rect.y, br_page_rect.w, br_page_rect.h);
    gfx_frame(br_page_rect.x - 1, br_page_rect.y - 1, br_page_rect.w + 2, br_page_rect.h + 2,
              0x1c2737);

    /* scrollbar */
    br_scroll_rect = (rect_t){ br_page_rect.x + br_page_rect.w - 9, br_page_rect.y, 9,
                               br_page_rect.h };
    int content = v->content_h * v->zoom / 100;
    if (content > br_page_rect.h) {
        gfx_fill(br_scroll_rect.x, br_scroll_rect.y, 9, br_page_rect.h, 0xe4e0d6);
        int thumb = br_page_rect.h * br_page_rect.h / content;
        if (thumb < 24) thumb = 24;
        int maxscroll = content - br_page_rect.h;
        int pos = maxscroll > 0 ? (br_page_rect.h - thumb) * v->scroll / maxscroll : 0;
        if (pos < 0) pos = 0;
        if (pos > br_page_rect.h - thumb) pos = br_page_rect.h - thumb;
        ui_fill_round(br_scroll_rect.x + 2, br_scroll_rect.y + pos, 5, thumb, 2, 0x8d8878);
    }

    /* find bar overlays the bottom of the page */
    if (v->find_open) {
        br_findbar = (rect_t){ br_page_rect.x + 16, br_page_rect.y + br_page_rect.h - 38,
                               br_page_rect.w - 32, 30 };
        if (br_findbar.w > 420) { br_findbar.x += (br_findbar.w - 420) / 2; br_findbar.w = 420; }
        gfx_fill(br_findbar.x, br_findbar.y, br_findbar.w, br_findbar.h, 0x122033);
        gfx_frame(br_findbar.x, br_findbar.y, br_findbar.w, br_findbar.h, C_ACCENT);
        br_findfield_rect = (rect_t){ br_findbar.x + 6, br_findbar.y + 5, br_findbar.w - 108, 20 };
        gfx_fill(br_findfield_rect.x, br_findfield_rect.y, br_findfield_rect.w, 20, 0xf3f1ea);
        gfx_text(br_findfield_rect.x + 4, br_findfield_rect.y + 6,
                 br_find_buf[0] ? br_find_buf : "find in page", 
                 br_find_buf[0] ? 0x111111 : 0x9a9488, 1);
        br_findnext_btn = (rect_t){ br_findbar.x + br_findbar.w - 96, br_findbar.y + 5, 54, 20 };
        br_findclose_btn = (rect_t){ br_findbar.x + br_findbar.w - 38, br_findbar.y + 5, 26, 20 };
        net_button(br_findnext_btn, "Next", 0x24425e);
        net_button(br_findclose_btn, "x", 0x24425e);
        if (v->find_total)
            gfx_text(br_findbar.x + 6, br_findbar.y + br_findbar.h + 3,
                     "Enter for the next match", C_MUTED, 1);
    }

    /* downloads list, toggled from the DL button in the toolbar */
    if (br_dl_open) {
        int dn = browser_download_count(br);
        int rows = dn < 6 ? dn : 6;
        br_dl_panel = (rect_t){ br_page_rect.x + br_page_rect.w - 274,
                                br_page_rect.y + 6, 260, 24 + (rows ? rows : 1) * 16 };
        if (br_dl_panel.x < br_page_rect.x) br_dl_panel.x = br_page_rect.x + 4;
        gfx_fill(br_dl_panel.x, br_dl_panel.y, br_dl_panel.w, br_dl_panel.h, 0x122033);
        gfx_frame(br_dl_panel.x, br_dl_panel.y, br_dl_panel.w, br_dl_panel.h, C_ACCENT);
        char dlhead[32];
        ksnprintf(dlhead, sizeof dlhead, "Downloads (%d)", v->downloads);
        gfx_text(br_dl_panel.x + 6, br_dl_panel.y + 6, dlhead, C_ACCENT, 1);
        if (!dn)
            gfx_text(br_dl_panel.x + 6, br_dl_panel.y + 24, "none yet", C_MUTED, 1);
        for (int i = 0; i < rows; i++)
            text_fit_x(br_dl_panel.x + 6, br_dl_panel.y + 24 + i * 16,
                       browser_download_name(br, i), 0xffffff, br_dl_panel.w - 12);
    }
}

static void ui_browser_click(window_t *w, int x, int y) {
    browser_ensure();
    const browser_view_t *v = brv();
    if (!v) return;
    for (int i = 0; i < v->tabs; i++) {
        if (!ui_hit(br_tab_rect[i], x, y)) continue;
        if (i == v->active && x >= br_tab_rect[i].x + br_tab_rect[i].w - 18) {
            browser_close_tab(br);
            return;
        }
        browser_select_tab(br, i);
        return;
    }
    if (ui_hit(br_newtab_btn, x, y)) { browser_new_tab(br); return; }
    if (ui_hit(br_back_btn, x, y)) { browser_back(br); return; }
    if (ui_hit(br_fwd_btn, x, y)) { browser_forward(br); return; }
    if (ui_hit(br_reload_btn, x, y)) { browser_reload(br); return; }
    if (ui_hit(br_dl_btn, x, y)) { br_dl_open = !br_dl_open; return; }
    if (br_dl_open && ui_hit(br_dl_panel, x, y)) return;
    if (ui_hit(br_home_btn, x, y)) { browser_home(br); return; }
    if (ui_hit(br_star_btn, x, y)) { browser_toggle_bookmark(br); return; }
    if (ui_hit(br_find_btn, x, y)) { browser_find_open(br, true); br_find_active = true; return; }
    if (ui_hit(br_go_btn, x, y)) {
        br_field_active = false;
        browser_go(br, br_field[0] ? br_field : brv()->url);
        return;
    }
    if (ui_hit(br_url_rect, x, y)) {
        br_field_active = true;
        br_find_active = false;
        ksnprintf(br_field, sizeof br_field, "%s", brv()->url);
        return;
    }
    for (int i = 0; i < br_mark_n && i < 3; i++)
        if (ui_hit(br_mark_rect[i], x, y)) { browser_open_mark(br, i); return; }
    if (v->find_open && ui_hit(br_findfield_rect, x, y)) { br_find_active = true; return; }
    if (v->find_open && ui_hit(br_findnext_btn, x, y)) { browser_find_next(br); return; }
    if (v->find_open && ui_hit(br_findclose_btn, x, y)) {
        browser_find_open(br, false);
        br_find_active = false;
        return;
    }
    if (ui_hit(br_scroll_rect, x, y)) {
        int content = v->content_h * v->zoom / 100;
        int maxscroll = content - br_page_rect.h;
        if (maxscroll > 0) {
            int rel = y - br_page_rect.y;
            browser_scroll_to(br, rel * maxscroll / br_page_rect.h);
        }
        return;
    }
    if (ui_hit(br_page_rect, x, y)) {
        br_field_active = false;
        br_find_active = false;
        browser_click(br, x - br_page_rect.x, y - br_page_rect.y);
        return;
    }
    br_field_active = false;
    br_find_active = false;
}

static void ui_browser_key(const in_event *ev) {
    browser_ensure();
    const browser_view_t *v = brv();
    if (!v) return;
    if (ev->type == IN_CTRL_F) {
        browser_find_open(br, true);
        br_find_active = true;
        br_find_buf[0] = 0;
        dirty_win(&wins[W_BROWSER]);
        return;
    }
    if (ev->type == IN_CTRL_T) { browser_new_tab(br); dirty_win(&wins[W_BROWSER]); return; }
    if (ev->type == IN_CTRL_W) { browser_close_tab(br); dirty_win(&wins[W_BROWSER]); return; }
    if (ev->type == IN_CTRL_R) { browser_reload(br); dirty_win(&wins[W_BROWSER]); return; }
    if (br_find_active) {
        size_t n = strlen(br_find_buf);
        if (ev->type == IN_CHAR) {
            if (n + 1 < sizeof br_find_buf) {
                br_find_buf[n] = ev->ch;
                br_find_buf[n + 1] = 0;
                browser_find_set(br, br_find_buf);
            }
        } else if (ev->type == IN_BACKSPACE) {
            if (n) br_find_buf[n - 1] = 0;
            browser_find_set(br, br_find_buf);
        } else if (ev->type == IN_ENTER) {
            browser_find_next(br);
        } else if (ev->type == IN_ESC) {
            br_find_active = false;
            browser_find_open(br, false);
        }
        dirty_win(&wins[W_BROWSER]);
        return;
    }
    if (br_field_active) {
        size_t len = strlen(br_field);
        if (ev->type == IN_CHAR) {
            if (len + 1 < sizeof br_field) {
                br_field[len] = ev->ch;
                br_field[len + 1] = 0;
            }
        } else if (ev->type == IN_BACKSPACE) {
            if (len) br_field[len - 1] = 0;
        } else if (ev->type == IN_ENTER) {
            br_field_active = false;
            browser_go(br, br_field);
            return;
        } else if (ev->type == IN_ESC) {
            br_field_active = false;
        }
        dirty_win(&wins[W_BROWSER]);
        return;
    }
    switch (ev->type) {
    case IN_CTRL_L:
        br_field_active = true;
        br_find_active = false;
        ksnprintf(br_field, sizeof br_field, "%s", v->url);
        break;
    case IN_CTRL_D: browser_toggle_bookmark(br); break;
    case IN_CTRL_S: browser_download(br); break;
    case IN_F12:
        browser_find_open(br, true);
        br_find_active = true;
        br_find_buf[0] = 0;
        break;
    case IN_CHAR:
        if (ev->ch == '/') {
            browser_find_open(br, true);
            br_find_active = true;
            br_find_buf[0] = 0;
        } else if (ev->ch == '+') {
            browser_zoom(br, 1);
        } else if (ev->ch == '-') {
            browser_zoom(br, -1);
        } else {
            br_field_active = true;
            br_field[0] = ev->ch;
            br_field[1] = 0;
        }
        break;
    default:
        browser_key(br, ev);
        break;
    }
    dirty_win(&wins[W_BROWSER]);
}

/* ---------------------------------------------------------------- toasts */

static void toast(const char *msg) {
    strncpy(toast_msg, msg, sizeof toast_msg - 1);
    toast_msg[sizeof toast_msg - 1] = 0;
    toast_until = arch_ticks_ms() + 3000;
    if (!toast_active) {
        toast_active = true;
        toast_rect = (rect_t){ sw - 336, sh - PANEL_H - 46, 324, 34 };
        dirty_add(toast_rect.x - 4, toast_rect.y - 4, toast_rect.w + 8, toast_rect.h + 8);
        desktop_present();
    } else {
        dirty_add(toast_rect.x - 4, toast_rect.y - 4, toast_rect.w + 8, toast_rect.h + 8);
    }
}

static void draw_toast(void) {
    if (!toast_active) return;
    fill_round(toast_rect.x, toast_rect.y, toast_rect.w, toast_rect.h, 8, 0x05090f);
    fill_round(toast_rect.x + 1, toast_rect.y + 1, toast_rect.w - 2, toast_rect.h - 2,
               7, C_TOAST);
    gfx_fill(toast_rect.x + 1, toast_rect.y + 8, 3, toast_rect.h - 16, C_ACCENT);
    gfx_text(toast_rect.x + 14, toast_rect.y + 13, toast_msg, C_TEXT, 1);
}

/* ---------------------------------------------------------------- launcher */

typedef struct {
    char name[44];
    char platform[28];
    char badge[8];
    uint32_t color;
    int win;
    int app;
} launch_item_t;

#define LI_MAX (8 + APPS_MAX)
static launch_item_t li[LI_MAX];
static int li_count;
static int launcher_scroll;
static int launcher_cols, launcher_visible;
static rect_t launch_tile[LI_MAX];

static bool contains_ci(const char *hay, const char *needle) {
    if (!*needle) return true;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n) {
            char a = p[i], b = needle[i];
            if (!a) break;
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 32);
            if (a != b) break;
            i++;
        }
        if (i == n) return true;
    }
    return false;
}

static void launcher_build(void) {
    li_count = 0;
    struct { const char *name; const char *plat; int win; uint32_t color; char glyph; } builtin[] = {
        { "Terminal", "built in - conch", W_TERM, 0x56d68b, 'T' },
        { "Files", "home folder", W_FILES, 0x5ec8f2, 'F' },
        { "Editor", "save to disk", W_EDITOR, 0x8b7cf6, 'E' },
        { "System", "memory + storage", W_SYS, 0xf0a050, 'S' },
        { "Sections", "soft reboot", W_SECTIONS, 0xe06c9c, 'R' },
        { "Network", "address + servers", W_NET, 0x62c9f5, 'N' },
        { "Browser", "web pages", W_BROWSER, 0x7ed0a8, 'W' },
        { "Settings", "input + windows", W_SETTINGS, 0x9ab0c6, 'G' },
    };
    for (size_t i = 0; i < ARRAY_LEN(builtin) && li_count < (int)ARRAY_LEN(li); i++) {
        if (!contains_ci(builtin[i].name, launcher_query)) continue;
        launch_item_t *e = &li[li_count++];
        memset(e, 0, sizeof *e);
        strncpy(e->name, builtin[i].name, sizeof e->name - 1);
        strncpy(e->platform, builtin[i].plat, sizeof e->platform - 1);
        strcpy(e->badge, "APP");
        e->color = builtin[i].color;
        e->win = builtin[i].win;
        e->app = -1;
    }
    for (int i = 0; i < apps_count() && li_count < (int)ARRAY_LEN(li); i++) {
        const app_entry_t *a = apps_at(i);
        if (!contains_ci(a->name, launcher_query) && !contains_ci(a->slug, launcher_query)) continue;
        launch_item_t *e = &li[li_count++];
        memset(e, 0, sizeof *e);
        strncpy(e->name, a->name, sizeof e->name - 1);
        strncpy(e->platform, a->platform, sizeof e->platform - 1);
        strcpy(e->badge, a->runnable ? "RUN" : "INFO");
        e->color = a->runnable ? icon_color(a->slug) : C_WARN;
        e->win = -1;
        e->app = i;
    }
    if (launcher_sel >= li_count) launcher_sel = li_count ? li_count - 1 : 0;
    launcher_cols = sw >= 900 ? 4 : 3;
    int maxrows = (sh - PANEL_H - 170) / 100;
    if (maxrows < 1) maxrows = 1;
    if (maxrows > 4) maxrows = 4;
    int rows = (li_count + launcher_cols - 1) / launcher_cols;
    if (rows < 1) rows = 1;
    if (rows > maxrows) rows = maxrows;
    launcher_visible = launcher_cols * rows;
    if (launcher_scroll > li_count - 1) launcher_scroll = li_count > 0 ? li_count - 1 : 0;
    launcher_scroll -= launcher_scroll % launcher_cols;
    if (launcher_scroll < 0) launcher_scroll = 0;
}

static void launcher_ensure_visible(void) {
    if (!launcher_visible) return;
    if (launcher_sel < launcher_scroll) launcher_scroll = launcher_sel - (launcher_sel % launcher_cols);
    if (launcher_sel >= launcher_scroll + launcher_visible) launcher_scroll += launcher_cols;
    int maxscroll = li_count - 1;   /* the last page may be partial */
    if (maxscroll < 0) maxscroll = 0;
    if (launcher_scroll > maxscroll) launcher_scroll = maxscroll;
    launcher_scroll -= launcher_scroll % launcher_cols;
    if (launcher_scroll < 0) launcher_scroll = 0;
}

static void launch_item(int idx) {
    if (idx < 0 || idx >= li_count) return;
    launch_item_t *e = &li[idx];
    launcher_open = false;
    dirty_full();
    if (e->win >= 0) {
        open_window(e->win);
        desktop_present();
        return;
    }
    const app_entry_t *a = apps_at(e->app);
    if (!a) return;
    char cmd[160];
    ksnprintf(cmd, sizeof cmd, "app run %s", a->slug);
    run_command(cmd);
    char msg[96];
    ksnprintf(msg, sizeof msg, "Launched %s", a->name);
    toast(msg);
}

static void launcher_key(const in_event *ev) {
    switch (ev->type) {
    case IN_ESC: launcher_open = false; dirty_full(); break;
    case IN_CHAR: {
        size_t n = strlen(launcher_query);
        if (n + 1 < sizeof launcher_query) {
            launcher_query[n] = ev->ch;
            launcher_query[n + 1] = 0;
            launcher_sel = 0;
            launcher_scroll = 0;
            launcher_build();
            dirty_full();
        }
        break;
    }
    case IN_BACKSPACE: {
        size_t n = strlen(launcher_query);
        if (n) { launcher_query[n - 1] = 0; launcher_sel = 0; launcher_scroll = 0; launcher_build(); dirty_full(); }
        break;
    }
    case IN_ENTER: launch_item(launcher_sel); break;
    case IN_LEFT: if (launcher_sel > 0) { launcher_sel--; launcher_ensure_visible(); dirty_full(); } break;
    case IN_RIGHT: if (launcher_sel + 1 < li_count) { launcher_sel++; launcher_ensure_visible(); dirty_full(); } break;
    case IN_UP: if (launcher_sel >= launcher_cols) { launcher_sel -= launcher_cols; launcher_ensure_visible(); dirty_full(); } break;
    case IN_DOWN: if (launcher_sel + launcher_cols < li_count) { launcher_sel += launcher_cols; launcher_ensure_visible(); dirty_full(); } break;
    default: break;
    }
}

static void launcher_geom(int *x0, int *y0, int *card_w, int *card_h,
                         int *cols, int *tw) {
    launcher_build();
    int c = sw >= 900 ? 4 : 3;
    if (li_count < c) c = li_count ? li_count : 1;
    int pad = 26;
    int w = imin(sw - 80, c * 188 + pad * 2);
    int rows = (li_count + c - 1) / c;
    if (rows < 1) rows = 1;
    int maxrows = (sh - PANEL_H - 170) / 100;
    if (maxrows < 1) maxrows = 1;
    if (maxrows > 4) maxrows = 4;
    if (rows > maxrows) rows = maxrows;
    int h = 94 + rows * 100 + 40;
    *x0 = (sw - w) / 2;
    *y0 = imax(28, (sh - PANEL_H - h) / 2 - 10);
    *card_w = w;
    *card_h = h;
    *cols = c;
    *tw = (w - pad * 2 - (c - 1) * 12) / c;
}

static void launcher_tiles(void) {
    int x0, y0, cw, ch, cols, tw;
    launcher_geom(&x0, &y0, &cw, &ch, &cols, &tw);
    for (int i = 0; i < LI_MAX; i++) launch_tile[i] = (rect_t){ 0, 0, 0, 0 };
    int last = launcher_scroll + cols * ((ch - 134) / 100);
    if (last > li_count) last = li_count;
    for (int i = launcher_scroll; i < last; i++) {
        int r = (i - launcher_scroll) / cols, c = (i - launcher_scroll) % cols;
        launch_tile[i] = (rect_t){ x0 + 26 + c * (tw + 12), y0 + 88 + r * 100, tw, 88 };
    }
}

static void draw_launcher(void) {
    int card_x, card_y, card_w, card_h, cols, tw;
    launcher_geom(&card_x, &card_y, &card_w, &card_h, &cols, &tw);
    launcher_tiles();
    gfx_fill(0, 0, sw, sh, 0x05080e);
    int pad = 26;

    fill_round(card_x + 8, card_y + 12, card_w, card_h, 16, 0x03060b);
    fill_round(card_x, card_y, card_w, card_h, 16, 0x101a28);
    gfx_round_frame(card_x, card_y, card_w, card_h, 0x2b3f57);
    gfx_text(card_x + pad, card_y + 20, "Applications", C_TEXT, 2);

    int search_y = card_y + 46;
    int search_h = 28;
    fill_round(card_x + pad, search_y, card_w - pad * 2, search_h, 8, 0x0a121d);
    gfx_round_frame(card_x + pad, search_y, card_w - pad * 2, search_h, 0x263a52);
    gfx_text(card_x + pad + 10, search_y + 10,
             launcher_query[0] ? launcher_query : "Search applications",
             launcher_query[0] ? C_TEXT : C_MUTED, 1);
    if ((arch_ticks_ms() / 500) & 1) {
        int w = gfx_text_width(launcher_query, 1);
        gfx_fill(card_x + pad + 10 + w, search_y + 9, 1, 10, C_ACCENT);
    }

    int first = launcher_scroll;
    int last = first + launcher_cols * (((card_h - 134) / 100));
    if (last > li_count) last = li_count;
    for (int i = first; i < last; i++) {
        rect_t *r = &launch_tile[i];
        bool sel = i == launcher_sel;
        fill_round(r->x, r->y, r->w, r->h, 10, sel ? 0x223a56 : 0x162335);
        gfx_round_frame(r->x, r->y, r->w, r->h, sel ? C_ACCENT : 0x263a52);
        draw_square_icon(r->x + 12, r->y + 12, 30, li[i].color, li[i].name[0]);
        text_fit(r->x + 52, r->y + 18, li[i].name, sel ? 0xffffff : C_TEXT, r->w - 64);
        text_fit(r->x + 12, r->y + 50, li[i].platform, C_DIM, r->w - 24);
        uint32_t bc = !strcmp(li[i].badge, "RUN") ? C_OK :
                      !strcmp(li[i].badge, "INFO") ? C_WARN : C_ACCENT;
        gfx_text(r->x + r->w - 40, r->y + 68, li[i].badge, bc, 1);
    }

    if (!li_count)
        gfx_text(card_x + pad, card_y + 110, "No application matches that search.", C_DIM, 1);
    if (li_count > launcher_visible) {
        char range[40];
        int end = launcher_scroll + launcher_visible;
        if (end > li_count) end = li_count;
        ksnprintf(range, sizeof range, "%d-%d of %d", launcher_scroll + 1, end, li_count);
        int rw = gfx_text_width(range, 1);
        gfx_text(card_x + card_w - pad - rw, card_y + card_h - 26, range, C_MUTED, 1);
    }
    gfx_text(card_x + pad, card_y + card_h - 26,
             "type to filter  -  arrows select  -  Enter launches  -  Esc closes",
             C_MUTED, 1);
}

static bool launcher_click(int x, int y) {
    launcher_build();
    launcher_tiles();
    for (int i = 0; i < li_count; i++) {
        rect_t *r = &launch_tile[i];
        if (!r->w) continue;
        if (x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h) {
            launcher_sel = i;
            launch_item(i);
            return true;
        }
    }
    return true;   /* modal: swallow clicks outside the tiles */
}

/* -------------------------------------------------------------- taskbar */

static void panel_layout(void) {
    int py = sh - PANEL_H;
    apps_btn = (rect_t){ 10, py + 6, 78, 28 };

    /* Right cluster, from the clock inward.  SET and KBD are reserved before
     * any window pill: a touch-only machine has no other way to open the
     * keyboard or turn the panel off.  The layout is guaranteed down to about
     * 410 px; below that it cannot fit all of its controls. */
    int right = sw - 10;
    clock_rect = (rect_t){ right - 96, py + 4, 96, 32 };
    right -= 104;
    disk_rect = (rect_t){ right - 104, py + 6, 104, 28 };
    right -= 112;
    set_btn = (rect_t){ right - 44, py + 6, 44, 28 };
    right -= 52;
    kbd_btn = (rect_t){ right - 44, py + 6, 44, 28 };
    right -= 52;

    /* One pill per *open* window.  Closed windows used to reserve a slot and
     * leave a gap, which pushed the pills under the right cluster as soon as
     * more than a few were open. */
    int open_idx[W_COUNT], n = 0;
    for (int i = 0; i < W_COUNT; i++) {
        win_btn[i] = (rect_t){ 0, 0, 0, 0 };
        if (wins[i].open) open_idx[n++] = i;
    }
    int bx = 96;
    int avail = right - bx;
    if (avail < 0) avail = 0;
    if (avail < 60) n = 0;   /* narrower than one pill: let the launcher do it */
    int gap = 6;
    int bw = n ? avail / n - gap : 0;
    if (bw > 126) bw = 126;
    if (bw < 36) { gap = 2; bw = n ? avail / n - gap : 0; }
    if (bw < 28) bw = 28;
    int fit = n;
    if (n > 0) {
        int room = (avail + gap) / (bw + gap);
        if (room < 1) room = 1;
        if (fit > room) fit = room;
    }
    for (int k = 0; k < fit; k++) {
        int idx = open_idx[k];
        if (k == fit - 1 && fit < n) {
            bool focus_visible = false;
            for (int j = 0; j < fit - 1; j++) if (open_idx[j] == focus) focus_visible = true;
            if (!focus_visible && focus >= 0 && focus < W_COUNT && wins[focus].open)
                idx = focus;
        }
        win_btn[idx] = (rect_t){ bx + k * (bw + gap), py + 6, bw, 28 };
    }
}

static void draw_panel(void) {
    panel_layout();
    gfx_fill(0, sh - PANEL_H, sw, PANEL_H, C_PANEL);
    gfx_hline(0, sh - PANEL_H, sw, 0x22334a);
    gfx_hline(0, sh - PANEL_H + 1, sw, 0x101a28);

    gfx_fill(apps_btn.x, apps_btn.y, apps_btn.w, apps_btn.h,
             launcher_open ? 0x24425e : C_BTN);
    gfx_round_frame(apps_btn.x, apps_btn.y, apps_btn.w, apps_btn.h,
                    launcher_open ? C_ACCENT : 0x2b3f57);
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
            gfx_fill(apps_btn.x + 11 + i * 6, apps_btn.y + 10 + j * 6, 4, 4, C_ACCENT);
    gfx_text(apps_btn.x + 28, apps_btn.y + 10, "APPS", C_TEXT, 1);

    for (int i = 0; i < W_COUNT; i++) {
        /* A window can be open without a pill when space ran out; its rect is
         * zero, and drawing it anyway would put an icon at the screen corner. */
        if (!wins[i].open || win_btn[i].w <= 0) continue;
        rect_t *r = &win_btn[i];
        bool act = focus == i && !wins[i].minimized;
        gfx_fill(r->x, r->y, r->w, r->h, act ? 0x223a56 : (wins[i].minimized ? 0x0d1520 : C_BTN));
        gfx_round_frame(r->x, r->y, r->w, r->h, act ? C_ACCENT : 0x2b3f57);
        if (r->w >= 54) {
            int icon_w = r->w >= 86 ? 18 : 0;
            if (icon_w)
                draw_square_icon(r->x + 6, r->y + 8, 12, act ? C_ACCENT : 0x4d637d,
                                 wins[i].title[0] >= 'a' ? (char)(wins[i].title[0] - 32) : wins[i].title[0]);
            char label[16];
            int maxc = (r->w - 8 - icon_w) / 8;
            if (maxc > (int)sizeof label - 1) maxc = (int)sizeof label - 1;
            int n = 0;
            for (const char *p = wins[i].title; *p && n < maxc; p++) label[n++] = *p;
            label[n] = 0;
            gfx_text(r->x + 6 + icon_w, r->y + 10, label, act ? 0xffffff : C_DIM, 1);
        } else {
            /* Narrow screens get icon-only pills rather than two clipped
             * letters; the title bar and launcher still name the app. */
            fill_round(r->x + (r->w - 12) / 2, r->y + 8, 12, 12, 3,
                       act ? C_ACCENT : 0x4d637d);
        }
    }

    gfx_fill(kbd_btn.x, kbd_btn.y, kbd_btn.w, kbd_btn.h, osk_open ? 0x24425e : C_BTN);
    gfx_round_frame(kbd_btn.x, kbd_btn.y, kbd_btn.w, kbd_btn.h, 0x2b3f57);
    gfx_text(kbd_btn.x + 10, kbd_btn.y + 10, "KBD", osk_open ? C_TEXT : C_DIM, 1);

    gfx_fill(set_btn.x, set_btn.y, set_btn.w, set_btn.h,
             (wins[W_SETTINGS].open && focus == W_SETTINGS) ? 0x24425e : C_BTN);
    gfx_round_frame(set_btn.x, set_btn.y, set_btn.w, set_btn.h, 0x2b3f57);
    gfx_text(set_btn.x + 10, set_btn.y + 10, "SET", C_DIM, 1);

    gfx_fill(disk_rect.x, disk_rect.y, disk_rect.w, disk_rect.h, C_BTN);
    gfx_round_frame(disk_rect.x, disk_rect.y, disk_rect.w, disk_rect.h, 0x2b3f57);
    const store_info_t *si = store_info();
    fill_round(disk_rect.x + 9, disk_rect.y + 11, 6, 6, 3,
               !store_ready() ? C_WARN : si->last_ok ? C_OK : C_ERR);
    char disk[24];
    if (store_ready())
        ksnprintf(disk, sizeof disk, "%luM DISK",
                  (unsigned long)(((uint64_t)si->capacity_bytes + (1u << 20) - 1) >> 20));
    else
        ksnprintf(disk, sizeof disk, "NO DISK");
    gfx_text(disk_rect.x + 22, disk_rect.y + 10, disk, C_TEXT, 1);

    gfx_text(clock_rect.x + 8, clock_rect.y + 6, clock_text, C_TEXT, 1);
    gfx_text(clock_rect.x + 8, clock_rect.y + 19, date_text, C_MUTED, 1);
}

/* ------------------------------------------------------------- window UI */

static int paint_x0, paint_y0, paint_x1, paint_y1;

static void draw_window(window_t *w) {
    if (!w->open || w->minimized) return;
    if (w->x + w->w + 12 < paint_x0 || w->y + w->h + 14 < paint_y0 ||
        w->x > paint_x1 || w->y > paint_y1) return;
    bool focused = (focus == (int)(w - wins));
    gfx_fill(w->x + 8, w->y + 10, w->w, w->h, 0x04070c);
    gfx_fill(w->x + 4, w->y + 5, w->w, w->h, 0x060a11);

    /* Clip every window to its own frame.  A resize can shorten a window
     * below its text's natural width; without this the overflow would be
     * painted over the wallpaper or an adjacent window. */
    int cx0 = w->x > paint_x0 ? w->x : paint_x0;
    int cy0 = w->y > paint_y0 ? w->y : paint_y0;
    int cx1 = w->x + w->w < paint_x1 ? w->x + w->w : paint_x1;
    int cy1 = w->y + w->h < paint_y1 ? w->y + w->h : paint_y1;
    if (cx1 <= cx0 || cy1 <= cy0) return;
    gfx_set_clip(cx0, cy0, cx1, cy1);

    fill_round(w->x, w->y, w->w, w->h, 9, focused ? C_BORDER_F : C_BORDER);
    fill_round(w->x + 1, w->y + 1, w->w - 2, w->h - 2, 8, C_CARD);

    fill_round(w->x + 1, w->y + 1, w->w - 2, TITLE_H + 8, 8,
               focused ? C_TITLEF : C_TITLE);
    gfx_fill(w->x + 1, w->y + TITLE_H - 2, w->w - 2, 2,
             focused ? C_TITLEF : C_TITLE);
    draw_square_icon(w->x + 10, w->y + 8, 14, icon_color(w->id), w->title[0]);
    gfx_text(w->x + 32, w->y + 11, w->title, focused ? 0xffffff : C_DIM, 1);

    rect_t tb[3];
    title_button_rects(w, tb);
    for (int i = 0; i < 3; i++) {
        bool hot = hover_win == (int)(w - wins) && hover_part == i + 1;
        uint32_t c = i == 2 ? C_ERR : i == 1 ? C_OK : C_WARN;
        if (hot) fill_round(tb[i].x, tb[i].y, TITLE_BTN, TITLE_BTN, 5, 0x24384f);
        int dx = tb[i].x + 2, dy = tb[i].y + 2;
        fill_round(dx, dy, 16, 16, 5, focused ? c : 0x3b4656);
        uint32_t gl = 0x101820;
        if (i == 0) {
            gfx_fill(dx + 4, dy + 7, 8, 2, gl);
        } else if (i == 1) {
            gfx_frame(dx + 4, dy + 4, 8, 8, gl);
        } else {
            for (int k = 0; k < 8; k++) {
                gfx_put(dx + 4 + k, dy + 4 + k, gl);
                gfx_put(dx + 11 - k, dy + 4 + k, gl);
            }
        }
    }
    gfx_hline(w->x + 1, w->y + TITLE_H, w->w - 2, 0x1c2737);

    int i = (int)(w - wins);
    switch (i) {
    case W_TERM: draw_term(w); break;
    case W_FILES: draw_files(w); break;
    case W_EDITOR: draw_editor(w); break;
    case W_SYS: draw_sys(w); break;
    case W_SECTIONS: draw_sections(w); break;
    case W_NET: draw_net(w); break;
    case W_BROWSER: draw_browser(w); break;
    case W_SETTINGS: draw_settings(w); break;
    default: break;
    }

    /* The grip is always visible, brighter while the pointer is on it, so a
     * resizable window can be recognised without trying the border. */
    int gx = w->x + w->w - GRIP - 2, gy = w->y + w->h - GRIP - 2;
    bool grip_hot = hover_win == i && hover_part == 4;
    uint32_t gc = grip_hot ? C_ACCENT : (focused ? 0x4a6683 : 0x2f3d4f);
    for (int k = 0; k < 3; k++) {
        int x0 = gx + GRIP - 1;
        int y0 = gy + GRIP - 3 - k * 4;
        for (int n = 0; n < 3 + k * 2; n++) gfx_put(x0 - n, y0 - n, gc);
    }
    gfx_set_clip(paint_x0, paint_y0, paint_x1, paint_y1);
}

static void open_window(int idx) {
    if (idx < 0 || idx >= W_COUNT) return;
    if (idx == W_EDITOR && !editor_path[0] && fs_lookup("/home/user/welcome.txt")) {
        editor_open("/home/user/welcome.txt");   /* never show an empty editor */
        return;
    }
    wins[idx].open = true;
    wins[idx].minimized = false;
    focus = idx;
    raise_window(idx);
    if (idx == W_FILES) files_rebuild();
    if (idx == W_NET) net_fields_reset();
    if (idx == W_BROWSER) { browser_ensure(); br_field_active = false; }
    dirty_full();
}

static void close_window(int idx) {
    if (idx < 0 || idx >= W_COUNT) return;
    if (idx == W_EDITOR && editor_modified) {
        editor_save();
        if (editor_modified) { toast("Save failed: editor kept open"); return; }
    }
    wins[idx].open = false;
    wins[idx].minimized = false;
    if (focus == idx) {
        focus = -1;
        for (int i = zcount - 1; i >= 0; i--)
            if (wins[zorder[i]].open && !wins[zorder[i]].minimized) { focus = zorder[i]; break; }
        if (focus < 0 && wins[W_TERM].open && !wins[W_TERM].minimized) focus = W_TERM;
    }
    dirty_full();
}

static void minimize_window(int idx) {
    if (idx < 0 || idx >= W_COUNT || !wins[idx].open) return;
    wins[idx].minimized = true;
    if (focus == idx) {
        focus = -1;
        for (int i = zcount - 1; i >= 0; i--)
            if (wins[zorder[i]].open && !wins[zorder[i]].minimized) { focus = zorder[i]; break; }
        if (focus < 0 && wins[W_TERM].open && !wins[W_TERM].minimized) focus = W_TERM;
    }
    dirty_full();
    desktop_present();
}

static void toggle_maximize(int idx) {
    window_t *w = &wins[idx];
    resize_win = -1;
    w->minimized = false;
    if (!w->maximized) {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        w->x = 8; w->y = 8; w->w = sw - 16; w->h = sh - PANEL_H - 16;
        w->maximized = true;
    } else {
        w->x = w->rx; w->y = w->ry; w->w = w->rw; w->h = w->rh;
        w->maximized = false;
    }
    dirty_full();
    desktop_present();
}

/* ---------------------------------------------------------------- cursor */

static void cursor_arrow(int x, int y, uint32_t color) {
    for (int r = 0; r < 11; r++) gfx_hline(x, y + r, r + 1, color);
    gfx_fill(x + 3, y + 11, 3, 7, color);
    gfx_fill(x + 2, y + 11, 1, 2, color);
}

static void cursor_shape(int x, int y, uint32_t color) {
    switch (cursor_kind) {
    case 1:
        gfx_hline(x + 2, y + 8, 12, color);
        gfx_vline(x, y + 5, 7, color);
        gfx_vline(x + 15, y + 5, 7, color);
        gfx_hline(x, y + 4, 4, color);
        gfx_hline(x + 12, y + 4, 4, color);
        break;
    case 2:
        gfx_vline(x + 8, y + 2, 14, color);
        gfx_hline(x + 5, y, 7, color);
        gfx_hline(x + 5, y + 17, 7, color);
        gfx_vline(x + 4, y + 1, 2, color);
        gfx_vline(x + 12, y + 1, 2, color);
        break;
    case 3:
        for (int i = 0; i < 12; i++) {
            gfx_put(x + 2 + i, y + 4 + i, color);
            gfx_put(x + 1 + i, y + 4 + i, color);
        }
        gfx_hline(x, y + 3, 4, color);
        gfx_vline(x + 14, y + 12, 4, color);
        break;
    case 4:
        for (int i = 0; i < 12; i++) {
            gfx_put(x + 14 - i, y + 4 + i, color);
            gfx_put(x + 15 - i, y + 4 + i, color);
        }
        gfx_hline(x + 12, y + 3, 4, color);
        gfx_vline(x + 1, y + 12, 4, color);
        break;
    default:
        cursor_arrow(x, y, color);
        break;
    }
}

static void cursor_draw(void) {
    if (!ready) return;
    int x = want_x, y = want_y;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > sw - CUR_W) x = sw - CUR_W;
    if (y > sh - CUR_H) y = sh - CUR_H;
    gfx_save_rect(cursor_bg, x, y, CUR_W, CUR_H);
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++)
            if (dx || dy) {
                int k = cursor_kind;
                cursor_kind = k;
                cursor_shape(x + dx, y + dy, 0x05070a);
            }
    cursor_shape(x, y, 0xf4f8ff);
    cursor_x = x;
    cursor_y = y;
    cursor_on = true;
}

static void cursor_erase(void) {
    if (!cursor_on) return;
    gfx_restore_rect(cursor_bg, cursor_x, cursor_y, CUR_W, CUR_H);
    cursor_on = false;
}

/* ------------------------------------------------------------- painting */

static void paint_rect(int x, int y, int w, int h) {
    paint_x0 = x; paint_y0 = y; paint_x1 = x + w; paint_y1 = y + h;
    gfx_set_clip(x, y, x + w, y + h);
    draw_wallpaper();
    for (int i = 0; i < zcount; i++)
        if (wins[zorder[i]].open) draw_window(&wins[zorder[i]]);
    draw_panel();
    if (launcher_open) draw_launcher();
    if (osk_open) draw_osk();
    draw_toast();
    if (snap_preview) {
        rect_t sr;
        int minw = (drag_win >= 0 && drag_win < W_COUNT) ? wins[drag_win].min_w : 0;
        snap_rect(snap_preview, minw, &sr);
        gfx_frame(sr.x, sr.y, sr.w, sr.h, C_ACCENT);
        gfx_frame(sr.x + 1, sr.y + 1, sr.w - 2, sr.h - 2, 0x2c5a7a);
        for (int yy = sr.y + 6; yy < sr.y + sr.h - 6; yy += 8)
            gfx_hline(sr.x + 6, yy, sr.w - 12, 0x24425e);
    }
    gfx_clear_clip();
}

void desktop_present(void) {
    if (!ready) return;
    if (!full_dirty && ndirty == 0) return;
    cursor_erase();
    uint64_t before = gfx_info()->pixels;
    if (full_dirty) {
        full_dirty = false;
        ndirty = 0;
        paint_rect(0, 0, sw, sh);
    } else {
        for (int i = 0; i < ndirty; i++)
            paint_rect(dirty[i].x, dirty[i].y, dirty[i].w, dirty[i].h);
        ndirty = 0;
    }
    pixel_count += gfx_info()->pixels - before;
    gfx_flush();
    frame_count++;
    cursor_draw();
    gfx_flush();
}

/* ------------------------------------------------------------- pointer */

static window_t *win_at(int x, int y) {
    for (int i = zcount - 1; i >= 0; i--) {
        window_t *w = &wins[zorder[i]];
        if (!w->open || w->minimized) continue;
        if (x >= w->x && y >= w->y && x < w->x + w->w && y < w->y + w->h) return w;
    }
    return NULL;
}

/* The on-screen keyboard is drawn above every window, so the hover test must
 * not highlight a title button hidden behind it.  This only checks the panel
 * rectangle; osk_hit() would press a key. */
static bool osk_contains(int x, int y) {
    if (!osk_open) return false;
    osk_key_t keys[64];
    int bx, by, bw, bh;
    osk_layout(keys, &bx, &by, &bw, &bh);
    return x >= bx && y >= by && x < bx + bw && y < by + bh;
}

static void hover_dirty(const window_t *w) {
    if (!w || !w->open) return;
    dirty_add(w->x, w->y, w->w, TITLE_H + 2);
    dirty_add(w->x + w->w - GRIP - 10, w->y + w->h - GRIP - 10, GRIP + 12, GRIP + 12);
}

static void update_hover(int x, int y) {
    int nw = -1, np = 0;
    if (!launcher_open && !osk_contains(x, y) && y < sh - PANEL_H) {
        window_t *w = win_at(x, y);
        if (w) {
            nw = (int)(w - wins);
            np = title_button_at(w, x, y);
            if (!np && grip_hit(w, x, y)) np = 4;
        }
    }
    if (nw == hover_win && np == hover_part) return;
    if (hover_win >= 0) hover_dirty(&wins[hover_win]);
    hover_win = nw;
    hover_part = np;
    if (hover_win >= 0) hover_dirty(&wins[hover_win]);
}

static void panel_click(int x, int y) {
    panel_layout();
    if (x >= apps_btn.x && x < apps_btn.x + apps_btn.w &&
        y >= apps_btn.y && y < apps_btn.y + apps_btn.h) {
        launcher_open = !launcher_open;
        launcher_sel = 0;
        launcher_scroll = 0;
        launcher_query[0] = 0;
        launcher_build();
        dirty_full();
        return;
    }
    if (x >= kbd_btn.x && x < kbd_btn.x + kbd_btn.w &&
        y >= kbd_btn.y && y < kbd_btn.y + kbd_btn.h) {
        set_osk(!osk_open);
        return;
    }
    if (x >= set_btn.x && x < set_btn.x + set_btn.w &&
        y >= set_btn.y && y < set_btn.y + set_btn.h) {
        open_window(W_SETTINGS);
        return;
    }
    if (x >= disk_rect.x && x < disk_rect.x + disk_rect.w) {
        open_window(W_SYS);
        return;
    }
    for (int i = 0; i < W_COUNT; i++) {
        if (!wins[i].open) continue;
        rect_t *r = &win_btn[i];
        if (x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h) {
            if (focus == i && !wins[i].minimized) minimize_window(i);
            else open_window(i);
            return;
        }
    }
}

static uint64_t last_title_ms;
static int last_title_win = -1;

static void pointer_press(int x, int y) {
    if (launcher_open) { launcher_click(x, y); return; }
    if (osk_open && osk_hit(x, y)) return;
    if (y >= sh - PANEL_H) { panel_click(x, y); return; }

    window_t *w = win_at(x, y);
    if (!w) return;
    int idx = (int)(w - wins);
    if (focus != idx) {
        focus = idx;
        raise_window(idx);
        dirty_full();
    }
    /* Buttons win over the border: the 8 px edge band overlaps the top and
     * right pixels of the title buttons, and resizing there would be wrong. */
    int tb = title_button_at(w, x, y);
    if (tb == 3) { close_window(idx); return; }
    if (tb == 2) { toggle_maximize(idx); return; }
    if (tb == 1) { minimize_window(idx); return; }

    /* The whole painted grip is a resize target, not only the 8 px border
     * under its last diagonal. */
    int edge = grip_hit(w, x, y) ? (EDGE_RIGHT | EDGE_BOTTOM) : win_edge_at(w, x, y);
    if (edge) {
        if (w->maximized) {
            int orig = edge;
            restore_from_maximized(w, false, x, y);
            edge = nearest_edge(w, x, y, orig);
            dirty_full();
        }
        resize_win = idx;
        resize_edges = edge;
        cursor_kind = edge_cursor_kind(edge);
        resize_base = (rect_t){ w->x, w->y, w->w, w->h };
        resize_start_x = x;
        resize_start_y = y;
        dirty_win(w);
        return;
    }
    if (y < w->y + TITLE_H) {
        uint64_t now = arch_ticks_ms();
        if (last_title_win == idx && now - last_title_ms < 350) {
            toggle_maximize(idx);
            last_title_win = -1;
            return;
        }
        last_title_win = idx;
        last_title_ms = now;
        if (w->maximized) {
            /* Dragging a maximised title restores the window under the
             * pointer first, instead of teleporting it afterwards. */
            restore_from_maximized(w, true, x, y);
            dirty_full();
        }
        /* Captured before the window follows the pointer: this is the rect
         * a snap has to restore to later. */
        drag_origin = (rect_t){ w->x, w->y, w->w, w->h };
        drag_win = idx;
        drag_dx = x - w->x;
        drag_dy = y - w->y;
        return;
    }
    switch (idx) {
    case W_SYS:
        if (ui_hit(sys_reboot_btn, x, y)) arch_reboot();
        if (ui_hit(sys_power_btn, x, y)) arch_poweroff();
        break;
    case W_FILES: files_click(w, x, y); break;
    case W_EDITOR: editor_click(w, x, y); break;
    case W_SECTIONS: sections_click(w, x, y); break;
    case W_NET: net_click(w, x, y); break;
    case W_BROWSER: ui_browser_click(w, x, y); break;
    case W_SETTINGS: settings_click(w, x, y); break;
    default: break;
    }
}

static void pointer_release(void) {
    if (resize_win >= 0) {
        resize_win = -1;
        dirty_full();
        desktop_present();
    }
    if (drag_win >= 0) {
        window_t *w = &wins[drag_win];
        if (snap_preview) {
            apply_snap(w, snap_preview, &drag_origin);
            snap_preview = 0;
        }
        drag_win = -1;
        dirty_full();
        desktop_present();
    }
}

static void handle_pointer(const in_pointer *ev) {
    int old_x = cursor_x, old_y = cursor_y;
    want_x = ev->x;
    want_y = ev->y;

    /* A muted touch panel mid-gesture sends no release.  Finish the drag
     * rather than leaving the window glued to the next pointer position. */
    if (!(ev->buttons & POINTER_LEFT) && (drag_win >= 0 || resize_win >= 0)) {
        if (resize_win >= 0) { resize_win = -1; dirty_full(); }
        if (drag_win >= 0) pointer_release();
    }

    if (resize_win >= 0 && (ev->buttons & POINTER_LEFT)) {
        resize_apply(ev->x, ev->y);
        dirty_add(old_x - 2, old_y - 2, CUR_W + 4, CUR_H + 4);
        dirty_add(ev->x - 2, ev->y - 2, CUR_W + 4, CUR_H + 4);
        return;
    }
    if (drag_win >= 0 && (ev->buttons & POINTER_LEFT)) {
        window_t *w = &wins[drag_win];
        int nx = ev->x - drag_dx, ny = ev->y - drag_dy;
        if (ny < 4) ny = 4;
        if (ny > sh - PANEL_H - 30) ny = sh - PANEL_H - 30;
        if (nx < -w->w + 60) nx = -w->w + 60;
        if (nx > sw - 60) nx = sw - 60;
        if (nx != w->x || ny != w->y) {
            dirty_win(w);
            w->x = nx;
            w->y = ny;
            dirty_win(w);
        }
        int want_snap = 0;
        if (snap_enabled) {
            if (ev->y <= 6) want_snap = 3;
            else if (ev->x <= 10) want_snap = 1;
            else if (ev->x >= sw - 11) want_snap = 2;
        }
        if (want_snap != snap_preview) {
            snap_preview = want_snap;
            dirty_full();
        }
    }
    if (ev->wheel) {
        if (launcher_open) {
            launcher_scroll -= ev->wheel * launcher_cols;
            int maxscroll = li_count - 1;
            if (maxscroll < 0) maxscroll = 0;
            if (launcher_scroll > maxscroll) launcher_scroll = maxscroll;
            launcher_scroll -= launcher_scroll % (launcher_cols ? launcher_cols : 1);
            if (launcher_scroll < 0) launcher_scroll = 0;
            if (launcher_sel < launcher_scroll ||
                launcher_sel >= launcher_scroll + launcher_visible)
                launcher_sel = launcher_scroll;
            dirty_full();
        } else {
            window_t *w = win_at(ev->x, ev->y);
            if (w && (int)(w - wins) == W_FILES) {
                files_scroll -= ev->wheel * 2;
                if (files_scroll > files_count - 1) files_scroll = files_count > 0 ? files_count - 1 : 0;
                if (files_scroll < 0) files_scroll = 0;
                dirty_win(w);
            }
            if (w && (int)(w - wins) == W_BROWSER) browser_scroll_by(-ev->wheel * 3);
        }
    }
    if (ev->changed & POINTER_LEFT) {
        if (ev->buttons & POINTER_LEFT) pointer_press(ev->x, ev->y);
        else pointer_release();
    } else if (!(ev->buttons & POINTER_LEFT) && drag_win < 0 && resize_win < 0) {
        window_t *hover = win_at(ev->x, ev->y);
        int e = !hover ? 0 : grip_hit(hover, ev->x, ev->y)
                                 ? (EDGE_RIGHT | EDGE_BOTTOM)
                                 : win_edge_at(hover, ev->x, ev->y);
        cursor_kind = edge_cursor_kind(e);
    }
    if (!(ev->buttons & (POINTER_LEFT | POINTER_RIGHT | POINTER_MIDDLE)) &&
        drag_win < 0 && resize_win < 0)
        update_hover(ev->x, ev->y);
    dirty_add(old_x - 2, old_y - 2, CUR_W + 4, CUR_H + 4);
    dirty_add(ev->x - 2, ev->y - 2, CUR_W + 4, CUR_H + 4);
}

/* ------------------------------------------------------------- keyboard */

static void handle_key(const in_event *ev) {
    if (launcher_open) { launcher_key(ev); return; }
    switch (ev->type) {
    case IN_F1:
        set_osk(!osk_open);
        return;
    case IN_F2: open_window(W_TERM); return;
    case IN_F3: open_window(W_SECTIONS); return;
    case IN_F4: open_window(W_SYS); return;
    case IN_F5:
        if (focus == W_BROWSER && br) browser_reload(br);
        else open_window(W_FILES);
        return;
    case IN_F6: open_window(W_EDITOR); return;
    case IN_F7: open_window(W_NET); return;
    case IN_F8: open_window(W_BROWSER); return;
    case IN_F9: open_window(W_SETTINGS); return;
    case IN_ESC:
        if (osk_open) { set_osk(false); }
        else if (launcher_open) { launcher_open = false; dirty_full(); }
        return;
    default:
        break;
    }
    if (focus == W_TERM) { if (wins[W_TERM].open && !wins[W_TERM].minimized) term_key(ev); return; }
    if (focus == W_EDITOR) { if (!wins[W_EDITOR].minimized) editor_key(ev); return; }
    if (focus == W_FILES) { if (!wins[W_FILES].minimized) files_key(ev); return; }
    if (focus == W_NET) { if (!wins[W_NET].minimized) net_key(ev); return; }
    if (focus == W_BROWSER) { if (!wins[W_BROWSER].minimized) ui_browser_key(ev); return; }
}

/* ---------------------------------------------------------------- clock */

void rtc_now(int *hh, int *mm, int *ss) {
    outb(0x70, 0x0A);
    for (int i = 0; i < 100000 && (inb(0x71) & 0x80); i++) cpu_relax();
    outb(0x70, 0x00); int s = inb(0x71);
    outb(0x70, 0x02); int m = inb(0x71);
    outb(0x70, 0x04); int h = inb(0x71);
    outb(0x70, 0x0B); int b = inb(0x71);
    if (!(b & 0x04)) {
        s = (s & 0x0F) + ((s >> 4) * 10);
        m = (m & 0x0F) + ((m >> 4) * 10);
        h = (h & 0x0F) + ((h >> 4) * 10);
    }
    if (hh) *hh = h & 0x7F;
    if (mm) *mm = m;
    if (ss) *ss = s;
}

static void rtc_date(int *yy, int *mo, int *dd) {
    outb(0x70, 0x0A);
    for (int i = 0; i < 100000 && (inb(0x71) & 0x80); i++) cpu_relax();
    outb(0x70, 0x07); int d = inb(0x71);
    outb(0x70, 0x08); int m = inb(0x71);
    outb(0x70, 0x09); int y = inb(0x71);
    outb(0x70, 0x0B); int b = inb(0x71);
    if (!(b & 0x04)) {
        d = (d & 0x0F) + ((d >> 4) * 10);
        m = (m & 0x0F) + ((m >> 4) * 10);
        y = (y & 0x0F) + ((y >> 4) * 10);
    }
    if (yy) *yy = 2000 + y;
    if (mo) *mo = m;
    if (dd) *dd = d;
}

/* --------------------------------------------------------------- public */

bool desktop_active(void) { return ready; }
uint64_t desktop_frames(void) { return frame_count; }
uint64_t desktop_pixels(void) { return pixel_count; }

static void layout(void) {
    const gfx_info_t *gi = gfx_info();
    sw = (int)gi->width;
    sh = (int)gi->height;
    int margin = 16;
    int top = 16;
    int work_h = sh - PANEL_H - top - margin;
    int term_w = sw * 57 / 100;
    if (term_w < 380) term_w = sw - 32;
    wins[W_TERM] = (window_t){ "term", "Terminal", margin, top, term_w, work_h, 0, 0, 0, 0, true, false, 0, false , 0, 0};
    int sx = margin + term_w + 12;
    int swd = sw - sx - margin;
    int fh = work_h * 56 / 100;
    wins[W_FILES] = (window_t){ "files", "Files", sx, top, swd, fh, 0, 0, 0, 0, true, false, 0, false , 0, 0};
    wins[W_SYS] = (window_t){ "system", "System", sx, top + fh + 12, swd,
                              work_h - fh - 12, 0, 0, 0, 0, true, false, 0, false , 0, 0};
    int ew = imin(760, sw - 120), eh = imin(540, work_h - 40);
    wins[W_EDITOR] = (window_t){ "editor", "Editor", (sw - ew) / 2, (sh - PANEL_H - eh) / 2,
                                 ew, eh, 0, 0, 0, 0, false, false, 0, false , 0, 0};
    int cw = imin(520, sw - 80), chh = imin(480, work_h - 30);
    wins[W_SECTIONS] = (window_t){ "sections", "Sections", (sw - cw) / 2,
                                   (sh - PANEL_H - chh) / 2, cw, chh, 0, 0, 0, 0, false, false, 0, false , 0, 0};
    int nw = imin(620, sw - 80), nh = imin(560, work_h - 20);
    wins[W_NET] = (window_t){ "network", "Network", (sw - nw) / 2, (sh - PANEL_H - nh) / 2,
                              nw, nh, 0, 0, 0, 0, false, false, 0, false , 0, 0};
    int bw = imin(820, sw - 100), bh = imin(600, work_h - 20);
    wins[W_BROWSER] = (window_t){ "browser", "Browser", (sw - bw) / 2, (sh - PANEL_H - bh) / 2,
                                  bw, bh, 0, 0, 0, 0, false, false, 0, false , 0, 0};
    int stw = imin(600, sw - 80), sth = imin(380, work_h - 20);
    wins[W_SETTINGS] = (window_t){ "settings", "Settings", (sw - stw) / 2,
                                   (sh - PANEL_H - sth) / 2, stw, sth, 0, 0, 0, 0,
                                   false, false, 0, false, 0, 0};
    wins[W_TERM].min_w = 380; wins[W_TERM].min_h = 220;
    wins[W_FILES].min_w = 380; wins[W_FILES].min_h = 240;
    wins[W_EDITOR].min_w = 420; wins[W_EDITOR].min_h = 280;
    wins[W_SYS].min_w = 380; wins[W_SYS].min_h = 280;
    wins[W_SECTIONS].min_w = 400; wins[W_SECTIONS].min_h = 300;
    wins[W_NET].min_w = 520; wins[W_NET].min_h = 320;
    wins[W_BROWSER].min_w = 480; wins[W_BROWSER].min_h = 300;
    wins[W_SETTINGS].min_w = 460; wins[W_SETTINGS].min_h = 360;
    /* A tiny framebuffer wins over a per-window minimum; otherwise the window
     * could never be made smaller than the screen. */
    for (int i = 0; i < W_COUNT; i++) {
        if (wins[i].min_w > sw) wins[i].min_w = sw;
        if (wins[i].min_h > sh - PANEL_H - 8) wins[i].min_h = sh - PANEL_H - 8;
    }
    zcount = 0;
    for (int i = 0; i < W_COUNT; i++) if (wins[i].open) zorder[zcount++] = i;
    focus = W_TERM;
    panel_layout();
    files_rebuild();
    dirty_full();
}

/* Settings > Window layout: reopen the same windows at their default
 * positions without changing which apps are open. */
static void reset_window_layout(void) {
    bool open[W_COUNT];
    for (int i = 0; i < W_COUNT; i++) open[i] = wins[i].open;
    layout();
    for (int i = 0; i < W_COUNT; i++) wins[i].open = open[i];
    zcount = 0;
    for (int i = 0; i < W_COUNT; i++) if (wins[i].open) zorder[zcount++] = i;
    focus = -1;
    for (int i = 0; i < W_COUNT; i++) if (wins[i].open) focus = i;
    dirty_full();
    desktop_present();
}

void desktop_sections_changed(void) {
    if (!ready || !wins[W_SECTIONS].open) return;
    dirty_win(&wins[W_SECTIONS]);
    desktop_present();
}

void desktop_repaint(void) {
    if (!ready) return;
    input_pointer_center();
    full_dirty = true;
    ndirty = 0;
    desktop_present();
}

void desktop_clear(void) {
    if (!ready || !term_ready) return;
    for (int i = 0; i < TERM_LINES; i++) term_clear_line(i);
    term.line = 0;
    term.col = 0;
    term.input[0] = 0;
    term.ilen = term.icur = 0;
    term_tlo = -1;
    full_dirty = true;
    console_write("\033[2J\033[H", 7);
    desktop_present();
}

void desktop_restart(void) {
    if (!gfx_ready()) { ready = false; return; }
    bool first = !ready;
    ready = true;
    if (first) {
        layout();
        settings_load();
    } else {
        panel_layout();
        files_rebuild();
    }
    if (!term_ready) term_reset_grid();
    drag_win = -1;
    resize_win = -1;
    snap_preview = 0;
    hover_win = -1;
    hover_part = 0;
    cursor_on = false;
    in_pointer ps;
    input_pointer_state(&ps);
    want_x = ps.x;
    want_y = ps.y;
    cursor_x = ps.x;
    cursor_y = ps.y;
    full_dirty = true;
    ndirty = 0;
}

void desktop_tick(void) {
    if (!ready) return;

    if (!in_command) {
        in_event ev;
        while (input_poll_event(&ev)) handle_key(&ev);
    }

    in_pointer pe;
    while (input_poll_pointer(&pe)) handle_pointer(&pe);

    uint64_t now = arch_ticks_ms();
    if (now - last_clock >= 1000) {
        last_clock = now;
        int hh, mm, ss;
        rtc_now(&hh, &mm, &ss);
        ksnprintf(clock_text, sizeof clock_text, "%02d:%02d", hh, mm);
        int yy, mo, dd;
        rtc_date(&yy, &mo, &dd);
        ksnprintf(date_text, sizeof date_text, "%04d-%02d-%02d", yy, mo, dd);
        ksnprintf(uptime_text, sizeof uptime_text, "up %lus", (unsigned long)(now / 1000));
        dirty_add(clock_rect.x - 2, clock_rect.y - 2, clock_rect.w + 6, clock_rect.h + 6);
    }
    if (now - net_seen_ms >= 1000) {
        net_seen_ms = now;
        if (wins[W_NET].open && !wins[W_NET].minimized) {
            if (!net_field) net_fields_reset();
            dirty_win(&wins[W_NET]);
        }
    }
    if (now - last_sys >= 500) {
        last_sys = now;
        if (wins[W_SYS].open)
            dirty_add(wins[W_SYS].x + 1, wins[W_SYS].y + TITLE_H,
                      wins[W_SYS].w - 2, wins[W_SYS].h - TITLE_H - 1);
        if (wins[W_FILES].open)
            dirty_add(wins[W_FILES].x + 1, wins[W_FILES].y + wins[W_FILES].h - 18,
                      wins[W_FILES].w - 2, 16);
    }
    if (now - last_blink >= 500) {
        last_blink = now;
        if (wins[W_TERM].open && !wins[W_TERM].minimized && focus == W_TERM && term.rows > 0) {
            dirty_add(wins[W_TERM].x + 1,
                      wins[W_TERM].y + TITLE_H + 4 + (term.rows - 1) * TERM_LH,
                      wins[W_TERM].w - 2, TERM_LH);
        }
        if (wins[W_EDITOR].open && !wins[W_EDITOR].minimized && focus == W_EDITOR)
            dirty_win(&wins[W_EDITOR]);
    }
    if (toast_active && now >= toast_until) {
        toast_active = false;
        dirty_add(toast_rect.x - 4, toast_rect.y - 4, toast_rect.w + 8, toast_rect.h + 8);
    }
    net_poll();
    store_tick();
    installer_volume_tick();
    desktop_present();
}

static void run_command(const char *cmd) {
    open_window(W_TERM);
    term_text("\n");
    term_text(cmd);
    term_text("\n");
    in_command = true;
    shell_exec_line(cmd, stream_null(), desktop_terminal_stream(), desktop_terminal_stream());
    in_command = false;
    term_prompt();
    term_dirty_flush();
    dirty_full();
    desktop_present();
}

void desktop_loop(void) {
    if (!ready) {
        for (;;) cpu_hlt();
    }
    term_text("Spiral OS " SPIRAL_VERSION " desktop\n");
    term_text("Click APPS for the launcher.  F2 terminal, F5 files, F6 editor,\n");
    term_text("F3 sections, F4 system, F1 on-screen keyboard, F9 settings.\n");
    term_text("Files under /home/user are saved to disk automatically.\n\n");
    term_prompt();
    dirty_full();
    desktop_tick();
    for (;;) {
        cpu_hlt();
        desktop_tick();
    }
}

void desktop_status(stream_t *out) {
    const gfx_info_t *gi = gfx_info();
    uint64_t hu, hp, hf;
    heap_stats(&hu, &hp, &hf);
    stream_printf(out, "desktop: %s  %lux%lux%lu  %s\n", ready ? "active" : "inactive",
                  (unsigned long)gi->width, (unsigned long)gi->height,
                  (unsigned long)gi->bpp, gi->source);
    stream_printf(out, "  frames %lu, pixels %lu, heap %lu KiB used\n",
                  (unsigned long)frame_count, (unsigned long)pixel_count,
                  (unsigned long)(hu / 1024));
    for (int i = 0; i < W_COUNT; i++)
        stream_printf(out, "  window %-9s %s  %d,%d %dx%d\n", wins[i].id,
                      !wins[i].open ? "closed" : wins[i].minimized ? "minimized" : "open",
                      wins[i].x, wins[i].y,
                      wins[i].w, wins[i].h);
    stream_printf(out, "  launcher %s (%d entries, selected %d, scroll %d, visible %d), files %s (%d), editor %s\n",
                  launcher_open ? "open" : "closed", li_count, launcher_sel,
                  launcher_scroll, launcher_visible, files_path, files_count,
                  editor_path[0] ? editor_path : "empty");
    stream_printf(out, "  keyboard %s, touch input %s, snap %s, pointer %s\n",
                  osk_open ? "shown" : "hidden",
                  input_touch_enabled() ? "on" : "off",
                  snap_enabled ? "on" : "off", input_pointer_source());
    stream_printf(out, "  events: kbd %lu irqs, mouse %lu irqs, touch %lu reports\n",
                  (unsigned long)input_kbd_irqs(), (unsigned long)input_mouse_irqs(),
                  (unsigned long)input_touch_events());
}

int desktop_command(int argc, char **argv, stream_t *out) {
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "status")) { desktop_status(out); return 0; }
    if (!strcmp(sub, "reset")) {
        desktop_restart();
        desktop_present();
        stream_printf(out, "desktop: window manager restarted\n");
        return 0;
    }
    if (!strcmp(sub, "kbd")) {
        set_osk(!osk_open);
        desktop_present();
        stream_printf(out, "desktop: on-screen keyboard %s\n", osk_open ? "shown" : "hidden");
        return 0;
    }
    if (!strcmp(sub, "touch")) {
        const char *arg = argc > 2 ? argv[2] : "toggle";
        bool on;
        if (!strcmp(arg, "on")) on = true;
        else if (!strcmp(arg, "off")) on = false;
        else if (!strcmp(arg, "toggle")) on = !input_touch_enabled();
        else { stream_printf(out, "usage: desktop touch on|off|toggle\n"); return 2; }
        input_set_touch_enabled(on);
        settings_save();
        dirty_full();
        desktop_present();
        stream_printf(out, "desktop: touchscreen input %s\n", on ? "on" : "off");
        return 0;
    }
    if (!strcmp(sub, "snap")) {
        const char *arg = argc > 2 ? argv[2] : "toggle";
        if (!strcmp(arg, "on")) snap_enabled = true;
        else if (!strcmp(arg, "off")) snap_enabled = false;
        else if (!strcmp(arg, "toggle")) snap_enabled = !snap_enabled;
        else { stream_printf(out, "usage: desktop snap on|off|toggle\n"); return 2; }
        settings_save();
        dirty_full();
        desktop_present();
        stream_printf(out, "desktop: edge snapping %s\n", snap_enabled ? "on" : "off");
        return 0;
    }
    if (!strcmp(sub, "settings")) {
        open_window(W_SETTINGS);
        desktop_present();
        stream_printf(out, "desktop: settings window open\n");
        return 0;
    }
    if (!strcmp(sub, "launcher") || !strcmp(sub, "apps")) {
        if (argc > 2 && !strcmp(argv[2], "close")) launcher_open = false;
        else if (argc > 2 && !strcmp(argv[2], "open")) launcher_open = true;
        else launcher_open = !launcher_open;
        launcher_query[0] = 0;
        launcher_build();
        dirty_full();
        desktop_present();
        stream_printf(out, "desktop: launcher %s (%d entries)\n",
                      launcher_open ? "open" : "closed", li_count);
        return 0;
    }
    if (!strcmp(sub, "open") || !strcmp(sub, "close")) {
        if (argc < 3) {
            stream_printf(out, "usage: desktop open|close term|files|editor|system|sections|network|browser|settings\n");
            return 2;
        }
        int idx = -1;
        if (!strcmp(argv[2], "term") || !strcmp(argv[2], "terminal")) idx = W_TERM;
        if (!strcmp(argv[2], "files")) idx = W_FILES;
        if (!strcmp(argv[2], "editor")) idx = W_EDITOR;
        if (!strcmp(argv[2], "system")) idx = W_SYS;
        if (!strcmp(argv[2], "sections")) idx = W_SECTIONS;
        if (!strcmp(argv[2], "network")) idx = W_NET;
        if (!strcmp(argv[2], "browser")) idx = W_BROWSER;
        if (!strcmp(argv[2], "settings")) idx = W_SETTINGS;
        if (idx < 0) { stream_printf(out, "desktop: no such window\n"); return 2; }
        if (!strcmp(sub, "open")) open_window(idx);
        else close_window(idx);
        desktop_present();
        return 0;
    }
    if (!strcmp(sub, "files")) {
        if (argc < 3) { stream_printf(out, "usage: desktop files PATH\n"); return 2; }
        open_window(W_FILES);
        files_set_path(argv[2]);
        return 0;
    }
    if (!strcmp(sub, "edit")) {
        if (argc < 3) { stream_printf(out, "usage: desktop edit PATH\n"); return 2; }
        if (!editor_open(argv[2])) { stream_printf(out, "desktop: cannot open %s\n", argv[2]); return 1; }
        return 0;
    }
    if (!strcmp(sub, "toast")) {
        toast(argc > 2 ? argv[2] : "Spiral OS");
        return 0;
    }
    if (!strcmp(sub, "tap") || !strcmp(sub, "click")) {
        if (argc < 4) { stream_printf(out, "usage: desktop tap X Y\n"); return 2; }
        int x = (int)strtol(argv[2], NULL, 10);
        int y = (int)strtol(argv[3], NULL, 10);
        in_pointer ev;
        memset(&ev, 0, sizeof ev);
        ev.x = (int16_t)x; ev.y = (int16_t)y;
        ev.buttons = POINTER_LEFT; ev.changed = POINTER_LEFT;
        handle_pointer(&ev);
        ev.buttons = 0;
        handle_pointer(&ev);
        desktop_present();
        stream_printf(out, "desktop: tap at %d,%d\n", x, y);
        return 0;
    }
    if (!strcmp(sub, "perf")) {
        uint64_t f0 = frame_count, p0 = pixel_count;
        uint64_t t0 = arch_ticks_ms();
        for (int i = 0; i < 20; i++) {
            dirty_full();
            desktop_present();
        }
        uint64_t dt = arch_ticks_ms() - t0;
        uint64_t df = frame_count - f0, dp = pixel_count - p0;
        stream_printf(out, "desktop: %lu full frames in %lu ms (%lu us/frame, %lu px/frame)\n",
                      (unsigned long)df, (unsigned long)dt,
                      dt ? (unsigned long)(dt * 1000 / (df ? df : 1)) : 0,
                      (unsigned long)(dp / (df ? df : 1)));

        f0 = frame_count; p0 = pixel_count;
        t0 = arch_ticks_ms();
        for (int i = 0; i < 50; i++) {
            dirty_add(210, 210, 180, 60);
            desktop_present();
        }
        dt = arch_ticks_ms() - t0;
        df = frame_count - f0; dp = pixel_count - p0;
        stream_printf(out, "desktop: %lu partial frames in %lu ms (%lu us/frame, %lu px/frame)\n",
                      (unsigned long)df, (unsigned long)dt,
                      dt ? (unsigned long)(dt * 1000 / (df ? df : 1)) : 0,
                      (unsigned long)(dp / (df ? df : 1)));

        f0 = frame_count;
        for (int i = 0; i < 1000; i++) desktop_present();
        stream_printf(out, "desktop: %lu frames from 1000 idle presents\n",
                      (unsigned long)(frame_count - f0));
        return 0;
    }
    stream_printf(out, "desktop: unknown subcommand '%s'\n", sub);
    return 2;
}

/* Runs from the boot self-test before the desktop is handed to the user; it
 * opens probe windows, so it restores focus, the OSK and the touch switch. */
int desktop_selftest(stream_t *out) {
    int fails = 0;
    const gfx_info_t *gi = gfx_info();
    if (!gi->ready) {
        stream_printf(out, "desktop: no framebuffer (skip)\n");
        return 0;
    }
    stream_printf(out, "desktop: %lux%lu %s\n", (unsigned long)gi->width,
                  (unsigned long)gi->height, gi->source);

    if (gi->bpp == 32) {
        volatile uint32_t *row = (volatile uint32_t *)(gi->fb + (size_t)(sh - 1) * gi->pitch * 4);
        uint32_t saved = row[sw - 1];
        gfx_put(sw - 1, sh - 1, 0x00ABCDEF);
        bool ok = row[sw - 1] == 0x00ABCDEF;
        row[sw - 1] = saved;
        if (!ok) fails++;
        stream_printf(out, "  framebuffer write/read      %s\n", ok ? "ok" : "FAIL");
    }

    int before = focus;
    panel_layout();
    rect_t *sysbtn = &win_btn[W_SYS];
    in_pointer ev;
    memset(&ev, 0, sizeof ev);
    ev.x = (int16_t)(sysbtn->x + sysbtn->w / 2);
    ev.y = (int16_t)(sysbtn->y + sysbtn->h / 2);
    ev.buttons = POINTER_LEFT; ev.changed = POINTER_LEFT;
    handle_pointer(&ev);
    ev.buttons = 0;
    handle_pointer(&ev);
    bool ok = (focus == W_SYS);
    stream_printf(out, "  taskbar hit test             %s\n", ok ? "ok" : "FAIL");
    if (!ok) fails++;
    focus = before;

    bool files_ok = files_count > 0;
    stream_printf(out, "  files listing                %s (%d in %s)\n",
                  files_ok ? "ok" : "FAIL", files_count, files_path);
    if (!files_ok) fails++;

    bool editor_ok = editor_open("/home/user/welcome.txt");
    stream_printf(out, "  editor loads a text file     %s\n", editor_ok ? "ok" : "FAIL");
    if (!editor_ok) fails++;
    wins[W_EDITOR].open = false;

    launcher_open = true;
    launcher_query[0] = 0;
    launcher_build();
    bool launch_ok = li_count >= W_COUNT + apps_count();
    stream_printf(out, "  launcher entries             %s (%d)\n",
                  launch_ok ? "ok" : "FAIL", li_count);
    if (!launch_ok) fails++;

    wins[W_SYS].open = false;
    launcher_open = true;
    launcher_build();
    launcher_tiles();
    int sysidx = -1;
    for (int i = 0; i < li_count; i++) if (li[i].win == W_SYS) sysidx = i;
    bool tile_ok = false;
    if (sysidx >= 0) {
        rect_t *tr = &launch_tile[sysidx];
        tile_ok = launcher_click(tr->x + tr->w / 2, tr->y + tr->h / 2) &&
                  !launcher_open && wins[W_SYS].open;
    }
    stream_printf(out, "  launcher tile click          %s\n", tile_ok ? "ok" : "FAIL");
    if (!tile_ok) fails++;
    launcher_open = false;

    bool save_osk = osk_open;
    osk_open = true;
    osk_key_t keys[64];
    int kx, ky, kw, kh;
    int n = osk_layout(keys, &kx, &ky, &kw, &kh);
    int qi = -1;
    for (int i = 0; i < n; i++) if (keys[i].ch == 'q') qi = i;
    if (qi >= 0) {
        osk_hit(keys[qi].x + 2, keys[qi].y + 2);
        in_event ke;
        bool got = input_poll_event(&ke) && ke.type == IN_CHAR && ke.ch == 'q';
        stream_printf(out, "  on-screen keyboard 'q'       %s\n", got ? "ok" : "FAIL");
        if (!got) fails++;
    }
    osk_open = save_osk;
    dirty_full();

    /* Settings > Touchscreen: click the pill through the real pointer path
     * and check both the input layer and the second click that puts the
     * machine back the way the user had it. */
    bool save_persist = settings_persist;
    settings_persist = false;
    int save_focus = focus;
    wins[W_SETTINGS].open = true;
    wins[W_SETTINGS].minimized = false;
    focus = W_SETTINGS;
    zcount = 0;
    for (int i = 0; i < W_COUNT; i++) if (wins[i].open) zorder[zcount++] = i;
    dirty_full();
    desktop_present();
    bool touch_before = input_touch_enabled();
    in_pointer ce;
    memset(&ce, 0, sizeof ce);
    ce.x = (int16_t)(set_touch_btn.x + set_touch_btn.w / 2);
    ce.y = (int16_t)(set_touch_btn.y + set_touch_btn.h / 2);
    ce.buttons = POINTER_LEFT; ce.changed = POINTER_LEFT;
    handle_pointer(&ce);
    ce.buttons = 0;
    handle_pointer(&ce);
    bool toggled = input_touch_enabled() == !touch_before;
    ce.buttons = POINTER_LEFT; ce.changed = POINTER_LEFT;
    handle_pointer(&ce);
    ce.buttons = 0;
    handle_pointer(&ce);
    toggled = toggled && input_touch_enabled() == touch_before;
    stream_printf(out, "  settings touch toggle        %s\n", toggled ? "ok" : "FAIL");
    if (!toggled) fails++;
    wins[W_SETTINGS].open = false;
    settings_persist = save_persist;
    focus = save_focus;
    zcount = 0;
    for (int i = 0; i < W_COUNT; i++) if (wins[i].open) zorder[zcount++] = i;
    if (focus < 0 || focus >= W_COUNT || !wins[focus].open) {
        focus = -1;
        for (int i = 0; i < W_COUNT; i++) if (wins[i].open) focus = i;
    }
    if (focus >= 0) raise_window(focus);
    dirty_full();
    return fails;
}

/* ---------------------------------------------------------- on-screen kbd */

static const char *osk_rows[4] = {
    "1234567890-",
    "qwertyuiop",
    "asdfghjkl;",
    "zxcvbnm,.",
};

#define OSK_KEY_W 32
#define OSK_KEY_H 26
#define OSK_GAP   3

static int osk_layout(osk_key_t *keys, int *out_x, int *out_y, int *out_w, int *out_h) {
    int cols = 11;
    int kw = OSK_KEY_W, kh = OSK_KEY_H, gap = OSK_GAP;
    int w = cols * (kw + gap) + gap + 8;
    int h = 5 * (kh + gap) + gap + 8;
    int x = (sw - w) / 2;
    int y = sh - PANEL_H - h - 8;
    int n = 0;
    for (int r = 0; r < 4; r++) {
        int len = (int)strlen(osk_rows[r]);
        int row_w = len * (kw + gap) - gap;
        int rx = x + (w - row_w) / 2;
        for (int c = 0; c < len; c++) {
            keys[n].x = rx + c * (kw + gap);
            keys[n].y = y + gap + r * (kh + gap);
            keys[n].w = kw;
            keys[n].h = kh;
            keys[n].ch = osk_rows[r][c];
            keys[n].label = NULL;
            keys[n].code = 0;
            n++;
        }
    }
    int by = y + gap + 4 * (kh + gap);
    int bx = x + gap + 6;
    keys[n++] = (osk_key_t){ bx, by, 52, kh, 0, "Shift", 1 };
    keys[n++] = (osk_key_t){ bx + 56, by, 176, kh, ' ', "space", 0 };
    keys[n++] = (osk_key_t){ bx + 236, by, 48, kh, 0, "Del", 2 };
    keys[n++] = (osk_key_t){ bx + 288, by, 54, kh, 0, "Enter", 3 };
    *out_x = x; *out_y = y; *out_w = w; *out_h = h;
    return n;
}

static void draw_osk(void) {
    osk_key_t keys[64];
    int x, y, w, h;
    int n = osk_layout(keys, &x, &y, &w, &h);
    gfx_fill(x + 4, y + 5, w, h, 0x04070c);
    fill_round(x, y, w, h, 10, 0x141f2e);
    gfx_round_frame(x, y, w, h, C_BORDER);
    for (int i = 0; i < n; i++) {
        osk_key_t *k = &keys[i];
        fill_round(k->x, k->y, k->w, k->h, 5, C_BTN);
        gfx_round_frame(k->x, k->y, k->w, k->h, 0x33455c);
        if (k->ch) {
            char s[2] = { k->ch, 0 };
            if (osk_shift && k->ch >= 'a' && k->ch <= 'z') s[0] = (char)toupper(k->ch);
            gfx_text(k->x + (k->w - 8) / 2, k->y + (k->h - 8) / 2, s, C_TEXT, 1);
        } else {
            int tw = gfx_text_width(k->label, 1);
            gfx_text(k->x + (k->w - tw) / 2, k->y + (k->h - 8) / 2, k->label,
                     (k->code == 1 && osk_shift) ? C_ACCENT : C_TEXT, 1);
        }
    }
}

static bool osk_hit(int px, int py) {
    osk_key_t keys[64];
    int x, y, w, h;
    int n = osk_layout(keys, &x, &y, &w, &h);
    if (px < x || py < y || px >= x + w || py >= y + h) return false;
    for (int i = 0; i < n; i++) {
        osk_key_t *k = &keys[i];
        if (px < k->x || py < k->y || px >= k->x + k->w || py >= k->y + k->h) continue;
        if (k->code == 1) {
            osk_shift = !osk_shift;
        } else if (k->code == 2) {
            input_push_event(IN_BACKSPACE, 0);
        } else if (k->code == 3) {
            input_push_event(IN_ENTER, '\n');
        } else {
            char c = k->ch;
            if (osk_shift && c >= 'a' && c <= 'z') c = (char)toupper(c);
            input_push_event(IN_CHAR, c);
            if (osk_shift) osk_shift = false;
        }
        dirty_add(x, y, w, h);
        return true;
    }
    return true;
}
