/* Spiral OS arm64 - architecture core.
 *
 * Bring-up scope: a 39-bit identity map with 4 KiB pages around the kernel so
 * text is read-only and executable, rodata is read-only and non-executable,
 * everything else is read-write and non-executable; a GICv2 distributor and
 * CPU interface; the EL1 physical timer; PSCI system off/reset; and the
 * exception vectors installed by vectors.S.
 */
#include "arm64.h"

extern char _text_start[], _text_end[];
extern char _rodata_start[], _rodata_end[];
extern char _kernel_end[];

/* --------------------------------------------------------------- page tables */
#define DESC_VALID     (1ULL << 0)
#define DESC_TABLE     (1ULL << 1)
#define DESC_PAGE      (1ULL << 1)
#define DESC_ATTR(i)   (((uint64_t)(i) & 0x7) << 2)
#define DESC_AP_RO     (1ULL << 7)
#define DESC_SH_INNER  (3ULL << 8)
#define DESC_AF        (1ULL << 10)
#define DESC_PXN       (1ULL << 53)
#define DESC_UXN       (1ULL << 54)

#define ATTR_NORMAL 0
#define ATTR_DEVICE 1

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2[512] __attribute__((aligned(4096)));
static uint64_t l3[512] __attribute__((aligned(4096)));

static uint64_t block_desc(uint64_t addr, unsigned attr) {
    return addr | DESC_VALID | DESC_ATTR(attr) | DESC_AF | DESC_SH_INNER |
           DESC_PXN | DESC_UXN;
}

static uint64_t page_desc(uint64_t addr, bool read_only, bool executable) {
    uint64_t d = addr | DESC_VALID | DESC_PAGE | DESC_ATTR(ATTR_NORMAL) |
                 DESC_AF | DESC_SH_INNER | DESC_UXN;
    if (!executable) d |= DESC_PXN;
    if (read_only) d |= DESC_AP_RO;
    return d;
}

void mmu_init(void) {
    memset(l1, 0, sizeof l1);
    memset(l2, 0, sizeof l2);
    memset(l3, 0, sizeof l3);

    /* 0..1 GiB: devices (GIC, PL011, virtio-mmio, RTC). */
    l1[0] = block_desc(0x00000000ULL, ATTR_DEVICE);
    /* 1..2 GiB: RAM, with the kernel's 2 MiB block split into 4 KiB pages. */
    l1[1] = (uint64_t)l2 | DESC_VALID | DESC_TABLE;
    l2[0] = (uint64_t)l3 | DESC_VALID | DESC_TABLE;
    for (unsigned i = 1; i < 512; i++)
        l2[i] = block_desc(0x40000000ULL + (uint64_t)i * 0x200000ULL, ATTR_NORMAL);

    for (unsigned i = 0; i < 512; i++) {
        uint64_t addr = 0x40000000ULL + (uint64_t)i * ARM64_PAGE_SIZE;
        bool text = addr + ARM64_PAGE_SIZE > (uint64_t)_text_start &&
                    addr < (uint64_t)_text_end;
        bool rodata = addr + ARM64_PAGE_SIZE > (uint64_t)_rodata_start &&
                      addr < (uint64_t)_rodata_end;
        if (text) l3[i] = page_desc(addr, true, true);
        else if (rodata) l3[i] = page_desc(addr, true, false);
        else l3[i] = page_desc(addr, false, false);
    }

    /* 2..3 GiB: more RAM if the machine has it.  3..4 GiB: high devices. */
    l1[2] = block_desc(0x80000000ULL, ATTR_NORMAL);
    l1[3] = block_desc(0xC0000000ULL, ATTR_DEVICE);

    ARM64_WRITE_SYSREG(mair_el1, 0x00FF);            /* normal WB, device nGnRnE */
    ARM64_WRITE_SYSREG(tcr_el1, 0x100803519ULL);     /* T0SZ=25, 39-bit VA */
    ARM64_WRITE_SYSREG(ttbr0_el1, (uint64_t)l1);
    ARM64_WRITE_SYSREG(ttbr1_el1, 0);

    arm64_dsb();
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    arm64_dsb();
    arm64_isb();

    /* RES1 bits, plus I-cache, D-cache and the MMU itself. */
    ARM64_WRITE_SYSREG(sctlr_el1, 0x30D01805ULL);
    arm64_isb();
}

bool mmu_enabled(void) {
    return (ARM64_READ_SYSREG(sctlr_el1) & 1) != 0;
}

uint64_t mmu_kernel_end(void) {
    return (uint64_t)_kernel_end;
}

/* ------------------------------------------------------------- boot allocator */
static uint64_t alloc_next;
static uint64_t alloc_end;

void boot_alloc_init(void) {
    uint64_t start = ARM64_ALIGN_UP((uint64_t)_kernel_end, ARM64_PAGE_SIZE);
    uint64_t end = g_platform.ram_base + g_platform.ram_size;

    if (!g_platform.ram_size) {
        g_platform.ram_base = 0x40000000ULL;
        g_platform.ram_size = 128ULL * 1024 * 1024;
        end = g_platform.ram_base + g_platform.ram_size;
    }
    if (end > start + 1024 * 1024) end -= 1024 * 1024;   /* keep 1 MiB clear */
    else end = start;

    alloc_next = start;
    alloc_end = end;
}

