/* Spiral - desktop environment
 *
 * Design constraints, in order:
 *
 *   1. Minimum resources.  There is no back buffer: the compositor draws
 *      straight into the linear framebuffer and repaints only dirty
 *      rectangles.  A moving cursor costs one 16x20 block save/restore, not a
 *      frame; the clock costs one 150x14 rectangle per second.  Static state is
 *      the terminal grid (2 x 128 x 128 bytes) plus a few hundred bytes of
 *      window records.
 *   2. One input model.  Mouse, keyboard and touch all arrive as in_pointer /
 *      in_event records, so a widget does not know which device clicked it.
 *   3. Cooperative.  There is no scheduler yet: a long command holds the CPU,
 *      but the compositor is pumped from the output path, so the screen keeps
 *      updating while output is produced.
 *
 * Windows: conch terminal, system monitor, sections (soft reboot control).
 * The on-screen keyboard (F1 or the Kbd button) makes a touch-only panel
 * usable without a physical keyboard.
 */
#include "desktop.h"
#include "gfx.h"
#include "subsys.h"
#include "shell.h"
#include "proc.h"

#define PANEL_H    28
#define TITLE_H    22
#define TERM_LINES 128
#define TERM_COLS  128
#define TERM_LH    10
#define WIN_MAX    3
#define DIRTY_MAX  10
#define CUR_W      16
#define CUR_H      20

/* palette */
#define C_WALL    0x0d1117
#define C_PANEL   0x151c26
#define C_BORDER  0x2b3746
#define C_TITLE   0x18222f
#define C_TITLEF  0x223349
#define C_TEXT    0xd7e0ea
#define C_DIM     0x7d8b9c
#define C_ACCENT  0x5ec8f2
#define C_OK      0x5fd08a
#define C_WARN    0xe0b050
#define C_ERR     0xe06c6c
#define C_TERM    0x0b0f14
#define C_BTN     0x223042
#define C_BTNH    0x2c4058

enum { W_TERM = 0, W_SYS, W_SECT, W_COUNT };

typedef struct { int x, y, w, h; } rect_t;

typedef struct {
    const char *id;
    const char *title;
    int x, y, w, h;
    bool open;
} window_t;

