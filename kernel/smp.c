/* Spiral - AP startup, per-CPU state and inter-processor interrupts */
#include "smp.h"
#include "acpi.h"
#include "paging.h"
#include "spinlock.h"

extern void arch_load_gdt(void *gdtr);
extern uint8_t smp_tramp_start[], smp_tramp_end[];
extern uint8_t smp_pm32[], smp_lm64[];
extern uint8_t smp_patch_pm32[], smp_patch_lm64[];

/* Local APIC registers (xAPIC MMIO). */
#define APIC_ID        0x020
#define APIC_TPR       0x080
#define APIC_EOI       0x0B0
#define APIC_SVR       0x0F0
#define APIC_ICR_LOW   0x300
#define APIC_ICR_HIGH  0x310

#define PTE_ADDR_MASK  0x000FFFFFFFFFF000ULL

typedef struct {
    uint64_t cr3;        /* 0x00: kernel PML4 the AP must load       */
    uint64_t stack;      /* 0x08: top of this AP's kernel stack      */
    uint64_t index;      /* 0x10: CPU index passed in edi            */
    uint64_t entry;      /* 0x18: C entry, called through ebx/rax    */
} tramp_data_t;

/* kernel/isr.S reads these fields at fixed low-memory offsets. */
_Static_assert(__builtin_offsetof(tramp_data_t, cr3)   == 0x00, "tramp cr3");
_Static_assert(__builtin_offsetof(tramp_data_t, stack) == 0x08, "tramp stack");
_Static_assert(__builtin_offsetof(tramp_data_t, index) == 0x10, "tramp index");
_Static_assert(__builtin_offsetof(tramp_data_t, entry) == 0x18, "tramp entry");


static smp_cpu_t cpus[SMP_MAX_CPUS];
static int ncpu;

/* ---------------------------------------------------------------- work queue */

#define SMP_WORK_MAX 64
typedef struct { smp_work_fn fn; void *arg; } work_item_t;
static work_item_t work_q[SMP_WORK_MAX];
static volatile uint32_t work_head, work_tail;
static spinlock_t work_lock;
static volatile uint64_t work_done;
static volatile uint32_t work_cpu_mask;

static bool work_pop(smp_work_fn *fn, void **arg) {
    bool got = false;
    spin_lock(&work_lock);
    if (work_head != work_tail) {
        work_item_t it = work_q[work_head % SMP_WORK_MAX];
        work_head++;
        *fn = it.fn;
        *arg = it.arg;
        got = true;
    }
    spin_unlock(&work_lock);
    return got;
}

bool smp_queue_work(smp_work_fn fn, void *arg) {
    if (!fn) return false;
    /* With no AP online there is no consumer; say so instead of silently
     * accepting work that would never run. */
    if (ncpu <= 1) return false;
    bool ok = false;
    spin_lock(&work_lock);
    if ((uint32_t)(work_tail - work_head) < SMP_WORK_MAX) {
        work_q[work_tail % SMP_WORK_MAX].fn = fn;
        work_q[work_tail % SMP_WORK_MAX].arg = arg;
        work_tail++;
        ok = true;
    }
    spin_unlock(&work_lock);
    if (ok) {
        for (int i = 1; i < ncpu; i++)
            if (__atomic_load_n(&cpus[i].online, __ATOMIC_ACQUIRE))
                smp_send_ipi(i);
    }
    return ok;
}

uint64_t smp_work_done(void) {
    return __atomic_load_n(&work_done, __ATOMIC_ACQUIRE);
}
uint32_t smp_work_cpu_mask(void) {
    return __atomic_load_n(&work_cpu_mask, __ATOMIC_ACQUIRE);
}
static volatile uint32_t *lapic;

static uint32_t lapic_read(uint32_t reg) {
    return lapic ? lapic[reg / 4] : 0;
}

static void lapic_write(uint32_t reg, uint32_t value) {
    if (lapic) lapic[reg / 4] = value;
}