void *boot_alloc(size_t bytes, size_t align) {
    if (!bytes) return NULL;
    if (align < 16) align = 16;
    if (align & (align - 1)) return NULL;

    uint64_t p = ARM64_ALIGN_UP(alloc_next, align);
    if (p < alloc_next || p + bytes < p || p + bytes > alloc_end) return NULL;

    alloc_next = p + bytes;
    memset((void *)p, 0, bytes);
    return (void *)p;
}

void boot_alloc_stats(uint64_t *used, uint64_t *size) {
    if (used) *used = alloc_next - ARM64_ALIGN_UP((uint64_t)_kernel_end, ARM64_PAGE_SIZE);
    if (size) *size = alloc_end - ARM64_ALIGN_UP((uint64_t)_kernel_end, ARM64_PAGE_SIZE);
}

uint64_t cpu_midr(void) {
    return ARM64_READ_SYSREG(midr_el1);
}

uint64_t cpu_current_el(void) {
    return (ARM64_READ_SYSREG(CurrentEL) >> 2) & 0x3;
}

/* ------------------------------------------------------------------------ GIC */
#define GICD_CTLR       0x0000
#define GICD_ISENABLER  0x0100
#define GICD_IPRIORITYR 0x0400
#define GICD_ITARGETSR  0x0800
#define GICD_ICFGR      0x0C00
#define GICD_PIDR2      0x0FE8
#define GICC_CTLR       0x0000
#define GICC_PMR        0x0004
#define GICC_IAR        0x000C
#define GICC_EOIR       0x0010

#define TIMER_IRQ 30
#define UART_IRQ  33

static int gic_ver;

static void timer_tick(void);