typedef struct {
    char    text[TERM_LINES][TERM_COLS];
    uint8_t color[TERM_LINES][TERM_COLS];
    int     line;        /* current line, always < TERM_LINES */
    int     col;
    int     cols, rows;  /* visible grid, set by the compositor */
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
static window_t  wins[WIN_MAX];
static int       focus = W_TERM;
static int       sw, sh;
static rect_t    dirty[DIRTY_MAX];
static int       ndirty;
static bool      full_dirty;
static bool      osk_open;
static bool      osk_shift;
static uint64_t  frame_count, pixel_count;
static int       drag_win = -1, drag_dx, drag_dy;
static bool      in_command;
static int       want_x, want_y;          /* pointer target */
static int       cursor_x, cursor_y;      /* drawn cursor origin */
static bool      cursor_on;
static uint8_t   cursor_bg[CUR_W * CUR_H * 4];
static uint64_t  last_clock, last_sys, last_blink;
static char      clock_text[16] = "00:00:00";
static char      uptime_text[16] = "up 0s";
static term_t    term;
static bool      term_ready;

static const uint32_t ansi_pal[16] = {
    0x0b0f14, 0xe06c6c, 0x5fd08a, 0xe0b050, 0x6ea8fe, 0xc792ea, 0x56c8d8, 0xc8d3de,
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
    dirty_add(w->x, w->y, w->w + 5, w->h + 6);
}

/* --------------------------------------------------------------- terminal */

static void term_clear_line(int line) {
    memset(term.text[line], 0, TERM_COLS);
    memset(term.color[line], 7, TERM_COLS);
}

/* Row-level dirty tracking: a keystroke or one line of output repaints those
 * rows, not the whole 696x710 terminal window.  term_tlo == -1 means "all". */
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
    if (term.line < lo) lo = term.line;      /* prompt and input line */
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
        term_tlo = -1;            /* every visible row shifted up */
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
    if (term.an_n == 0) {
        term.cur_color = 7;
        term.bold = false;
        return;
    }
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
            term.an_n = 0;
            term.an_cur = 0;
            term.an_have = false;
        } else {
            term.an_state = 0;
        }
        return;
    case 2:
        if (c >= '0' && c <= '9') {
            term.an_cur = term.an_cur * 10 + (c - '0');
            term.an_have = true;
            return;
        }
        if (c == ';') {
            if (term.an_n < 4) term.an_val[term.an_n++] = term.an_have ? term.an_cur : 0;
            term.an_cur = 0;
            term.an_have = false;
            return;
        }
        if (term.an_have || term.an_n > 0) {
            if (term.an_n < 4) term.an_val[term.an_n++] = term.an_have ? term.an_cur : 0;
        }
        term.an_state = 0;
        if (c == 'm') {
            sgr();
        } else if (c == 'J') {
            int mode = term.an_n ? term.an_val[0] : 0;
            if (mode >= 2) {
                for (int i = 0; i < TERM_LINES; i++) term_clear_line(i);
                term.line = 0;
                term.col = 0;
                term_tlo = -1; term_thi = -1;
            }
        } else if (c == 'K') {
            term_touch(term.line);
            for (int i = term.col; i < TERM_COLS; i++) {
                term.text[term.line][i] = 0;
                term.color[term.line][i] = 7;
            }
        } else if (c == 'H') {
            term.line = 0;
            term.col = 0;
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
    /* Mirror to the serial console so headless automation sees the transcript. */
    console_write(buf, len);
    term_dirty_flush();
    /* During long output the caller is inside shell_exec_line(); repaint so the
     * window does not look frozen, but do not dispatch input (no re-entry). */
    if (in_command) {
        /* Coalesce a burst of writes (help, ls of a big directory) into at
         * most one frame per 16 ms; the rest of the dirty rows are painted
         * when the command returns. */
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

/* Rewrite the prompt and the current input line on COM1, so a serial session
 * sees a real prompt and its own typing. */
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
    char line[TERM_COLS];
    int len = term.ilen;
    if (len >= TERM_COLS) len = TERM_COLS - 1;
    if (len < 0) len = 0;
    for (int i = 0; i < len; i++) line[i] = term.input[i];
    line[len] = 0;

    term_serial_echo(true);   /* echo the command on COM1 */

    /* commit the typed line into the scrollback, then run it */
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
        echo_line = false;   /* term_execute echoes and flushes itself */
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
    case IN_TAB:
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
        term.line = 0;
        term.col = 0;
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

/* --------------------------------------------------------------- drawing */

static uint32_t col_for(uint8_t idx) { return ansi_pal[idx & 15]; }

static void draw_glyph(int x, int y, char c, uint32_t color) {
    char s[2] = { c, 0 };
    gfx_text(x, y, s, color, 1);
}

static void draw_term(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, C_TERM);

    int cols = (cw - 12) / 8;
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
            draw_glyph(cx + 6 + c * 8, y, ch2, col_for(term.color[li][c]));
        }
        if (li == term.line) {
            int ic = term.col;
            for (int i = 0; i < term.ilen && ic < cols; i++, ic++)
                draw_glyph(cx + 6 + ic * 8, y, term.input[i], C_TEXT);
            if (!in_command && wins[W_TERM].open && focus == W_TERM &&
                ((arch_ticks_ms() / 500) & 1)) {
                int b = term.col + term.icur;
                if (b < cols) gfx_fill(cx + 6 + b * 8, y, 6, 8, 0xb9c7d6);
            }
        }
    }
}

static void draw_sys(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, 0x101721);
    uint64_t hu, hp, hf, fu, ft;
    heap_stats(&hu, &hp, &hf);
    page_stats(&fu, &ft);
    const gfx_info_t *gi = gfx_info();
    in_pointer ps;
    input_pointer_state(&ps);
    char line[96];
    int y = cy + 8;

    gfx_text(cx + 10, y, "Spiral OS 0.1.0", C_ACCENT, 1); y += 14;
    gfx_text(cx + 10, y, SPIRAL_ARCH " - compatibility-first", C_DIM, 1); y += 16;

    ksnprintf(line, sizeof line, "cpu    %s", cpu_brand());
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "mode   %lux%lux%lu %s", (unsigned long)gi->width,
              (unsigned long)gi->height, (unsigned long)gi->bpp, gi->source);
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "ptr    %s %d,%d", input_pointer_source(), ps.x, ps.y);
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "heap   %lu used, %lu free KiB",
              (unsigned long)(hu / 1024), (unsigned long)(hf / 1024));
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "peak   %lu KiB, frames %lu/%lu",
              (unsigned long)(hp / 1024), (unsigned long)fu, (unsigned long)ft);
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "uptime %s", uptime_text + 3);
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 12;
    ksnprintf(line, sizeof line, "draw   %lu frames, %lu Kpx",
              (unsigned long)frame_count, (unsigned long)(pixel_count / 1000));
    gfx_text(cx + 10, y, line, C_TEXT, 1); y += 16;

    gfx_text(cx + 10, y, "sections", C_DIM, 1); y += 12;
    for (int i = 0; i < subsys_count() && y < cy + ch - 10; i++) {
        const subsys_t *s = subsys_at(i);
        int st = subsys_state_at(i);
        uint32_t c = s->core ? C_DIM : (st == SUBSYS_UP ? C_OK : C_ERR);
        gfx_fill(cx + 12, y + 3, 5, 5, c);
        ksnprintf(line, sizeof line, "%-9s %s", s->id, subsys_state_name((subsys_state_t)st));
        gfx_text(cx + 24, y, line, s->core ? C_DIM : C_TEXT, 1);
        y += 12;
    }
}

