/* Spiral OS arm64 - PL011 UART console.
 *
 * QEMU's virt machine wires the first PL011 to the serial backend.  Transmit
 * is polled; receive is interrupt driven so the shell can sleep in WFI instead
 * of spinning on the receive FIFO.  The ISR only moves bytes into a ring
 * buffer, it never prints.
 */
#include "arm64.h"

#define UART_DR   0x000
#define UART_FR   0x018
#define UART_IBRD 0x024
#define UART_FBRD 0x028
#define UART_LCRH 0x02C
#define UART_CR   0x030
#define UART_IMSC 0x038
#define UART_IFLS 0x034
#define UART_ICR  0x044

#define FR_TXFF (1u << 5)
#define FR_RXFE (1u << 4)

#define RX_RING 256

static volatile uint8_t *uart_base;
static bool     uart_up;
static uint8_t  rx_ring[RX_RING];
static volatile unsigned rx_head;
static volatile unsigned rx_tail;

static inline uint32_t uart_rd(uint32_t off) {
    return *(volatile uint32_t *)(uart_base + off);
}

static inline void uart_wr(uint32_t off, uint32_t value) {
    *(volatile uint32_t *)(uart_base + off) = value;
}

void uart_init(uint64_t base) {
    if (!base) base = ARM64_DEFAULT_UART;
    uart_base = (volatile uint8_t *)base;
    rx_head = rx_tail = 0;
    uart_up = false;

    uart_wr(UART_CR, 0);
    uart_wr(UART_ICR, 0x7FF);
    /* 115200 8N1 from a 24 MHz reference; QEMU ignores the divisor, real
     * boards with a different UARTCLK need it changed here. */
    uart_wr(UART_IBRD, 13);
    uart_wr(UART_FBRD, 1);
    uart_wr(UART_LCRH, 0x70);   /* 8 bits, FIFOs enabled, no parity */
    uart_wr(UART_IFLS, 0x00);   /* RX trigger at 1/8 full: 2 bytes */
    uart_wr(UART_IMSC, 0x10);   /* RX interrupt only */
    uart_wr(UART_CR, 0x301);    /* UARTEN | TXE | RXE */
    uart_up = true;
}

bool uart_ready(void) {
    return uart_up;
}

void uart_putc(char c) {
    if (!uart_up) return;
    if (c == '\n') {
        while (uart_rd(UART_FR) & FR_TXFF) arm64_relax();
        *(volatile uint32_t *)(uart_base + UART_DR) = '\r';
    }
    while (uart_rd(UART_FR) & FR_TXFF) arm64_relax();
    *(volatile uint32_t *)(uart_base + UART_DR) = (uint8_t)c;
}

void uart_write(const char *s, size_t n) {
    while (n--) uart_putc(*s++);
}

void uart_puts(const char *s) {
    while (*s) uart_putc(*s++);
}

/* Move any bytes already in the hardware FIFO into the ring.  The receive
 * interrupt only fires at its trigger level, so a one- or two-byte command
 * could otherwise wait forever; the timer interrupt calls this on every tick
 * as well.  The RX and timer ISRs are the normal callers; uart_getc() only
 * drains directly when interrupts are disabled, so there is never a second
 * producer running concurrently. */
static void uart_fifo_drain(void) {
    if (!uart_up) return;
    while (!(uart_rd(UART_FR) & FR_RXFE)) {
        uint8_t c = (uint8_t)uart_rd(UART_DR);
        unsigned next = (rx_head + 1) % RX_RING;
        if (next != rx_tail) {
            rx_ring[rx_head] = c;
            rx_head = next;
        }
    }
}

int uart_getc(void) {
    /* With interrupts on, the RX and timer ISRs own the hardware FIFO; the
     * shell must not drain it concurrently.  The polled fallback is only for
     * a boot without a usable GIC, when no ISR can run. */
    if (rx_head == rx_tail && !irq_enabled()) uart_fifo_drain();
    if (rx_head == rx_tail) return -1;
    unsigned tail = rx_tail;
    int c = rx_ring[tail];
    rx_tail = (tail + 1) % RX_RING;
    return c;
}

int uart_getc_blocking(void) {
    for (;;) {
        int c = uart_getc();
        if (c >= 0) return c;
        /* The 100 Hz timer also wakes this wait and drains the FIFO, so a
         * byte below the RX interrupt trigger level is not stuck there. */
        if (irq_enabled()) arm64_wfi();
        else arm64_relax();
    }
}

void uart_rx_isr(void) {
    uart_fifo_drain();
}