static inline uint32_t mmio_rd(uint64_t base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void mmio_wr(uint64_t base, uint32_t off, uint32_t value) {
    *(volatile uint32_t *)(base + off) = value;
}

static void gic_set_byte(uint64_t base, uint32_t off, unsigned irq, uint8_t value) {
    uint32_t reg = off + (irq & ~3u);
    unsigned shift = (irq & 3u) * 8;
    uint32_t v = mmio_rd(base, reg);
    v = (v & ~(0xFFu << shift)) | ((uint32_t)value << shift);
    mmio_wr(base, reg, v);
}

static void gic_config(uint64_t dist, unsigned irq, bool edge) {
    uint32_t reg = GICD_ICFGR + 4 * (irq / 16);
    uint32_t bit = 1u << (2 * (irq % 16) + 1);
    uint32_t v = mmio_rd(dist, reg);
    if (edge) v |= bit;
    else v &= ~bit;
    mmio_wr(dist, reg, v);
}

static void gic_enable(uint64_t dist, unsigned irq) {
    mmio_wr(dist, GICD_ISENABLER + 4 * (irq / 32), 1u << (irq % 32));
}

bool gic_init(void) {
    uint64_t dist = g_platform.gic_dist;
    uint64_t cpu = g_platform.gic_cpu;
    if (!dist) dist = ARM64_DEFAULT_GICD;
    if (!cpu) cpu = ARM64_DEFAULT_GICC;

    gic_ver = (int)((mmio_rd(dist, GICD_PIDR2) >> 4) & 0xF);
    if (gic_ver != 2) return false;

    mmio_wr(dist, GICD_CTLR, 0);

    for (unsigned irq = 0; irq < 64; irq++) {
        gic_set_byte(dist, GICD_IPRIORITYR, irq, 0xA0);
        if (irq >= 32) gic_set_byte(dist, GICD_ITARGETSR, irq, 0x01);
    }
    /* The generic timer PPI is level-sensitive; edge configuration delivers
     * exactly one tick and then goes quiet. */
    gic_config(dist, TIMER_IRQ, false);
    gic_config(dist, UART_IRQ, false);
    gic_enable(dist, TIMER_IRQ);
    gic_enable(dist, UART_IRQ);

    mmio_wr(cpu, GICC_PMR, 0xF0);
    mmio_wr(cpu, GICC_CTLR, 1);
    mmio_wr(dist, GICD_CTLR, 1);
    return true;
}

int gic_version(void) {
    return gic_ver;
}

void gic_handle_irq(void) {
    uint64_t cpu = g_platform.gic_cpu ? g_platform.gic_cpu : ARM64_DEFAULT_GICC;
    uint32_t iar = mmio_rd(cpu, GICC_IAR);
    unsigned id = iar & 0x3FF;

    if (id >= 1020) return;   /* spurious */

    if (id == TIMER_IRQ) timer_tick();
    else if (id == UART_IRQ) uart_rx_isr();

    mmio_wr(cpu, GICC_EOIR, iar);
}

bool irq_enabled(void) {
    return (ARM64_READ_SYSREG(daif) & (1ULL << 7)) == 0;
}

/* ---------------------------------------------------------------------- timer */
static volatile uint64_t timer_tick_count;
static uint64_t timer_boot_count;
static uint64_t timer_hz;
static uint64_t timer_interval;

static void timer_tick(void) {
    timer_tick_count++;
    ARM64_WRITE_SYSREG(cntp_tval_el0, timer_interval);
    /* A byte below the PL011 RX trigger level would not raise an interrupt;
     * the 100 Hz tick gives the shell a bounded wakeup and drains it. */
    uart_rx_isr();
}

void timer_init(void) {
    timer_hz = ARM64_READ_SYSREG(cntfrq_el0);
    if (!timer_hz || timer_hz > 1000000000ULL) timer_hz = 62500000ULL;
    timer_interval = timer_hz / 100;
    if (!timer_interval) timer_interval = 1;
    g_platform.timer_hz = timer_hz;

    ARM64_WRITE_SYSREG(cntp_ctl_el0, 0);
    ARM64_WRITE_SYSREG(cntp_tval_el0, timer_interval);
    timer_boot_count = ARM64_READ_SYSREG(cntpct_el0);
    ARM64_WRITE_SYSREG(cntp_ctl_el0, 1);
    arm64_isb();
}

uint64_t timer_ticks(void) {
    return timer_tick_count;
}

uint64_t timer_frequency(void) {
    return timer_hz;
}

uint64_t timer_uptime_ms(void) {
    uint64_t now = ARM64_READ_SYSREG(cntpct_el0);
    uint64_t delta = now - timer_boot_count;
    if (!timer_hz) return 0;
    return (delta / timer_hz) * 1000 + ((delta % timer_hz) * 1000) / timer_hz;
}

/* ----------------------------------------------------------------------- PSCI */
static bool psci_use_smc;

void psci_init(void) {
    psci_use_smc = g_platform.psci_method && !strcmp(g_platform.psci_method, "smc");
}

bool psci_available(void) {
    return g_platform.psci_method &&
           (!strcmp(g_platform.psci_method, "hvc") ||
            !strcmp(g_platform.psci_method, "smc"));
}

int psci_call(uint32_t function, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;

    if (psci_use_smc)
        __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    else
        __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");

    return (int)x0;
}

void psci_system_off(void) {
    if (psci_available())
        psci_call(0x84000008, 0, 0, 0);   /* SYSTEM_OFF */
    kprintf("poweroff: PSCI is unavailable; halting.\n");
    arm64_halt();
}

void psci_system_reset(void) {
    if (psci_available())
        psci_call(0x84000009, 0, 0, 0);   /* SYSTEM_RESET */
    kprintf("reboot: PSCI is unavailable; halting.\n");
    arm64_halt();
}

/* ----------------------------------------------------------------- exceptions */
static volatile unsigned brk_recoveries;

unsigned arm64_brk_recoveries(void) {
    return brk_recoveries;
}

void arm64_brk_test(void) {
    __asm__ volatile("brk #0x5350" ::: "memory");
}

void exception_init(void) {
    ARM64_WRITE_SYSREG(vbar_el1, (uint64_t)arm64_vectors);
    arm64_isb();
}

void arm64_exception(uint64_t kind, uint64_t esr, uint64_t elr, uint64_t far,
                     uint64_t *regs) {
    if (kind == 1) {
        gic_handle_irq();
        return;
    }

    uint32_t ec = (uint32_t)((esr >> 26) & 0x3F);

    /* A BRK is recoverable: report it, skip the instruction and resume.  This
     * is what the self-test uses to prove the vector table and the ELR write
     * actually work, rather than only that a table was installed. */
    if (kind == 0 && ec == 0x3C) {
        brk_recoveries++;
        kprintf("\033[32m[ ok ]\033[0m exceptions: brk #0x%lx at 0x%lx, resumed\n",
                (unsigned long)(esr & 0xFFFF), (unsigned long)elr);
        ARM64_WRITE_SYSREG(elr_el1, elr + 4);
        return;
    }

    static const char *const names[] = { "synchronous", "IRQ", "FIQ", "SError" };
    kprintf("\n\033[1;31m[FATAL]\033[0m %s exception at EL%lu\n",
            kind < 4 ? names[kind] : "unknown", (unsigned long)cpu_current_el());
    kprintf("  ESR_EL1 0x%lx (EC 0x%lx), ELR_EL1 0x%lx, FAR_EL1 0x%lx\n",
            (unsigned long)esr, (unsigned long)ec, (unsigned long)elr,
            (unsigned long)far);
    for (int i = 0; i < 31; i++) {
        kprintf("  x%-2d 0x%016lx%s", i, (unsigned long)regs[i],
                (i % 3 == 2) ? "\n" : "  ");
    }
    kprintf("\n");
    arm64_halt();
}

void arm64_halt(void) {
    for (;;) {
        __asm__ volatile("msr daifset, #0xf" ::: "memory");
        arm64_wfi();
    }
}