static bool lapic_map(uint64_t phys) {
    /* The device window is the kernel's supported way to reach an MMIO page:
     * it splits and protects the mapping and flushes the TLB. */
    void *p = paging_map(phys, PAGE_SIZE);
    if (!p) return false;
    lapic = (volatile uint32_t *)(uintptr_t)p;
    return true;
}

static void lapic_enable(void) {
    uint64_t base = rdmsr(0x1B);            /* IA32_APIC_BASE */
    if (!(base & (1ULL << 11)))
        wrmsr(0x1B, base | (1ULL << 11));
    /* Spurious-vector register: enable the unit and give it a vector. */
    lapic_write(APIC_SVR, 0x1FF);
    lapic_write(APIC_TPR, 0);
}

static void lapic_wait_idle(void) {
    for (int i = 0; i < 100000; i++) {
        if (!(lapic_read(APIC_ICR_LOW) & (1u << 12))) return;
        cpu_relax();
    }
}

static void lapic_send_init(uint32_t apic_id) {
    lapic_wait_idle();
    lapic_write(APIC_ICR_HIGH, apic_id << 24);
    lapic_write(APIC_ICR_LOW, 0x0000C500);  /* INIT, level assert */
    lapic_wait_idle();
    lapic_write(APIC_ICR_LOW, 0x00008500);  /* INIT, level de-assert */
    lapic_wait_idle();
}

static void lapic_send_sipi(uint32_t apic_id, uint8_t vector) {
    lapic_wait_idle();
    lapic_write(APIC_ICR_HIGH, apic_id << 24);
    lapic_write(APIC_ICR_LOW, 0x00004600 | vector);  /* SIPI */
    lapic_wait_idle();
}

bool smp_send_ipi(int cpu) {
    if (cpu < 0 || cpu >= ncpu || !cpus[cpu].online || !lapic) return false;
    lapic_wait_idle();
    lapic_write(APIC_ICR_HIGH, cpus[cpu].apic_id << 24);
    lapic_write(APIC_ICR_LOW, SMP_IPI_VECTOR);
    return true;
}

int smp_cpu_count(void) { return ncpu; }
uint32_t smp_apic_id(void) {
    return lapic ? (lapic_read(APIC_ID) >> 24) : arch_lapic_id();
}

int smp_cpu_index(void) {
    uint32_t id = lapic ? (lapic_read(APIC_ID) >> 24) : arch_lapic_id();
    for (int i = 0; i < ncpu; i++)
        if (cpus[i].apic_id == id) return i;
    return 0;
}

/* The IPI handler runs on the CPU that received the interrupt. */
void smp_ipi(void) {
    int i = smp_cpu_index();
    if (i >= 0 && i < SMP_MAX_CPUS) cpus[i].ipis++;
    lapic_write(APIC_EOI, 0);
}

static void tss_set_rsp0(smp_cpu_t *c, uint64_t top) {
    *(uint64_t *)(void *)(c->tss + 4) = top;    /* tss64.rsp0 */
    *(uint16_t *)(void *)(c->tss + 102) = sizeof c->tss; /* iomap past the end */
}

/* Per-CPU GDT: the kernel's flat descriptors plus this CPU's TSS. */
static void build_gdt(smp_cpu_t *c) {
    uint64_t *g = (uint64_t *)(void *)c->gdt;
    uint64_t base = (uint64_t)(uintptr_t)c->tss;
    uint64_t limit = sizeof c->tss - 1;
    uint64_t lo = (limit & 0xFFFF) | ((base & 0xFFFFFFULL) << 16) |
                  (0x89ULL << 40) | (((limit >> 16) & 0xF) << 48) |
                  (((base >> 24) & 0xFFULL) << 56);
    g[0] = 0;
    g[1] = 0x00af9a000000ffffULL;   /* kernel code 0x08 */
    g[2] = 0x00cf92000000ffffULL;   /* kernel data 0x10 */
    g[3] = 0x00cff2000000ffffULL;   /* user data   0x1b */
    g[4] = 0x00affa000000ffffULL;   /* user code   0x23 */
    g[5] = lo;
    g[6] = base >> 32;
    g[7] = 0;
}