static void draw_sections(window_t *w) {
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    gfx_fill(cx, cy, cw, ch, 0x101721);
    gfx_text(cx + 10, cy + 8, "Restart one section at a time.", C_DIM, 1);
    int y = cy + 26;
    for (int i = 0; i < subsys_count(); i++) {
        const subsys_t *s = subsys_at(i);
        int st = subsys_state_at(i);
        uint32_t c = s->core ? C_DIM : (st == SUBSYS_UP ? C_OK : C_WARN);
        gfx_fill(cx + 10, y + 4, 6, 6, c);
        char line[80];
        ksnprintf(line, sizeof line, "%-9s %s", s->id, subsys_state_name((subsys_state_t)st));
        gfx_text(cx + 24, y, line, s->core ? C_DIM : C_TEXT, 1);
        if (!s->core) {
            ksnprintf(line, sizeof line, "x%lu", (unsigned long)subsys_restarts(i));
            gfx_text(cx + cw - 46, y, line, C_DIM, 1);
        }
        y += 18;
    }
    int by = cy + ch - 34;
    if (by < y + 6) by = y + 6;
    if (by + 22 > cy + ch - 6) by = cy + ch - 28;
    gfx_fill(cx + 10, by, cw - 20, 22, C_BTN);
    gfx_round_frame(cx + 10, by, cw - 20, 22, C_BORDER);
    gfx_text(cx + 20, by + 7, "Rolling restart", C_ACCENT, 1);
}

/* ------------------------------------------------------------- chrome */

static void draw_wallpaper(void) {
    gfx_fill(0, 0, sw, sh, C_WALL);
    int tw = gfx_text_width("SPIRAL", 3);
    gfx_text(sw / 2 - tw / 2, sh / 2 - 60, "SPIRAL", 0x18222f, 3);
    gfx_text(20, sh - 18, "Spiral OS 0.1.0  -  soft reboot: one section at a time",
             0x2a3746, 1);
}

static void draw_panel(void) {
    gfx_fill(0, 0, sw, PANEL_H, C_PANEL);
    gfx_hline(0, PANEL_H - 1, sw, C_BORDER);
    gfx_text(10, 10, "SPIRAL", C_ACCENT, 1);
    static const char *names[4] = { "Terminal", "System", "Sections", "Kbd" };
    for (int i = 0; i < 4; i++) {
        int x = 78 + i * 86;
        bool active = (i < 3 && wins[i].open && focus == i) || (i == 3 && osk_open);
        gfx_fill(x, 4, 80, 20, active ? C_BTNH : C_BTN);
        gfx_text(x + 8, 10, names[i], active ? 0xffffff : C_TEXT, 1);
    }
    gfx_text(sw - 150, 10, uptime_text, C_DIM, 1);
    gfx_text(sw - 82, 10, clock_text, C_TEXT, 1);
}

