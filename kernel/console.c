/* Spiral kernel - serial + VGA text console with ANSI SGR support */
#include "kernel.h"

/* ------------------------------------------------------------------ UART */

#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00);   /* no UART interrupts */
    outb(COM1 + 3, 0x80);   /* DLAB on */
    outb(COM1 + 0, 0x01);   /* divisor 1 => 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);   /* 8N1 */
    outb(COM1 + 2, 0xC7);   /* FIFO on, clear, 14-byte trigger */
    outb(COM1 + 4, 0x03);   /* DTR + RTS, no interrupts */
}

static bool serial_tx_ready(void) {
    return (inb(COM1 + 5) & 0x20) != 0;
}

void serial_putc(char c) {
    if (c == '\n') {
        for (int guard = 0; guard < 100000 && !serial_tx_ready(); guard++) cpu_relax();
        outb(COM1, '\r');
    }
    for (int guard = 0; guard < 100000 && !serial_tx_ready(); guard++) cpu_relax();
    outb(COM1, (uint8_t)c);
}

bool serial_rx_ready(void) {
    return (inb(COM1 + 5) & 0x01) != 0;
}

int serial_getc(void) {
    if (!serial_rx_ready()) return -1;
    return (int)inb(COM1);
}

/* ------------------------------------------------------------------ UART2 */
/*
 * COM2 is wired to the touch digitizer.  A panel that speaks the simple
 * "T x y state" line protocol (see docs/DESKTOP.md) needs no other driver:
 * the kernel polls the UART from the timer tick, so a touch generates no
 * interrupt storm.  Real panels attach through the same in_pointer queue.
 */

#define COM2 0x2F8

static bool com2_present;

void serial2_init(void) {
    /* Probe the scratch register: an absent UART reads back 0xFF on every
     * port, which would otherwise look like an endless stream of data. */
    outb(COM2 + 7, 0x5A);
    com2_present = (inb(COM2 + 7) == 0x5A);
    if (!com2_present) return;

    outb(COM2 + 1, 0x00);
    outb(COM2 + 3, 0x80);
    outb(COM2 + 0, 0x01);
    outb(COM2 + 1, 0x00);
    outb(COM2 + 3, 0x03);
    outb(COM2 + 2, 0xC7);
    outb(COM2 + 4, 0x0B);   /* DTR + RTS + OUT2: some QEMU chardevs need OUT2 */
}

bool serial2_present(void) { return com2_present; }

bool serial2_rx_ready(void) {
    if (!com2_present) return false;
    return (inb(COM2 + 5) & 0x01) != 0;
}

int serial2_getc(void) {
    if (!serial2_rx_ready()) return -1;
    return (int)inb(COM2);
}

void serial2_puts(const char *s) {
    if (!com2_present) return;
    for (size_t i = 0; s[i]; i++) {
        int guard = 0;
        while (!(inb(COM2 + 5) & 0x20) && guard++ < 100000) cpu_relax();
        outb(COM2, (uint8_t)s[i]);
    }
}

/* ------------------------------------------------------------------- VGA */

#define VGA_WIDTH  80
#define VGA_HEIGHT 25
#define VGA_MEM    ((volatile uint16_t *)0xB8000)

static int vga_row, vga_col;
static uint8_t vga_attr = 0x07;
static bool color_enabled = true;

/* ANSI parser state */
static int an_state;
static int an_params[8];
static int an_nparam;
static int an_cur;
static bool an_have;

static const uint8_t ansi_to_vga[8] = {
    0, 4, 2, 6, 1, 5, 3, 7
};

static uint16_t vga_cell(char c, uint8_t attr) {
    return (uint16_t)(unsigned char)c | ((uint16_t)attr << 8);
}

static void vga_clear_row(int row, uint8_t attr) {
    for (int c = 0; c < VGA_WIDTH; c++) VGA_MEM[row * VGA_WIDTH + c] = vga_cell(' ', attr);
}

static void vga_scroll(void) {
    for (int r = 1; r < VGA_HEIGHT; r++)
        for (int c = 0; c < VGA_WIDTH; c++)
            VGA_MEM[(r - 1) * VGA_WIDTH + c] = VGA_MEM[r * VGA_WIDTH + c];
    vga_clear_row(VGA_HEIGHT - 1, vga_attr);
    vga_row = VGA_HEIGHT - 1;
}

static void vga_put_raw(char c) {
    if (c == '\n') {
        vga_col = 0;
        vga_row++;
    } else if (c == '\r') {
        vga_col = 0;
    } else if (c == '\b') {
        if (vga_col > 0) vga_col--;
    } else if (c == '\t') {
        int next = (vga_col + 8) & ~7;
        while (vga_col < next && vga_col < VGA_WIDTH) vga_put_raw(' ');
    } else {
        VGA_MEM[vga_row * VGA_WIDTH + vga_col] = vga_cell(c, vga_attr);
        vga_col++;
        if (vga_col >= VGA_WIDTH) {
            vga_col = 0;
            vga_row++;
        }
    }
    while (vga_row >= VGA_HEIGHT) vga_scroll();
}