/* Called by the trampoline in 64-bit mode with the CPU index in rdi. */
void smp_ap_main(int index) {
    if (index < 0 || index >= SMP_MAX_CPUS)
        for (;;) { cpu_cli(); cpu_hlt(); }
    smp_cpu_t *c = &cpus[index];

    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr = { (uint16_t)(sizeof c->gdt - 1),
                                       (uint64_t)(uintptr_t)c->gdt };
    arch_load_gdt(&gdtr);
    /* CS still selects the trampoline GDT's 64-bit entry (0x18), which in
     * this per-CPU GDT is user data.  Reload CS and the data segments from
     * the new table before taking any interrupt. */
    __asm__ volatile(
        "pushq $0x08\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        ::: "rax", "memory");
    __asm__ volatile("ltr %0" ::"r"((uint16_t)0x28));

    arch_load_idt();
    tss_set_rsp0(c, c->stack_top);
    lapic_enable();

    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);

    for (;;) {
        smp_work_fn fn;
        void *arg;
        cpu_cli();
        bool got = work_pop(&fn, &arg);
        if (got) {
            cpu_sti();
            fn(arg);
            __atomic_fetch_add(&work_done, 1, __ATOMIC_RELAXED);
            __atomic_fetch_or(&work_cpu_mask, 1u << (uint32_t)index,
                              __ATOMIC_RELAXED);
            continue;
        }
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

/* Write the temporary flat GDT the trampoline uses before it reaches C. */
static void build_tramp_gdt(void) {
    uint64_t *g = (uint64_t *)(uintptr_t)SMP_TRAMP_GDT;
    g[0] = 0;
    g[1] = 0x00cf9a000000ffffULL;   /* 32-bit code 0x08 */
    g[2] = 0x00cf92000000ffffULL;   /* 32-bit data 0x10 */
    g[3] = 0x00af9a000000ffffULL;   /* 64-bit code 0x18 */
    g[4] = 0x00cf92000000ffffULL;   /* 64-bit data 0x20 */
    uint8_t *p = (uint8_t *)(uintptr_t)SMP_TRAMP_GDTR;
    *(uint16_t *)(void *)p = 5 * 8 - 1;
    *(uint32_t *)(void *)(p + 2) = SMP_TRAMP_GDT;
}

static void copy_trampoline(void) {
    size_t n = (size_t)(smp_tramp_end - smp_tramp_start);
    memcpy((void *)(uintptr_t)SMP_TRAMPOLINE, smp_tramp_start, n);
    /* The far jumps encode an absolute target; patch them for 0x8000. */
    uint32_t pm = SMP_TRAMPOLINE + (uint32_t)(smp_pm32 - smp_tramp_start);
    uint32_t lm = SMP_TRAMPOLINE + (uint32_t)(smp_lm64 - smp_tramp_start);
    *(uint32_t *)(uintptr_t)(SMP_TRAMPOLINE + (smp_patch_pm32 - smp_tramp_start)) = pm;
    *(uint32_t *)(uintptr_t)(SMP_TRAMPOLINE + (smp_patch_lm64 - smp_tramp_start)) = lm;
}

int smp_boot(void) {
    const acpi_info_t *a = acpi_info();
    int listed = a && a->madt ? a->cpus : 0;

    memset(cpus, 0, sizeof cpus);
    ncpu = 1;
    cpus[0].online = true;
    cpus[0].index = 0;
    cpus[0].apic_id = arch_lapic_id();

    if (listed <= 1) return ncpu;

    if (!lapic_map(a->lapic_base ? a->lapic_base : 0xFEE00000ULL)) {
        kprintf("\033[1;33m[warn]\033[0m smp: cannot map the local APIC, "
                "starting one CPU\n");
        return ncpu;
    }
    lapic_enable();
    /* CPUID leaf 1 EBX can carry the host's id under some hypervisors; the
     * local APIC's own ID register is the value IPIs and the MADT agree on. */
    uint32_t self = lapic_read(APIC_ID) >> 24;
    if (self < 0xFF) cpus[0].apic_id = self;
    build_tramp_gdt();
    copy_trampoline();

    tramp_data_t *td = (tramp_data_t *)(uintptr_t)SMP_TRAMP_DATA;
    if (!paging_allow_exec(SMP_TRAMPOLINE, 0x2000)) {
        kprintf("\033[1;33m[warn]\033[0m smp: cannot make the trampoline "
                "executable, staying on one CPU\n");
        return ncpu;
    }

    for (int i = 1; i < listed && i < SMP_MAX_CPUS; i++) {
        smp_cpu_t *c = &cpus[i];
        c->index = i;
        c->apic_id = a->cpu_apic_id[i];
        c->stack_top = ((uint64_t)(uintptr_t)c->stack + sizeof c->stack) & ~0xFULL;
        build_gdt(c);
        tss_set_rsp0(c, c->stack_top);

        td->cr3 = arch_read_cr3();
        td->stack = c->stack_top;
        td->index = (uint64_t)i;
        td->entry = (uint64_t)(uintptr_t)smp_ap_main;
        __asm__ volatile("mfence" ::: "memory");

        lapic_send_init(c->apic_id);
        arch_sleep_ms(10);
        lapic_send_sipi(c->apic_id, (uint8_t)(SMP_TRAMPOLINE >> 12));
        arch_sleep_ms(2);
        lapic_send_sipi(c->apic_id, (uint8_t)(SMP_TRAMPOLINE >> 12));

        uint64_t start = arch_ticks_ms();
        while (!__atomic_load_n(&c->online, __ATOMIC_ACQUIRE) &&
               arch_ticks_ms() - start < 250)
            cpu_relax();
        if (__atomic_load_n(&c->online, __ATOMIC_ACQUIRE)) ncpu++;
    }
    return ncpu;
}

static volatile int work_test_count;
static void work_test_fn(void *arg) {
    (void)arg;
    __atomic_fetch_add(&work_test_count, 1, __ATOMIC_RELAXED);
}

bool smp_work_selftest(void) {
    if (ncpu <= 1) return false;          /* no AP to execute the jobs */
    __atomic_store_n(&work_test_count, 0, __ATOMIC_RELAXED);
    uint64_t before = smp_work_done();
    for (int i = 0; i < 8; i++)
        if (!smp_queue_work(work_test_fn, NULL)) return false;
    uint64_t start = arch_ticks_ms();
    while (smp_work_done() - before < 8 && arch_ticks_ms() - start < 2000)
        cpu_relax();
    bool all = smp_work_done() - before == 8;
    bool on_ap = (smp_work_cpu_mask() & ~1u) != 0;
    return all && on_ap && __atomic_load_n(&work_test_count, __ATOMIC_RELAXED) == 8;
}

bool smp_selftest(void) {
    const acpi_info_t *a = acpi_info();
    /* A machine that advertises one processor has no APs to start; the boot
     * line says so and the single-CPU paths are what the rest of the suite
     * already covers. */
    if (!a || !a->madt || a->cpus <= 1) return ncpu == 1;
    if (ncpu != a->cpus) return false;
    for (int i = 0; i < ncpu; i++) {
        if (!cpus[i].online) return false;
        if (cpus[i].apic_id != a->cpu_apic_id[i]) return false;
        if (i > 0 && !cpus[i].stack_top) return false;
    }
    for (int i = 1; i < ncpu; i++) {
        uint64_t before = __atomic_load_n(&cpus[i].ipis, __ATOMIC_RELAXED);
        if (!smp_send_ipi(i)) return false;
        uint64_t start = arch_ticks_ms();
        while (__atomic_load_n(&cpus[i].ipis, __ATOMIC_RELAXED) == before &&
               arch_ticks_ms() - start < 250)
            cpu_relax();
        if (__atomic_load_n(&cpus[i].ipis, __ATOMIC_RELAXED) == before)
            return false;
    }
    return true;
}
