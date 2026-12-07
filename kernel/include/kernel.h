/* Spiral kernel - core definitions */
#ifndef SPIRAL_KERNEL_H
#define SPIRAL_KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>

typedef long ssize_t;
typedef long off_t;

#define SPIRAL_NAME    "Spiral OS"
#define SPIRAL_SYSNAME "Spiral"
#define SPIRAL_VERSION "1.1.4"
#define SPIRAL_ARCH    "x86_64"

#define PAGE_SIZE 4096ULL
#define KB(x) ((uint64_t)(x) * 1024ULL)
#define MB(x) ((uint64_t)(x) * 1024ULL * 1024ULL)

#define UNUSED(x) ((void)(x))
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define ALIGN_UP(n, a) (((n) + (a) - 1) & ~((uint64_t)(a) - 1))
#define ALIGN_DOWN(n, a) ((n) & ~((uint64_t)(a) - 1))

#define ENOSYS   38
#define ENOENT    2
#define EINVAL   22
#define ENOMEM   12
#define ENOSPC   28
#define EBUSY    16
#define EFAULT   14
#define EBADF     9
#define EIO       5
#define ENOTDIR  20
#define EISDIR   21
#define EEXIST   17
#define EACCES   13
#define ENOTTY   25
#define ERANGE   34
#define EPIPE    32
#define ECHILD   10
#define ESPIPE   29
#define EDEADLK  35
#define EMFILE   24
#define ENAMETOOLONG 36
#define EAGAIN    11
#define EOPNOTSUPP 95
#define ENETUNREACH 101
#define ENOTCONN 107
#define ECONNREFUSED 111
#define ENOEXEC_UNKNOWN 1000

/* ---------------------------------------------------------------- string */
void  *memset(void *dst, int c, size_t n);
void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
int    strcasecmp(const char *a, const char *b);
int    strncasecmp(const char *a, const char *b, size_t n);
char  *strcpy(char *dst, const char *src);
char  *strncpy(char *dst, const char *src, size_t n);
char  *strcat(char *dst, const char *src);
char  *strncat(char *dst, const char *src, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *hay, const char *needle);
char  *strdup(const char *s);
char  *strndup(const char *s, size_t n);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
int    isdigit(int c);
int    isalpha(int c);
int    isalnum(int c);
int    isspace(int c);
int    toupper(int c);
int    tolower(int c);

int  kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap);
int  ksnprintf(char *buf, size_t cap, const char *fmt, ...);
int  kprintf(const char *fmt, ...);
void kpanic(const char *fmt, ...) __attribute__((noreturn));

/* ------------------------------------------------------- stack canaries */
/* The compiler reads this symbol directly (see stackprotect.c); the accessor
 * exists so the self-test can prove a non-zero guard was installed. */
extern uintptr_t __stack_chk_guard;
void      stackprotect_init(void);
bool      stackprotect_ready(void);
uintptr_t stackprotect_guard(void);

/* --------------------------------------------------------------- console */
void console_init(void);
void console_putc(char c);
void console_write(const char *s, size_t n);
void console_puts(const char *s);
void console_clear(void);
void console_set_color(bool enabled);
void serial_init(void);
void serial_putc(char c);
bool serial_rx_ready(void);
int  serial_getc(void);
void serial2_init(void);
void serial2_puts(const char *s);
bool serial2_present(void);
bool serial2_rx_ready(void);
int  serial2_getc(void);

