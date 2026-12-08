/* Spiral OS - arm64 bring-up platform definitions.
 *
 * This header is shared by the aarch64 kernel only.  The full x86_64 kernel
 * keeps its own kernel.h; nothing here is compiled for x86.
 */
#ifndef SPIRAL_ARM64_H
#define SPIRAL_ARM64_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "version.h"

#define ARM64_PAGE_SIZE  4096ULL
#define ARM64_PAGE_MASK  (ARM64_PAGE_SIZE - 1)


#define ARM64_ALIGN_UP(n, a)   (((n) + ((a) - 1)) & ~((uint64_t)(a) - 1))
#define ARM64_ALIGN_DOWN(n, a) ((n) & ~((uint64_t)(a) - 1))
#define ARM64_ARRAY_LEN(a)     (sizeof(a) / sizeof((a)[0]))

/* QEMU virt defaults, used only when the device tree is missing a node. */
#define ARM64_DEFAULT_UART 0x09000000ULL
#define ARM64_DEFAULT_GICD 0x08000000ULL
#define ARM64_DEFAULT_GICC 0x08010000ULL

/* ------------------------------------------------------------------ sysreg */
#define ARM64_READ_SYSREG(name)                                                \
    ({                                                                         \
        uint64_t __v;                                                          \
        __asm__ volatile("mrs %0, " #name : "=r"(__v));                        \
        __v;                                                                   \
    })

#define ARM64_WRITE_SYSREG(name, value)                                        \
    do {                                                                       \
        __asm__ volatile("msr " #name ", %0" ::"r"((uint64_t)(value))          \
                         : "memory");                                          \
    } while (0)

static inline void arm64_isb(void) { __asm__ volatile("isb" ::: "memory"); }
static inline void arm64_dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void arm64_wfi(void) { __asm__ volatile("wfi" ::: "memory"); }
static inline void arm64_relax(void) { __asm__ volatile("yield" ::: "memory"); }

/* ------------------------------------------------------------------ platform */
typedef struct {
    bool     have_dtb;
    uint32_t dtb_size;
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t uart_base;
    uint64_t gic_dist;
    uint64_t gic_cpu;
    uint64_t timer_hz;
    unsigned cpu_count;
    unsigned address_cells;
    unsigned size_cells;
    const char *model;
    const char *compatible;
    const char *bootargs;
    const char *psci_method;
} platform_t;

extern platform_t g_platform;

void fdt_init(uint64_t dtb);
char *strstr(const char *hay, const char *needle);

/* ------------------------------------------------------------------ console */
void uart_init(uint64_t base);
bool uart_ready(void);
void uart_putc(char c);
void uart_puts(const char *s);
void uart_write(const char *s, size_t n);
int  uart_getc(void);
int  uart_getc_blocking(void);
void uart_rx_isr(void);

void kputc(char c);
void kputs(const char *s);
int  kprintf(const char *fmt, ...);
int  ksnprintf(char *buf, size_t cap, const char *fmt, ...);
int  kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap);
void kpanic(const char *fmt, ...) __attribute__((noreturn));

/* -------------------------------------------------------------------- string */
void  *memset(void *dst, int c, size_t n);
void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
void  *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *dst, const char *src);
char  *strchr(const char *s, int c);

/* ----------------------------------------------------------------------- MMU */
void     mmu_init(void);
bool     mmu_enabled(void);
uint64_t mmu_kernel_end(void);
void     boot_alloc_init(void);
void    *boot_alloc(size_t bytes, size_t align);
void     boot_alloc_stats(uint64_t *used, uint64_t *size);
uint64_t cpu_midr(void);
uint64_t cpu_current_el(void);

/* ----------------------------------------------------------------------- GIC */
bool gic_init(void);
int  gic_version(void);
void gic_handle_irq(void);
bool irq_enabled(void);

/* --------------------------------------------------------------------- timer */
void     timer_init(void);
uint64_t timer_ticks(void);
uint64_t timer_uptime_ms(void);
uint64_t timer_frequency(void);

/* ---------------------------------------------------------------------- PSCI */
void psci_init(void);
bool psci_available(void);
int  psci_call(uint32_t function, uint64_t a1, uint64_t a2, uint64_t a3);
void psci_system_off(void) __attribute__((noreturn));
void psci_system_reset(void) __attribute__((noreturn));

/* ---------------------------------------------------------------- exceptions */
void exception_init(void);
void arm64_exception(uint64_t kind, uint64_t esr, uint64_t elr, uint64_t far,
                     uint64_t *regs);
void arm64_brk_test(void);
unsigned arm64_brk_recoveries(void);

extern char arm64_vectors[];

void arm64_halt(void) __attribute__((noreturn));
void arm64_main(uint64_t dtb) __attribute__((noreturn));

#endif /* SPIRAL_ARM64_H */
