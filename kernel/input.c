/* Spiral kernel - keyboard, mouse and touch input
 *
 * Four sources feed one input model:
 *
 *   keyboard    PS/2 IRQ1, or USB HID boot reports behind xHCI on machines
 *               without an 8042; translated to text/navigation events for
 *               conch and to raw key events for the desktop.
 *   mouse       PS/2 IRQ12 IntelliMouse packets, or USB HID boot reports
 *               behind xHCI; relative movement with clamping and buttons.
 *   touchscreen absolute coordinates from the COM2 digitizer protocol
 *               (T x y state), plus the gesture mapping: tap = click,
 *               drag = move with the button held, long-press = right click.
 *
 * The pointer queue is a ring of in_pointer records, so the desktop sees
 * press/release order and never loses a click between frames.
 */
#include "kernel.h"
#include "gfx.h"
#include "net.h"
#include "xhci.h"

#define INPUT_QUEUE   512
#define POINTER_QUEUE 64

static in_event queue[INPUT_QUEUE];
static volatile unsigned q_head, q_tail;
static volatile bool ctrl_c_flag;

static bool shift_down, caps_lock, num_lock, ctrl_down, alt_down, extended;
static uint64_t kbd_irqs, mouse_irqs, touch_events;
static bool ps2_ready;

uint64_t input_kbd_irqs(void) { return kbd_irqs; }
uint64_t input_mouse_irqs(void) { return mouse_irqs; }
uint64_t input_touch_events(void) { return touch_events; }

/* ------------------------------------------------------------- key tables */

static const char kbd_normal[128] = {
    [0x00] = 0,    [0x01] = 0x1B, [0x02] = '1',  [0x03] = '2',
    [0x04] = '3',  [0x05] = '4',  [0x06] = '5',  [0x07] = '6',
    [0x08] = '7',  [0x09] = '8',  [0x0A] = '9',  [0x0B] = '0',
    [0x0C] = '-',  [0x0D] = '=',  [0x0E] = '\b', [0x0F] = '\t',
    [0x10] = 'q',  [0x11] = 'w',  [0x12] = 'e',  [0x13] = 'r',
    [0x14] = 't',  [0x15] = 'y',  [0x16] = 'u',  [0x17] = 'i',
    [0x18] = 'o',  [0x19] = 'p',  [0x1A] = '[',  [0x1B] = ']',
    [0x1C] = '\n', [0x1E] = 'a',  [0x1F] = 's',  [0x20] = 'd',
    [0x21] = 'f',  [0x22] = 'g',  [0x23] = 'h',  [0x24] = 'j',
    [0x25] = 'k',  [0x26] = 'l',  [0x27] = ';',  [0x28] = '\'',
    [0x29] = '`',  [0x2B] = '\\', [0x2C] = 'z',  [0x2D] = 'x',
    [0x2E] = 'c',  [0x2F] = 'v',  [0x30] = 'b',  [0x31] = 'n',
    [0x32] = 'm',  [0x33] = ',',  [0x34] = '.',  [0x35] = '/',
    [0x37] = '*',  [0x39] = ' ',
};

static const char kbd_shift[128] = {
    [0x00] = 0,    [0x01] = 0x1B, [0x02] = '!',  [0x03] = '@',
    [0x04] = '#',  [0x05] = '$',  [0x06] = '%',  [0x07] = '^',
    [0x08] = '&',  [0x09] = '*',  [0x0A] = '(',  [0x0B] = ')',
    [0x0C] = '_',  [0x0D] = '+',  [0x0E] = '\b', [0x0F] = '\t',
    [0x10] = 'Q',  [0x11] = 'W',  [0x12] = 'E',  [0x13] = 'R',
    [0x14] = 'T',  [0x15] = 'Y',  [0x16] = 'U',  [0x17] = 'I',
    [0x18] = 'O',  [0x19] = 'P',  [0x1A] = '{',  [0x1B] = '}',
    [0x1C] = '\n', [0x1E] = 'A',  [0x1F] = 'S',  [0x20] = 'D',
    [0x21] = 'F',  [0x22] = 'G',  [0x23] = 'H',  [0x24] = 'J',
    [0x25] = 'K',  [0x26] = 'L',  [0x27] = ':',  [0x28] = '"',
    [0x29] = '~',  [0x2B] = '|',  [0x2C] = 'Z',  [0x2D] = 'X',
    [0x2E] = 'C',  [0x2F] = 'V',  [0x30] = 'B',  [0x31] = 'N',
    [0x32] = 'M',  [0x33] = '<',  [0x34] = '>',  [0x35] = '?',
    [0x37] = '*',  [0x39] = ' ',
};