/* ------------------------------------------------------------------- cpu */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" ::"a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t r;
    __asm__ volatile("inb %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" ::"a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port) {
    uint16_t r;
    __asm__ volatile("inw %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" ::"a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
    uint32_t r;
    __asm__ volatile("inl %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void io_wait(void) { outb(0x80, 0); }
static inline void cpu_cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void cpu_sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline void cpu_hlt(void) { __asm__ volatile("hlt" ::: "memory"); }
static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }
static inline uint64_t cpu_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t cpu_flags(void) {
    uint64_t f;
    __asm__ volatile("pushfq; popq %0" : "=r"(f));
    return f;
}
static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr(uint32_t msr, uint64_t val) {
    __asm__ volatile("wrmsr" ::"c"(msr), "a"((uint32_t)val), "d"((uint32_t)(val >> 32)));
}

/* ------------------------------------------------------------- interrupts */
typedef struct {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, err;
    uint64_t rip, cs, rflags, rsp, ss;
} regs_t;

void arch_init(void);
void arch_halt_forever(void) __attribute__((noreturn));
void gdt_init(void);
void idt_init(void);
void arch_load_idt(void);
void pic_init(void);
void pic_eoi(int irq);
void pic_set_mask(int irq, bool masked);
void pit_init(uint32_t hz);
uint64_t arch_ticks_ms(void);
uint64_t arch_ticks_hz(void);
void arch_sleep_ms(uint64_t ms);
void arch_set_kernel_stack(uint64_t top);
void arch_reboot(void);
void arch_poweroff(void) __attribute__((noreturn));
void arch_enter_user(uint64_t entry, uint64_t user_rsp, uint64_t kernel_rsp) __attribute__((noreturn));
void arch_resume(regs_t *tf) __attribute__((noreturn));
void arch_fpu_save(void *area);
void arch_fpu_restore(const void *area);
uint64_t arch_read_cr3(void);
void     arch_write_cr3(uint64_t value);
uint64_t arch_user_stack_top(void);
const char *cpu_brand(void);
bool arch_smep_enabled(void);
/* The logical APIC id of the CPU this code runs on (CPUID leaf 1). */
uint32_t arch_lapic_id(void);
/* Enabled processors the firmware reported in the MADT, 0 when unknown. */
int arch_cpu_count(void);
uint64_t arch_random_u64(void);
void arch_random_bytes(void *dst, size_t n);
const char *arch_random_source(void);

/* Weak hooks implemented by later subsystems. */
long syscall_exec(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                  uint64_t a3, uint64_t a4, uint64_t a5);
void proc_user_fault(regs_t *r);
void proc_user_kill(regs_t *r);
void input_poll_serial(void);

/* --------------------------------------------------------------- memory */
void  mm_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void *krealloc(void *ptr, size_t size);
void  kfree(void *ptr);
void  heap_stats(uint64_t *used, uint64_t *peak, uint64_t *free_bytes);
int   heap_selfcheck(void);

void *page_alloc(void);          /* zeroed 4 KiB frame, NULL on exhaustion */
void  page_free(void *page);
void  page_stats(uint64_t *used, uint64_t *total);

/* ---------------------------------------------------------------- input */
typedef enum {
    IN_NONE = 0,
    IN_CHAR,
    IN_ENTER,
    IN_BACKSPACE,
    IN_TAB,
    IN_UP,
    IN_DOWN,
    IN_LEFT,
    IN_RIGHT,
    IN_HOME,
    IN_END,
    IN_DELETE,
    IN_CTRL_A,
    IN_CTRL_C,
    IN_CTRL_D,
    IN_CTRL_E,
    IN_CTRL_F,
    IN_CTRL_K,
    IN_CTRL_L,
    IN_CTRL_R,
    IN_CTRL_S,
    IN_CTRL_T,
    IN_CTRL_U,
    IN_CTRL_W,
    IN_EOF,
    IN_ESC,
    IN_F1,
    IN_F2,
    IN_F3,
    IN_F4,
    IN_F5,
    IN_F6,
    IN_F7,
    IN_F8,
    IN_F9,
    IN_F12,
} in_event_type;

typedef struct {
    int type;
    char ch;
} in_event;

/* Pointer events: one entry per mouse packet, touch report or gesture. */
typedef struct {
    int16_t  x, y;        /* absolute position, already clamped to the screen */
    int16_t  dx, dy;      /* movement carried by this event */
    uint8_t  buttons;     /* bit 0 left, bit 1 right, bit 2 middle */
    uint8_t  changed;     /* buttons whose state changed */
    int8_t   wheel;       /* scroll clicks (+ = away from the user) */
    uint8_t  touch : 1;   /* came from the absolute digitizer */
    uint8_t  tap : 1;     /* a complete tap was recognised */
    uint8_t  longpress : 1;
} in_pointer;

#define POINTER_LEFT   0x01
#define POINTER_RIGHT  0x02
#define POINTER_MIDDLE 0x04

void input_init(void);
bool input_ready(void);               /* the 8042 answered during the last init */
void input_shutdown(void);            /* quiesce for a soft reboot of the section */
void input_poll_touch(void);
void input_push_event(int type, char ch);
bool input_caps_lock(void);
void input_toggle_caps(void);
bool input_num_lock(void);
void input_toggle_num(void);
bool input_poll_event(in_event *ev);
in_event input_get(void);
void keyboard_irq(void);
void mouse_irq(void);
void input_ps2_poll(void);
bool input_ctrl_c_pending(void);
void input_clear_ctrl_c(void);

/* pointer (mouse, touchscreen, tablet) */
void input_pointer_report(int dx, int dy, uint8_t buttons);
bool input_poll_pointer(in_pointer *out);
void input_pointer_state(in_pointer *out);
void input_pointer_center(void);
void input_touch_reset(void);
bool input_touch_enabled(void);
void input_set_touch_enabled(bool on);
const char *input_pointer_source(void);
uint64_t input_kbd_irqs(void);
uint64_t input_mouse_irqs(void);
uint64_t input_touch_events(void);

#endif /* SPIRAL_KERNEL_H */