static void draw_window(window_t *w) {
    if (!w->open) return;
    int focused = (focus == (int)(w - wins));
    gfx_fill(w->x + 4, w->y + 5, w->w, w->h, 0x070a0f);      /* shadow */
    gfx_fill(w->x, w->y, w->w, w->h, C_BORDER);
    gfx_fill(w->x + 1, w->y + 1, w->w - 2, TITLE_H - 1, focused ? C_TITLEF : C_TITLE);
    gfx_text(w->x + 8, w->y + 7, w->title, focused ? 0xffffff : C_DIM, 1);
    gfx_fill(w->x + w->w - 22, w->y + 6, 14, 12, focused ? 0x3a2a2f : 0x2a3038);
    gfx_text(w->x + w->w - 19, w->y + 7, "x", 0xf0c0c0, 1);
    gfx_fill(w->x + 1, w->y + TITLE_H, w->w - 2, 1, C_BORDER);
    if (!strcmp(w->id, "term")) draw_term(w);
    else if (!strcmp(w->id, "system")) draw_sys(w);
    else draw_sections(w);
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

typedef struct { int x, y, w, h; char ch; const char *label; int code; } osk_key_t;

static int osk_layout(osk_key_t *keys, int *out_x, int *out_y, int *out_w, int *out_h) {
    int cols = 11;
    int kw = OSK_KEY_W, kh = OSK_KEY_H, gap = OSK_GAP;
    int w = cols * (kw + gap) + gap + 8;
    int h = 5 * (kh + gap) + gap + 8;
    int x = (sw - w) / 2;
    int y = sh - h - 8;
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
    gfx_fill(x + 4, y + 5, w, h, 0x070a0f);
    gfx_fill(x, y, w, h, 0x1a2330);
    gfx_round_frame(x, y, w, h, C_BORDER);
    for (int i = 0; i < n; i++) {
        osk_key_t *k = &keys[i];
        gfx_fill(k->x, k->y, k->w, k->h, C_BTN);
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
    return true;   /* inside the panel: swallow the click */
}

/* -------------------------------------------------------------- cursor */

static void cursor_shape(int x, int y, uint32_t color) {
    for (int r = 0; r < 11; r++) gfx_hline(x, y + r, r + 1, color);
    gfx_fill(x + 3, y + 11, 3, 7, color);
    gfx_fill(x + 2, y + 11, 1, 2, color);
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
            if (dx || dy) cursor_shape(x + dx, y + dy, 0x05070a);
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
    gfx_set_clip(x, y, x + w, y + h);
    draw_wallpaper();
    draw_panel();
    for (int i = 0; i < WIN_MAX; i++) if (i != focus) draw_window(&wins[i]);
    draw_window(&wins[focus]);
    if (osk_open) draw_osk();
    gfx_clear_clip();
}

void desktop_present(void) {
    if (!ready) return;
    /* Idle frames are free: without a dirty rectangle there is nothing to
     * repaint and the compositor returns immediately. */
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
    if (wins[focus].open &&
        x >= wins[focus].x && y >= wins[focus].y &&
        x < wins[focus].x + wins[focus].w && y < wins[focus].y + wins[focus].h)
        return &wins[focus];
    for (int i = WIN_MAX - 1; i >= 0; i--) {
        window_t *w = &wins[i];
        if (i == focus || !w->open) continue;
        if (x >= w->x && y >= w->y && x < w->x + w->w && y < w->y + w->h) return w;
    }
    return NULL;
}

static void restart_from_ui(const char *id) {
    if (subsys_busy()) return;
    term_text("\n");
    subsys_restart_by_name(id, desktop_terminal_stream());
    dirty_full();
}

static void panel_click(int x) {
    int idx = (x - 78) / 86;
    if (x < 78 || idx > 3) return;
    if (idx == 3) {
        osk_open = !osk_open;
        dirty_full();
        return;
    }
    wins[idx].open = true;
    focus = idx;
    dirty_full();
}

static void sections_click(int lx, int ly) {
    window_t *w = &wins[W_SECT];
    int cx = w->x + 1, cy = w->y + TITLE_H;
    int cw = w->w - 2, ch = w->h - TITLE_H - 1;
    int y = cy + 26;
    for (int i = 0; i < subsys_count(); i++) {
        if (ly >= y && ly < y + 18 && lx >= cx && lx < cx + cw) {
            const subsys_t *s = subsys_at(i);
            if (s->core) {
                const char *msg = "softboot: the core has no restart path\n";
                desktop_stream_write(NULL, msg, strlen(msg));
            } else {
                restart_from_ui(s->id);
            }
            return;
        }
        y += 18;
    }
    int by = cy + ch - 34;
    if (by < y + 6) by = y + 6;
    if (by + 22 > cy + ch - 6) by = cy + ch - 28;
    if (ly >= by && ly < by + 22) {
        const char *msg = "\nrolling restart from the desktop\n";
        desktop_stream_write(NULL, msg, strlen(msg));
        subsys_rolling_restart(desktop_terminal_stream());
        dirty_full();
    }
}

static void pointer_press(int x, int y) {
    if (osk_open && osk_hit(x, y)) return;
    if (y < PANEL_H) { panel_click(x); return; }

    window_t *w = win_at(x, y);
    if (!w) return;
    focus = (int)(w - wins);
    dirty_full();
    if (y < w->y + TITLE_H) {
        if (x >= w->x + w->w - 24 && x < w->x + w->w - 6) {
            w->open = false;
            dirty_full();
            return;
        }
        drag_win = focus;
        drag_dx = x - w->x;
        drag_dy = y - w->y;
        return;
    }
    if (!strcmp(w->id, "sections")) sections_click(x, y);
}

static void pointer_release(void) {
    if (drag_win >= 0) {
        drag_win = -1;
        dirty_full();
    }
}

static void handle_pointer(const in_pointer *ev) {
    int old_x = cursor_x, old_y = cursor_y;
    want_x = ev->x;
    want_y = ev->y;

    if (drag_win >= 0 && (ev->buttons & POINTER_LEFT)) {
        window_t *w = &wins[drag_win];
        int nx = ev->x - drag_dx, ny = ev->y - drag_dy;
        if (ny < PANEL_H) ny = PANEL_H;
        if (nx < -w->w + 40) nx = -w->w + 40;
        if (nx > sw - 40) nx = sw - 40;
        if (ny > sh - 30) ny = sh - 30;
        if (nx != w->x || ny != w->y) {
            dirty_win(w);
            w->x = nx;
            w->y = ny;
            dirty_win(w);
        }
    }
    if (ev->changed & POINTER_LEFT) {
        if (ev->buttons & POINTER_LEFT) pointer_press(ev->x, ev->y);
        else pointer_release();
    }
    /* Repaint the pointer's old and new neighbourhoods. */
    dirty_add(old_x - 2, old_y - 2, CUR_W + 4, CUR_H + 4);
    dirty_add(ev->x - 2, ev->y - 2, CUR_W + 4, CUR_H + 4);
}

/* ------------------------------------------------------------- keyboard */

static void focus_window(int idx) {
    if (idx < 0 || idx >= WIN_MAX) return;
    wins[idx].open = true;
    focus = idx;
    dirty_full();
}

static void handle_key(const in_event *ev) {
    switch (ev->type) {
    case IN_F1:
        osk_open = !osk_open;
        dirty_full();
        return;
    case IN_F2:
        focus_window(W_TERM);
        return;
    case IN_F3:
        focus_window(W_SECT);
        return;
    case IN_F4:
        focus_window(W_SYS);
        return;
    case IN_ESC:
        if (osk_open) { osk_open = false; dirty_full(); }
        return;
    default:
        /* The terminal is the only text field, so typing always goes there,
         * even after clicking another window. */
        if (!wins[W_TERM].open) return;
        if (focus != W_TERM) { focus = W_TERM; dirty_full(); }
        term_key(ev);
        return;
    }
}

/* ---------------------------------------------------------------- clock */

void rtc_now(int *hh, int *mm, int *ss) {
    outb(0x70, 0x0A);
    for (int i = 0; i < 100000 && (inb(0x71) & 0x80); i++) cpu_relax();
    outb(0x70, 0x00); int s = inb(0x71);
    outb(0x70, 0x02); int m = inb(0x71);
    outb(0x70, 0x04); int h = inb(0x71);
    outb(0x70, 0x0B); int b = inb(0x71);
    if (!(b & 0x04)) {   /* BCD */
        s = (s & 0x0F) + ((s >> 4) * 10);
        m = (m & 0x0F) + ((m >> 4) * 10);
        h = (h & 0x0F) + ((h >> 4) * 10);
    }
    if (hh) *hh = h & 0x7F;
    if (mm) *mm = m;
    if (ss) *ss = s;
}

/* --------------------------------------------------------------- public */

bool desktop_active(void) { return ready; }

uint64_t desktop_frames(void) { return frame_count; }
uint64_t desktop_pixels(void) { return pixel_count; }

static void layout(void) {
    const gfx_info_t *gi = gfx_info();
    sw = (int)gi->width;
    sh = (int)gi->height;
    int top = PANEL_H + 16;
    int avail = sh - top - 14;
    int term_w = sw * 68 / 100;
    if (term_w < 380) term_w = sw - 32;
    wins[W_TERM] = (window_t){ "term", "conch  -  spiral shell", 16, top, term_w, avail, true };
    int sx = 16 + term_w + 12;
    int swd = sw - sx - 16;
    int sysh = avail * 45 / 100;
    wins[W_SYS] = (window_t){ "system", "system", sx, top, swd, sysh, true };
    wins[W_SECT] = (window_t){ "sections", "sections", sx, top + sysh + 10, swd,
                               avail - sysh - 10, true };
    dirty_full();
}

/* A section restarted: repaint the sections window so its state and restart
 * counters are current even when the caller is a command, not a click. */
void desktop_sections_changed(void) {
    if (!ready || !wins[W_SECT].open) return;
    dirty_win(&wins[W_SECT]);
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
    ready = true;
    layout();
    if (!term_ready) term_reset_grid();
    drag_win = -1;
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
        ksnprintf(clock_text, sizeof clock_text, "%02d:%02d:%02d", hh, mm, ss);
        ksnprintf(uptime_text, sizeof uptime_text, "up %lus",
                  (unsigned long)(now / 1000));
        dirty_add(sw - 156, 8, 150, 14);
    }
    if (now - last_sys >= 500) {
        last_sys = now;
        if (wins[W_SYS].open)
            dirty_add(wins[W_SYS].x + 1, wins[W_SYS].y + TITLE_H,
                      wins[W_SYS].w - 2, wins[W_SYS].h - TITLE_H - 1);
    }
    if (now - last_blink >= 500) {
        last_blink = now;
        if (wins[W_TERM].open && focus == W_TERM && term.rows > 0) {
            dirty_add(wins[W_TERM].x + 1,
                      wins[W_TERM].y + TITLE_H + 4 + (term.rows - 1) * TERM_LH,
                      wins[W_TERM].w - 2, TERM_LH);
        }
    }
    desktop_present();
}

void desktop_loop(void) {
    if (!ready) {
        for (;;) cpu_hlt();
    }
    term_text("Spiral OS 0.1.0 desktop\n");
    term_text("mouse, keyboard and touch are live.  F1 on-screen keyboard, F2 terminal,\n");
    term_text("F3 sections (soft reboot), F4 system.  Type commands below.\n\n");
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
    for (int i = 0; i < WIN_MAX; i++)
        stream_printf(out, "  window %-9s %s  %d,%d %dx%d\n", wins[i].id,
                      wins[i].open ? "open" : "closed", wins[i].x, wins[i].y,
                      wins[i].w, wins[i].h);
    stream_printf(out, "  keyboard %s, pointer %s\n", osk_open ? "shown" : "hidden",
                  input_pointer_source());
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
        osk_open = !osk_open;
        dirty_full();
        desktop_present();
        stream_printf(out, "desktop: on-screen keyboard %s\n", osk_open ? "shown" : "hidden");
        return 0;
    }
    if (!strcmp(sub, "open") || !strcmp(sub, "close")) {
        if (argc < 3) { stream_printf(out, "usage: desktop open|close term|system|sections\n"); return 2; }
        int idx = -1;
        if (!strcmp(argv[2], "term") || !strcmp(argv[2], "terminal")) idx = W_TERM;
        if (!strcmp(argv[2], "system")) idx = W_SYS;
        if (!strcmp(argv[2], "sections")) idx = W_SECT;
        if (idx < 0) { stream_printf(out, "desktop: no such window\n"); return 2; }
        wins[idx].open = !strcmp(sub, "open");
        focus = idx;
        dirty_full();
        desktop_present();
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
        return 0;
    }
    stream_printf(out, "desktop: unknown subcommand '%s'\n", sub);
    return 2;
}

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
    in_pointer ev;
    memset(&ev, 0, sizeof ev);
    ev.x = (int16_t)(78 + 86 + 10); ev.y = 12;
    ev.buttons = POINTER_LEFT; ev.changed = POINTER_LEFT;
    handle_pointer(&ev);
    ev.buttons = 0;
    handle_pointer(&ev);
    bool ok = (focus == W_SYS);
    stream_printf(out, "  panel hit test               %s\n", ok ? "ok" : "FAIL");
    if (!ok) fails++;
    focus = before;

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
    osk_open = false;
    dirty_full();
    return fails;
}