static void sgr_apply(void) {
    if (an_nparam == 0) {
        vga_attr = 0x07;
        return;
    }
    for (int i = 0; i < an_nparam; i++) {
        int p = an_params[i];
        if (p == 0) vga_attr = 0x07;
        else if (p == 1) vga_attr |= 0x08;
        else if (p == 2) vga_attr &= (uint8_t)~0x08;
        else if (p == 7) vga_attr = (uint8_t)(((vga_attr & 0x0F) << 4) | ((vga_attr >> 4) & 0x0F));
        else if (p >= 30 && p <= 37) vga_attr = (uint8_t)((vga_attr & 0xF0) | ansi_to_vga[p - 30]);
        else if (p == 39) vga_attr = (uint8_t)((vga_attr & 0xF0) | 0x07);
        else if (p >= 40 && p <= 47) vga_attr = (uint8_t)((vga_attr & 0x0F) | (ansi_to_vga[p - 40] << 4));
        else if (p == 49) vga_attr = (uint8_t)((vga_attr & 0x0F) | 0x70);
        else if (p >= 90 && p <= 97) vga_attr = (uint8_t)((vga_attr & 0xF0) | 0x08 | ansi_to_vga[p - 90]);
    }
}

static void ansi_byte(char c) {
    if (!color_enabled) return;

    switch (an_state) {
    case 0:
        if (c == '\033') {
            an_state = 1;
        } else {
            vga_put_raw(c);
        }
        break;
    case 1:
        if (c == '[') {
            an_state = 2;
            an_nparam = 0;
            an_cur = 0;
            an_have = false;
        } else {
            an_state = 0;
        }
        break;
    case 2:
        if (isdigit((unsigned char)c)) {
            an_cur = an_cur * 10 + (c - '0');
            an_have = true;
        } else if (c == ';') {
            if (an_nparam < 8) an_params[an_nparam++] = an_have ? an_cur : 0;
            an_cur = 0;
            an_have = false;
        } else {
            if (an_have || an_nparam > 0) {
                if (an_nparam < 8) an_params[an_nparam++] = an_have ? an_cur : 0;
            }
            if (c == 'm') {
                sgr_apply();
            } else if (c == 'J') {
                int mode = an_nparam ? an_params[0] : 0;
                if (mode == 2 || mode == 3) {
                    for (int r = 0; r < VGA_HEIGHT; r++) vga_clear_row(r, vga_attr);
                    vga_row = vga_col = 0;
                } else if (mode == 0) {
                    for (int x = vga_col; x < VGA_WIDTH; x++) VGA_MEM[vga_row * VGA_WIDTH + x] = vga_cell(' ', vga_attr);
                    for (int r = vga_row + 1; r < VGA_HEIGHT; r++) vga_clear_row(r, vga_attr);
                }
            } else if (c == 'K') {
                for (int x = vga_col; x < VGA_WIDTH; x++) VGA_MEM[vga_row * VGA_WIDTH + x] = vga_cell(' ', vga_attr);
            } else if (c == 'H') {
                int row = an_nparam >= 1 && an_params[0] > 0 ? an_params[0] - 1 : 0;
                int col = an_nparam >= 2 && an_params[1] > 0 ? an_params[1] - 1 : 0;
                if (row < VGA_HEIGHT) vga_row = row;
                if (col < VGA_WIDTH) vga_col = col;
            }
            an_state = 0;
        }
        break;
    }
}

static void vga_update_cursor(void) {
    uint16_t pos = (uint16_t)(vga_row * VGA_WIDTH + vga_col);
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t)((pos >> 8) & 0xFF));
}

void console_init(void) {
    vga_row = vga_col = 0;
    an_state = 0;
    an_nparam = an_cur = 0;
    an_have = false;
    for (int r = 0; r < VGA_HEIGHT; r++) vga_clear_row(r, 0x07);
    vga_update_cursor();
}

void console_clear(void) {
    for (int r = 0; r < VGA_HEIGHT; r++) vga_clear_row(r, 0x07);
    vga_row = vga_col = 0;
    vga_attr = 0x07;
    console_puts("\033[2J\033[H");
    vga_update_cursor();
}

void console_set_color(bool enabled) {
    color_enabled = enabled;
    if (!enabled) vga_attr = 0x07;
}

void console_putc(char c) {
    if (c == '\r') return;   /* CRLF input is normalised to our own newlines */
    serial_putc(c);
    ansi_byte(c);
    vga_update_cursor();
}

void console_write(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) console_putc(s[i]);
}

void console_puts(const char *s) {
    console_write(s, strlen(s));
}