/* ------------------------------------------------------------ event queue */

static unsigned q_next(unsigned i) { return (i + 1) % INPUT_QUEUE; }
static bool q_empty(void) { return q_head == q_tail; }

/* The event and pointer rings have two producers: IRQ handlers and the main
 * loop (touch reports, the on-screen keyboard).  A producer reserves its slot
 * with interrupts off so a head update can never be lost mid-write. */
static uint64_t q_lock(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void q_unlock(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

void input_push_event(int type, char ch) {
    uint64_t flags = q_lock();
    unsigned next = q_next(q_head);
    if (next == q_tail) { q_unlock(flags); return; } /* queue full: drop */
    queue[q_head].type = type;
    queue[q_head].ch = ch;
    q_head = next;
    if (type == IN_CTRL_C) ctrl_c_flag = true;
    q_unlock(flags);
}

/* Device input is polled from the timer IRQ only (see arch.c), so the COM1
 * and COM2 parsers have a single owner.  The touch enable switch and reset
 * are also called from the main loop, so they take q_lock. */
bool input_caps_lock(void) { return caps_lock; }
void input_toggle_caps(void) { caps_lock = !caps_lock; }
bool input_num_lock(void) { return num_lock; }
void input_toggle_num(void) { num_lock = !num_lock; }

bool input_poll_event(in_event *ev) {
    if (q_empty()) return false;
    *ev = queue[q_tail];
    q_tail = q_next(q_tail);
    return true;
}

in_event input_get(void) {
    in_event ev;
    for (;;) {
        if (input_poll_event(&ev)) return ev;
        net_poll();     /* DHCP, TCP timers and the HTTP server run while idle */
        if (cpu_flags() & 0x200) cpu_hlt();
        else cpu_relax();
    }
}

bool input_ctrl_c_pending(void) { return ctrl_c_flag; }
void input_clear_ctrl_c(void) { ctrl_c_flag = false; }

/* --------------------------------------------------------- pointer state */

static int16_t ptr_x, ptr_y;
static uint8_t ptr_buttons;
static bool mouse_wheel;
static uint8_t mouse_packet[4];
static int mouse_phase;
static const char *ptr_source = "none";

static in_pointer pq[POINTER_QUEUE];
static volatile unsigned pq_head, pq_tail;

static void screen_size(int *w, int *h) {
    const gfx_info_t *gi = gfx_info();
    if (gi->ready) {
        *w = (int)gi->width;
        *h = (int)gi->height;
    } else {
        *w = 1024;
        *h = 768;
    }
}

static void pointer_push(int16_t x, int16_t y, int16_t dx, int16_t dy,
                         uint8_t buttons, uint8_t changed, int8_t wheel,
                         bool touch, bool tap, bool longpress) {
    uint64_t flags = q_lock();
    unsigned next = (pq_head + 1) % POINTER_QUEUE;
    if (next == pq_tail) {
        /* Drop the oldest movement so a press is never lost. */
        if (!(pq[pq_tail].changed)) pq_tail = (pq_tail + 1) % POINTER_QUEUE;
        else { q_unlock(flags); return; }
    }
    in_pointer *e = &pq[pq_head];
    e->x = x;
    e->y = y;
    e->dx = dx;
    e->dy = dy;
    e->buttons = buttons;
    e->changed = changed;
    e->wheel = wheel;
    e->touch = touch ? 1 : 0;
    e->tap = tap ? 1 : 0;
    e->longpress = longpress ? 1 : 0;
    pq_head = next;
    q_unlock(flags);
}

bool input_poll_pointer(in_pointer *out) {
    if (pq_head == pq_tail) return false;
    *out = pq[pq_tail];
    pq_tail = (pq_tail + 1) % POINTER_QUEUE;
    return true;
}

void input_pointer_state(in_pointer *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->x = ptr_x;
    out->y = ptr_y;
    out->buttons = ptr_buttons;
}

void input_pointer_center(void) {
    int w, h;
    screen_size(&w, &h);
    ptr_x = (int16_t)(w / 2);
    ptr_y = (int16_t)(h / 2);
    ptr_buttons = 0;
}

const char *input_pointer_source(void) { return ptr_source; }

static void pointer_move(int dx, int dy, int8_t wheel, uint8_t buttons, uint8_t changed) {
    int w, h;
    screen_size(&w, &h);
    int nx = ptr_x + dx, ny = ptr_y + dy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx > w - 1) nx = w - 1;
    if (ny > h - 1) ny = h - 1;
    int16_t ax = (int16_t)(nx - ptr_x), ay = (int16_t)(ny - ptr_y);
    ptr_x = (int16_t)nx;
    ptr_y = (int16_t)ny;
    ptr_buttons = buttons;
    pointer_push(ptr_x, ptr_y, ax, ay, buttons, changed, wheel, false, false, false);
}

/* A relative USB HID mouse report: the buttons and the signed movement
 * from a boot-protocol report, with Y flipped into screen coordinates. */
void input_pointer_report(int dx, int dy, uint8_t buttons) {
    uint8_t changed = (uint8_t)(buttons ^ ptr_buttons);
    ptr_source = "usb-mouse";
    pointer_move(dx, -dy, 0, buttons, changed);
}


/* ------------------------------------------------------------ PS/2 mouse */

#define PS2_STATUS 0x64
#define PS2_DATA   0x60

static bool ps2_wait_write(void) {
    for (int i = 0; i < 100000; i++) {
        if (!(inb(PS2_STATUS) & 0x02)) return true;
        cpu_relax();
    }
    return false;
}

static bool ps2_wait_read(void) {
    for (int i = 0; i < 100000; i++) {
        if (inb(PS2_STATUS) & 0x01) return true;
        cpu_relax();
    }
    return false;
}

/* 8042 commands (0xA8, 0x20, 0x60, 0xD4, ...) go to the command port; only
 * data bytes for the keyboard or the auxiliary device go to 0x60. */
static void ps2_cmd(uint8_t v) {
    if (!ps2_wait_write()) return;
    outb(PS2_STATUS, v);
}

static void ps2_data(uint8_t v) {
    if (!ps2_wait_write()) return;
    outb(PS2_DATA, v);
}

static int ps2_read(void) {
    if (!ps2_wait_read()) return -1;
    return (int)inb(PS2_DATA);
}

/* Throw away bytes left over from the firmware (or a previous command) so a
 * config read never mistakes a mouse ACK for the configuration byte.  Writing
 * 0xFA as the config byte would set bit 4 and disable the keyboard clock. */
static void ps2_drain(void) {
    for (int i = 0; i < 64; i++) {
        if (!(inb(PS2_STATUS) & 0x01)) break;
        (void)inb(PS2_DATA);
    }
}

static int mouse_cmd(uint8_t v) {
    if (!ps2_wait_write()) return -1;
    ps2_cmd(0xD4);            /* next data byte goes to the auxiliary port */
    ps2_data(v);
    for (int i = 0; i < 8; i++) {
        int r = ps2_read();
        if (r < 0) return -1;
        if (r == 0xFA) return 0;            /* ACK */
        if (r != 0xFE) return 0;            /* resend: tolerated */
    }
    return -1;
}

static void mouse_apply_packet(void) {
    uint8_t flags = mouse_packet[0];
    int16_t dx = (int16_t)(int8_t)mouse_packet[1];
    int16_t dy = (int16_t)(int8_t)mouse_packet[2];
    int8_t wheel = mouse_wheel ? (int8_t)mouse_packet[3] : 0;

    if (flags & 0x40) dx = 0;  /* X overflow: drop the jump */
    if (flags & 0x80) dy = 0;

    uint8_t buttons = 0;
    if (flags & 0x01) buttons |= POINTER_LEFT;
    if (flags & 0x02) buttons |= POINTER_RIGHT;
    if (flags & 0x04) buttons |= POINTER_MIDDLE;
    uint8_t changed = (uint8_t)(buttons ^ ptr_buttons);
    ptr_source = mouse_wheel ? "ps2-mouse+wheel" : "ps2-mouse";
    pointer_move(dx, -dy, wheel, buttons, changed);
}

static void mouse_byte(uint8_t data) {
    if (mouse_phase == 0 && !(data & 0x08)) return;   /* resynchronise */
    mouse_packet[mouse_phase++] = data;
    if (mouse_phase == (mouse_wheel ? 4 : 3)) {
        mouse_phase = 0;
        mouse_apply_packet();
    }
}

/* The 8042 handshake is a request/response conversation.  Keep timer IRQs
 * out of it: the PS/2 poll they run would otherwise read the configuration
 * byte or a device ID before ps2_read() gets it. */
static uint64_t ps2_lock(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void ps2_unlock(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static bool mouse_init(void) {
    mouse_phase = 0;
    mouse_wheel = false;

    uint64_t flags = ps2_lock();
    ps2_drain();
    ps2_cmd(0xA8);                   /* enable the auxiliary (mouse) port */
    ps2_cmd(0x20);                   /* read controller configuration */
    int cfg = ps2_read();
    int cfg_ok = -1;
    if (cfg >= 0) {
        uint8_t want = (uint8_t)((cfg & ~0x30) | 0x03);  /* clocks on, IRQ1+IRQ12 */
        ps2_cmd(0x60);               /* write controller configuration */
        ps2_data(want);
        ps2_cmd(0x20);
        int back = ps2_read();
        cfg_ok = back >= 0 ? back : want;
    }
    /* If the config could not be read, leave the controller exactly as the
     * firmware set it: a working keyboard matters more than the mouse. */

    mouse_cmd(0xF6);                 /* defaults */
    mouse_cmd(0xF3); mouse_cmd(200);
    mouse_cmd(0xF3); mouse_cmd(100);
    mouse_cmd(0xF3); mouse_cmd(80);
    mouse_cmd(0xF2);                 /* get id: 3 means IntelliMouse */
    int id = ps2_read();
    if (id == 3) {
        mouse_wheel = true;
    } else {
        /* The sample-rate sequence may have switched some devices; make the
         * packet size explicit by re-running defaults. */
        mouse_cmd(0xF6);
        mouse_cmd(0xF3); mouse_cmd(100);
    }
    mouse_cmd(0xE8); mouse_cmd(3);   /* 8 counts/mm */
    mouse_cmd(0xE6);                 /* 1:1 scaling */
    mouse_cmd(0xF4);                 /* enable reporting */
    mouse_phase = 0;
    ptr_source = mouse_wheel ? "ps2-mouse+wheel" : "ps2-mouse";

    /* A keyboard echo is the honest readiness signal: a controller can answer
     * its config read while the keyboard is dead, and firmware can refuse the
     * config read while the keyboard still works.  Drain first so a mouse ACK
     * cannot be mistaken for the echo. */
    ps2_drain();
    bool kb_echo = false;
    ps2_data(0xEE);
    for (int i = 0; i < 2; i++) {
        int r = ps2_read();
        if (r < 0) break;
        if (r == 0xEE) { kb_echo = true; break; }
    }
    ps2_unlock(flags);

    kprintf("[ ok ] ps/2: keyboard%s, %s (id %d, 8042 cfg %02x->%02x, irq mask %02x/%02x)\n",
            kb_echo ? "" : " (no echo)", ptr_source, id,
            cfg >= 0 ? cfg : -1, cfg_ok, inb(0x21), inb(0xA1));
    /* Ready if either device answered: one live input path keeps the section
     * usable, and a dead mouse must not fail a working keyboard. */
    return kb_echo || id >= 0;
}

/* ------------------------------------------------------------------ touch */

#define TOUCH_DOWN 1
#define TOUCH_UP   0
#define TOUCH_MOVE 2

static char touch_line[48];
static int touch_len;
static bool touch_active;
static bool touch_moved;
static int touch_start_x, touch_start_y;
static uint64_t touch_start_ms;
static bool touch_long_sent;
/* The desktop's Settings window owns this switch.  It is a preference, not a
 * probe result: a panel that is absent never produces reports either way, and
 * a panel that works can still be muted by the user. */
static volatile bool touch_enabled = true;

bool input_touch_enabled(void) { return touch_enabled; }

void input_set_touch_enabled(bool on) {
    /* The timer IRQ owns the parser.  Take its lock so a report can never be
     * parsed against a half-updated switch or a half-reset gesture. */
    uint64_t flags = q_lock();
    touch_enabled = on;
    input_touch_reset();
    q_unlock(flags);
}

void input_touch_reset(void) {
    uint64_t flags = q_lock();
    bool was_active = touch_active;
    touch_len = 0;
    touch_active = false;
    touch_moved = false;
    touch_long_sent = false;
    /* Only a touch-owned press is dropped here: muting the panel must not
     * clear a PS/2 mouse button the user is still holding. */
    if (was_active) ptr_buttons = 0;
    q_unlock(flags);
}

static void touch_emit(uint8_t buttons, uint8_t changed, bool tap, bool longpress) {
    pointer_push((int16_t)ptr_x, (int16_t)ptr_y, 0, 0, buttons, changed, 0,
                 true, tap, longpress);
}

static void touch_report(int rx, int ry, int state, int pressure) {
    int w, h;
    screen_size(&w, &h);
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    if (rx > 32767) rx = 32767;
    if (ry > 32767) ry = 32767;
    int nx = (int)((int64_t)rx * (w - 1) / 32767);
    int ny = (int)((int64_t)ry * (h - 1) / 32767);
    int16_t dx = (int16_t)(nx - ptr_x), dy = (int16_t)(ny - ptr_y);
    ptr_x = (int16_t)nx;
    ptr_y = (int16_t)ny;
    ptr_source = "touch";
    (void)pressure;
    touch_events++;

    if (state == TOUCH_DOWN && !touch_active) {
        touch_active = true;
        touch_moved = false;
        touch_long_sent = false;
        touch_start_x = nx;
        touch_start_y = ny;
        touch_start_ms = arch_ticks_ms();
        ptr_buttons = POINTER_LEFT;
        pointer_push(ptr_x, ptr_y, dx, dy, POINTER_LEFT, POINTER_LEFT, 0,
                     true, false, false);
    } else if (state == TOUCH_MOVE) {
        if (touch_active) {
            int ddx = nx - touch_start_x, ddy = ny - touch_start_y;
            if (ddx * ddx + ddy * ddy > 64) touch_moved = true;
            pointer_push(ptr_x, ptr_y, dx, dy, POINTER_LEFT, 0, 0, true, false, false);
        } else {
            pointer_push(ptr_x, ptr_y, dx, dy, 0, 0, 0, true, false, false);
        }
    } else if (state == TOUCH_UP && touch_active) {
        /* Only a finger that actually went down produces a release, so a
         * stray "up" report cannot become a phantom click. */
        bool tap = !touch_moved;
        touch_active = false;
        ptr_buttons = 0;
        pointer_push(ptr_x, ptr_y, 0, 0, 0, POINTER_LEFT, 0, true, tap, false);
    }
}

/* Long-press: held still for 700 ms produces one secondary click.  Runs from
 * the timer tick, so it works even if no further touch reports arrive. */
void input_poll_touch(void) {
    if (!touch_enabled) {
        /* Keep the UART drained so enabling the panel later starts from a
         * clean line instead of replaying reports that arrived while muted. */
        for (int budget = 0; budget < 128 && serial2_rx_ready(); budget++) {
            int ci = serial2_getc();
            if (ci == '\n') touch_len = 0;
        }
        if (touch_active) input_touch_reset();
        return;
    }
    for (int budget = 0; budget < 128 && serial2_rx_ready(); budget++) {
        int ci = serial2_getc();
        if (ci < 0) break;
        char c = (char)ci;
        if (c == '\r') continue;
        if (c != '\n') {
            if (touch_len < (int)sizeof touch_line - 1) touch_line[touch_len++] = c;
            continue;
        }
        touch_line[touch_len] = 0;
        touch_len = 0;
        if (touch_line[0] == 'R') { input_touch_reset(); continue; }
        if (touch_line[0] != 'T') continue;
        int x = 0, y = 0, state = -1, pressure = 0;
        int got = 0;
        const char *p = touch_line + 1;
        while (*p == ' ') p++;
        for (int field = 0; field < 4; field++) {
            if (*p < '0' || *p > '9') break;
            int v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (field == 0) x = v;
            else if (field == 1) y = v;
            else if (field == 2) state = v;
            else pressure = v;
            got = field + 1;
            while (*p == ' ') p++;
        }
        if (got < 3 || state < 0 || state > 2) continue;
        touch_report(x, y, state, pressure);
    }

    if (touch_active && !touch_moved && !touch_long_sent &&
        arch_ticks_ms() - touch_start_ms > 700) {
        touch_long_sent = true;
        /* Secondary click: press and release without disturbing the drag. */
        touch_emit((uint8_t)(ptr_buttons | POINTER_RIGHT), POINTER_RIGHT, false, true);
        touch_emit(ptr_buttons, POINTER_RIGHT, false, true);
    }
}

/* --------------------------------------------------------------- keyboard */

static void handle_named_key(uint8_t code, bool release) {
    if (release) return;
    switch (code) {
    case 0x48: input_push_event(IN_UP, 0); break;
    case 0x50: input_push_event(IN_DOWN, 0); break;
    case 0x4B: input_push_event(IN_LEFT, 0); break;
    case 0x4D: input_push_event(IN_RIGHT, 0); break;
    case 0x47: input_push_event(IN_HOME, 0); break;
    case 0x4F: input_push_event(IN_END, 0); break;
    case 0x53: input_push_event(IN_DELETE, 0); break;
    default: break;
    }
}

static void keyboard_byte(uint8_t sc) {
    bool release = (sc & 0x80) != 0;
    uint8_t code = sc & 0x7F;

    if (sc == 0xE0) { extended = true; return; }

    if (extended) {
        if (code == 0x1D) { ctrl_down = !release; extended = false; return; }
        if (code == 0x38) { alt_down = !release; extended = false; return; }
        extended = false;
        handle_named_key(code, release);
        return;
    }

    if (code == 0x2A || code == 0x36) { shift_down = !release; return; }
    if (code == 0x1D) { ctrl_down = !release; return; }
    if (code == 0x38) { alt_down = !release; return; }
    if (code == 0x3A && !release) { caps_lock = !caps_lock; return; }
    if (release) return;

    if (code == 0x01) { input_push_event(IN_ESC, 0x1B); return; }
    if (code == 0x3B) { input_push_event(IN_F1, 0); return; }
    if (code == 0x3C) { input_push_event(IN_F2, 0); return; }
    if (code == 0x3D) { input_push_event(IN_F3, 0); return; }
    if (code == 0x3E) { input_push_event(IN_F4, 0); return; }
    if (code == 0x3F) { input_push_event(IN_F5, 0); return; }
    if (code == 0x40) { input_push_event(IN_F6, 0); return; }
    if (code == 0x41) { input_push_event(IN_F7, 0); return; }
    if (code == 0x42) { input_push_event(IN_F8, 0); return; }
    if (code == 0x43) { input_push_event(IN_F9, 0); return; }
    if (code == 0x58) { input_push_event(IN_F12, 0); return; }
    if (code == 0x1C) { input_push_event(IN_ENTER, '\n'); return; }
    if (code == 0x0E) { input_push_event(IN_BACKSPACE, 0); return; }
    if (code == 0x0F) { input_push_event(IN_TAB, 0); return; }

    if (ctrl_down) {
        switch (code) {
        case 0x1E: input_push_event(IN_CTRL_A, 0); return;
        case 0x2E: input_push_event(IN_CTRL_C, 0); return;
        case 0x20: input_push_event(IN_CTRL_D, 0); return;
        case 0x12: input_push_event(IN_CTRL_E, 0); return;
        case 0x21: input_push_event(IN_CTRL_F, 0); return;
        case 0x25: input_push_event(IN_CTRL_K, 0); return;
        case 0x26: input_push_event(IN_CTRL_L, 0); return;
        case 0x13: input_push_event(IN_CTRL_R, 0); return;
        case 0x1F: input_push_event(IN_CTRL_S, 0); return;
        case 0x14: input_push_event(IN_CTRL_T, 0); return;
        case 0x16: input_push_event(IN_CTRL_U, 0); return;
        case 0x11: input_push_event(IN_CTRL_W, 0); return;
        case 0x17:
            input_push_event(IN_EOF, 0);
            return;
        default: break;
        }
    }

    char c = shift_down ? kbd_shift[code] : kbd_normal[code];
    if (!c) return;
    if (!shift_down && caps_lock && c >= 'a' && c <= 'z') c = (char)toupper(c);
    input_push_event(IN_CHAR, c);
}

/* --------------------------------------------------------- 8042 dispatch */

/* The keyboard and the auxiliary (mouse) port share one controller output
 * buffer.  Every pending byte is routed by status bit 5 (0x20 = auxiliary),
 * so a mouse packet is never decoded as scancodes and a byte whose IRQ line
 * is unavailable can never wedge the keyboard.  Both IRQ handlers drain the
 * buffer; the timer polls it as well so a queued byte is always consumed. */
static void ps2_dispatch(void) {
    for (int i = 0; i < 16; i++) {
        uint8_t st = inb(PS2_STATUS);
        if (!(st & 0x01)) break;
        uint8_t b = inb(PS2_DATA);
        if (st & 0x20) mouse_byte(b);
        else keyboard_byte(b);
    }
}

void keyboard_irq(void) {
    kbd_irqs++;
    ps2_dispatch();
}

void mouse_irq(void) {
    mouse_irqs++;
    ps2_dispatch();
}

void input_ps2_poll(void) {
    if (inb(PS2_STATUS) & 0x01) ps2_dispatch();
    xhci_poll();               /* drain the xHCI event ring from the tick */
}

/* ---------------------------------------------------------------- serial */

static int serial_esc_state;
static int serial_esc_pending3;

void input_poll_serial(void) {
    for (int budget = 0; budget < 256 && serial_rx_ready(); budget++) {
        int ci = serial_getc();
        if (ci < 0) break;
        char c = (char)ci;

        if (serial_esc_pending3) {
            serial_esc_pending3 = 0;
            if (c == '~') input_push_event(IN_DELETE, 0);
            continue;
        }

        if (serial_esc_state == 0) {
            if (c == 0x1B) { serial_esc_state = 1; continue; }
        } else if (serial_esc_state == 1) {
            if (c == '[') { serial_esc_state = 2; continue; }
            if (c == 'O') { serial_esc_state = 2; continue; }
            serial_esc_state = 0;
        } else {
            serial_esc_state = 0;
            switch (c) {
            case 'A': input_push_event(IN_UP, 0); break;
            case 'B': input_push_event(IN_DOWN, 0); break;
            case 'C': input_push_event(IN_RIGHT, 0); break;
            case 'D': input_push_event(IN_LEFT, 0); break;
            case 'H': input_push_event(IN_HOME, 0); break;
            case 'F': input_push_event(IN_END, 0); break;
            case '3': serial_esc_pending3 = 1; break;
            default: break;
            }
            continue;
        }

        switch (c) {
        case '\r':
        case '\n': input_push_event(IN_ENTER, '\n'); break;
        case 0x7F:
        case '\b': input_push_event(IN_BACKSPACE, 0); break;
        case '\t': input_push_event(IN_TAB, 0); break;
        case 0x03: input_push_event(IN_CTRL_C, 0); break;
        case 0x04: input_push_event(IN_CTRL_D, 0); break;
        case 0x01: input_push_event(IN_CTRL_A, 0); break;
        case 0x05: input_push_event(IN_CTRL_E, 0); break;
        case 0x06: input_push_event(IN_CTRL_F, 0); break;
        case 0x0B: input_push_event(IN_CTRL_K, 0); break;
        case 0x0C: input_push_event(IN_CTRL_L, 0); break;
        case 0x12: input_push_event(IN_CTRL_R, 0); break;
        case 0x13: input_push_event(IN_CTRL_S, 0); break;
        case 0x14: input_push_event(IN_CTRL_T, 0); break;
        case 0x15: input_push_event(IN_CTRL_U, 0); break;
        case 0x17: input_push_event(IN_CTRL_W, 0); break;
        default:
            if ((unsigned char)c >= 0x20) input_push_event(IN_CHAR, c);
            break;
        }
    }
}

/* ----------------------------------------------------------- lifecycle */

void input_init(void) {
    /* Keys already queued are kept: a restart of this section must not eat
     * input the user typed just before its turn. */
    ctrl_c_flag = false;
    shift_down = caps_lock = num_lock = ctrl_down = alt_down = extended = false;
    serial_esc_state = 0;
    serial_esc_pending3 = 0;
    pq_head = pq_tail = 0;

    serial2_init();
    input_touch_reset();
    ptr_buttons = 0;
    input_pointer_center();

    pic_set_mask(1, false);    /* keyboard */
    pic_set_mask(2, false);    /* PIC cascade */
    pic_set_mask(12, false);   /* PS/2 mouse */
    ps2_ready = mouse_init();

    /* drain anything the UART latched during boot or a restart */
    while (serial_rx_ready()) (void)serial_getc();

    /* Modern machines have no 8042: the keyboard and mouse are HID devices
     * behind xHCI.  The probe reports a missing controller instead of
     * pretending the PS/2 path is the hardware. */
    xhci_init();
}

bool input_ready(void) {
    return ps2_ready || xhci_info()->devices > 0;
}

void input_shutdown(void) {
    xhci_shutdown();
    pic_set_mask(12, true);
    pic_set_mask(1, true);
    ps2_drain();                  /* drop a queued mouse byte before restart */
    pq_head = pq_tail = 0;        /* pointer gestures in flight are dropped */
    ptr_buttons = 0;
    mouse_phase = 0;
    input_touch_reset();
}
