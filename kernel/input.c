/* Spiral kernel - keyboard and serial input */
#include "kernel.h"

#define INPUT_QUEUE 512

static in_event queue[INPUT_QUEUE];
static volatile unsigned q_head, q_tail;
static volatile bool ctrl_c_flag;

static bool shift_down, caps_lock, ctrl_down, alt_down, extended;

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

static unsigned q_next(unsigned i) {
    return (i + 1) % INPUT_QUEUE;
}

static bool q_empty(void) {
    return q_head == q_tail;
}

void input_push_event(int type, char ch) {
    unsigned next = q_next(q_head);
    if (next == q_tail) return; /* queue full: drop */
    queue[q_head].type = type;
    queue[q_head].ch = ch;
    q_head = next;
    if (type == IN_CTRL_C) ctrl_c_flag = true;
}

void input_push_char(char c) {
    input_push_event(IN_CHAR, c);
}

bool input_has_event(void) {
    return !q_empty();
}

in_event input_get(void) {
    for (;;) {
        input_poll_serial();
        if (!q_empty()) {
            in_event ev = queue[q_tail];
            q_tail = q_next(q_tail);
            return ev;
        }
        if (cpu_flags() & 0x200) cpu_hlt();
        else cpu_relax();
    }
}

bool input_ctrl_c_pending(void) {
    return ctrl_c_flag;
}

void input_clear_ctrl_c(void) {
    ctrl_c_flag = false;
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

void keyboard_irq(void) {
    uint8_t sc = inb(0x60);
    bool release = (sc & 0x80) != 0;
    uint8_t code = sc & 0x7F;

    if (sc == 0xE0) { extended = true; return; }

    if (extended) {
        extended = false;
        handle_named_key(code, release);
        return;
    }

    if (code == 0x2A || code == 0x36) { shift_down = !release; return; }
    if (code == 0x1D) { ctrl_down = !release; return; }
    if (code == 0x38) { alt_down = !release; return; }
    if (code == 0x3A && !release) { caps_lock = !caps_lock; return; }
    if (release) return;

    if (code == 0x1C) { input_push_event(IN_ENTER, '\n'); return; }
    if (code == 0x0E) { input_push_event(IN_BACKSPACE, 0); return; }
    if (code == 0x0F) { input_push_event(IN_TAB, 0); return; }

    if (ctrl_down) {
        switch (code) {
        case 0x1E: input_push_event(IN_CTRL_A, 0); return;
        case 0x2E: input_push_event(IN_CTRL_C, 0); return;
        case 0x20: input_push_event(IN_CTRL_D, 0); return;
        case 0x12: input_push_event(IN_CTRL_E, 0); return;
        case 0x25: input_push_event(IN_CTRL_K, 0); return;
        case 0x26: input_push_event(IN_CTRL_L, 0); return;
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
    if (alt_down) return;
    input_push_event(IN_CHAR, c);
}

/* ---------------------------------------------------------------- serial */

static int serial_esc_state;
static int serial_esc_pending3;

void input_poll_serial(void) {
    while (serial_rx_ready()) {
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
        case 0x0B: input_push_event(IN_CTRL_K, 0); break;
        case 0x0C: input_push_event(IN_CTRL_L, 0); break;
        case 0x15: input_push_event(IN_CTRL_U, 0); break;
        case 0x17: input_push_event(IN_CTRL_W, 0); break;
        default:
            if ((unsigned char)c >= 0x20) input_push_event(IN_CHAR, c);
            break;
        }
    }
}

void input_init(void) {
    q_head = q_tail = 0;
    ctrl_c_flag = false;
    shift_down = caps_lock = ctrl_down = alt_down = extended = false;
    serial_esc_state = 0;
    serial_esc_pending3 = 0;
    /* drain anything the UART latched during boot */
    while (serial_rx_ready()) (void)serial_getc();
}
