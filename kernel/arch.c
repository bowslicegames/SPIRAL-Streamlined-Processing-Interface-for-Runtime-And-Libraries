/* Spiral kernel - x86_64 architectural setup */
#include "kernel.h"
#include "proc.h"
#include "acpi.h"
#include "platform.h"

/* Symbols from isr.S */
extern void *isr_stub_table[];
void arch_enter_user(uint64_t entry, uint64_t user_rsp, uint64_t kernel_rsp) __attribute__((noreturn));

/* Symbol from boot64.S */
void arch_load_gdt(void *gdtr);
/* smp.c */
void smp_ipi(void);

/* ------------------------------------------------------------------- TSS */

struct tss64 {
    uint32_t rsv0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t rsv1;
    uint64_t ist[7];
    uint64_t rsv2;
    uint16_t rsv3;
    uint16_t iomap;
} __attribute__((packed));

static struct tss64 tss;

static uint64_t kernel_gdt[7] __attribute__((aligned(16)));
static struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdt_ptr;

static void gdt_patch(void) {
    uint64_t base = (uint64_t)&tss;
    uint64_t limit = sizeof(tss) - 1;
    uint64_t lo = (limit & 0xFFFF) |
                  ((base & 0xFFFFFFull) << 16) |
                  (0x89ull << 40) |
                  (((limit >> 16) & 0xF) << 48) |
                  (((base >> 24) & 0xFFull) << 56);
    uint64_t hi = base >> 32;
    kernel_gdt[5] = lo;
    kernel_gdt[6] = hi;
}

void gdt_init(void) {
    memset(&tss, 0, sizeof tss);
    tss.iomap = sizeof(tss);

    kernel_gdt[0] = 0;
    kernel_gdt[1] = 0x00af9a000000ffffULL; /* kernel code 0x08 */
    kernel_gdt[2] = 0x00cf92000000ffffULL; /* kernel data 0x10 */
    kernel_gdt[3] = 0x00cff2000000ffffULL; /* user data   0x1b */
    kernel_gdt[4] = 0x00affa000000ffffULL; /* user code   0x23 */
    gdt_patch();

    gdt_ptr.limit = sizeof(kernel_gdt) - 1;
    gdt_ptr.base = (uint64_t)kernel_gdt;
    arch_load_gdt(&gdt_ptr);

    __asm__ volatile("ltr %0" ::"r"((uint16_t)0x28));
}

void arch_set_kernel_stack(uint64_t top) {
    tss.rsp0 = top;
}

/* ------------------------------------------------------------------- IDT */

struct idt_entry {
    uint16_t off_low;
    uint16_t sel;
    uint8_t ist;
    uint8_t type;
    uint16_t off_mid;
    uint32_t off_high;
    uint32_t zero;
} __attribute__((packed));

struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

extern void isr_spurious(void);

static struct idt_entry idt[256];
static struct idt_ptr idtr;

static void idt_gate(int vector, void *handler, uint8_t type) {
    uint64_t off = (uint64_t)handler;
    idt[vector].off_low = (uint16_t)(off & 0xFFFF);
    idt[vector].sel = 0x08;
    idt[vector].ist = 0;
    idt[vector].type = type;
    idt[vector].off_mid = (uint16_t)((off >> 16) & 0xFFFF);
    idt[vector].off_high = (uint32_t)(off >> 32);
    idt[vector].zero = 0;
}

static const char *exception_names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
    "invalid opcode", "device not available", "double fault", "coprocessor segment overrun",
    "invalid TSS", "segment not present", "stack fault", "general protection fault",
    "page fault", "reserved", "x87 FP error", "alignment check", "machine check",
    "SIMD FP error", "virtualization", "control protection", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved", "hypervisor injection",
    "VMM communication", "security", "reserved"
};

void idt_init(void) {
    memset(idt, 0, sizeof idt);
    idtr.limit = sizeof(idt) - 1;
    idtr.base = (uint64_t)idt;
    __asm__ volatile("lidt %0" ::"m"(idtr));

    for (int i = 0; i < 48; i++) idt_gate(i, isr_stub_table[i], 0x8E);
    idt_gate(0x80, isr_stub_table[48], 0xEE); /* DPL 3: user syscall gate */
    idt_gate(240, isr_stub_table[49], 0x8E);  /* inter-processor interrupt */
    idt_gate(0xFF, isr_spurious, 0x8E);       /* LAPIC spurious vector */

    arch_load_idt();
}

/* Application processors load the same IDT from their own C entry. */
void arch_load_idt(void) {
    __asm__ volatile("lidt %0" ::"m"(idtr));
}

/* Weak hooks so the kernel links before the compat layer exists. */
__attribute__((weak))
long syscall_exec(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                  uint64_t a3, uint64_t a4, uint64_t a5) {
    UNUSED(nr); UNUSED(a0); UNUSED(a1); UNUSED(a2); UNUSED(a3); UNUSED(a4); UNUSED(a5);
    return -ENOSYS;
}

static volatile uint64_t timer_ticks;
static uint32_t timer_hz = 1000;

/* ------------------------------------------------------------ cpu features */

static bool cpu_has_smep;
static bool cpu_has_rdrand;
static bool cpu_has_rdseed;

static void cpuid_leaf(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    __asm__ volatile("cpuid"
                     : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                     : "a"(leaf), "c"(sub));
}

/* CPUID leaf 1, EBX bits 24-31: the logical APIC id of the calling CPU.
 * The MADT lists the same ids, which is what an AP trampoline needs. */
uint32_t arch_lapic_id(void) {
    uint32_t f[4] = { 0, 0, 0, 0 };
    cpuid_leaf(1, 0, f);
    return (f[1] >> 24) & 0xFF;
}

int arch_cpu_count(void) {
    const acpi_info_t *a = acpi_info();
    return a ? a->cpus : 0;
}

bool arch_smep_enabled(void) { return cpu_has_smep; }

/* ------------------------------------------------------------ randomness */

/* A hardware generator is used when the CPU offers one, and every output is
 * mixed through SplitMix64 with the TSC and the previous state, so a stuck or
 * backdoored source does not become the only input.  Without RDRAND/RDSEED
 * this is a TSC-seeded generator for identifiers and ASLR only: the kernel
 * reports that as an unverified source instead of pretending it is a CSPRNG. */
static uint64_t rng_state;

static uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static bool rdrand64(uint64_t *out) {
    unsigned char ok = 0;
    uint64_t v = 0;
    __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
    if (!ok) return false;
    *out = v;
    return true;
}

static bool rdseed64(uint64_t *out) {
    unsigned char ok = 0;
    uint64_t v = 0;
    __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok));
    if (!ok) return false;
    *out = v;
    return true;
}

uint64_t arch_random_u64(void) {
    uint64_t hw = 0;
    bool have = false;

    if (cpu_has_rdseed)
        for (int i = 0; i < 8 && !have; i++) have = rdseed64(&hw);
    if (!have && cpu_has_rdrand)
        for (int i = 0; i < 8 && !have; i++) have = rdrand64(&hw);

    rng_state = splitmix64(rng_state ^ hw ^ cpu_rdtsc());
    return rng_state;
}

void arch_random_bytes(void *dst, size_t n) {
    uint8_t *p = dst;
    while (n) {
        uint64_t v = arch_random_u64();
        size_t take = n < sizeof v ? n : sizeof v;
        memcpy(p, &v, take);
        p += take;
        n -= take;
    }
}

const char *arch_random_source(void) {
    if (cpu_has_rdseed) return "RDSEED+RDRAND, SplitMix64 mixed";
    if (cpu_has_rdrand) return "RDRAND, SplitMix64 mixed";
    return "TSC-mixed (no hardware generator; not a CSPRNG)";
}

/* Weak hooks so the kernel links before the process layer exists. */
__attribute__((weak))
void proc_user_fault(regs_t *r) {
    UNUSED(r);
    kpanic("user fault before the process layer was initialised");
}

__attribute__((weak))
void proc_user_kill(regs_t *r) {
    UNUSED(r);
    kpanic("user kill before the process layer was initialised");
}

void timer_irq(void) {
    timer_ticks++;
    input_poll_serial();
    input_poll_touch();   /* COM2 digitizer: taps and long presses keep working */
    input_ps2_poll();
}

uint64_t arch_ticks_ms(void) {
    return timer_ticks * 1000 / timer_hz;
}

uint64_t arch_ticks_hz(void) {
    return timer_hz;
}

uint64_t arch_user_stack_top(void) {
    return 0x80000000ULL; /* 2 GiB */
}

uint64_t arch_read_cr3(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

void arch_write_cr3(uint64_t value) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(value) : "memory");
}

void arch_fpu_save(void *area) {
    __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}

void arch_fpu_restore(const void *area) {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}

/* -------------------------------------------------------------- PIC / PIT */

void pic_eoi(int irq) {
    if (irq >= 8) outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

void pic_init(void) {
    outb(0x20, 0x11);
    io_wait();
    outb(0xA0, 0x11);
    io_wait();
    outb(0x21, 0x20);
    io_wait();
    outb(0xA1, 0x28);
    io_wait();
    outb(0x21, 0x04);
    io_wait();
    outb(0xA1, 0x02);
    io_wait();
    outb(0x21, 0x01);
    io_wait();
    outb(0xA1, 0x01);
    io_wait();
    /* Unmask IRQ0 (timer), IRQ1 (keyboard), IRQ2 (PIC cascade) and
     * IRQ12 (PS/2 mouse).  input_init() owns IRQ1/IRQ12 from here on. */
    outb(0x21, 0xF8);
    outb(0xA1, 0xEF);
}

void pic_set_mask(int irq, bool masked) {
    if (irq < 0 || irq > 15) return;
    uint16_t port = irq < 8 ? 0x21 : 0xA1;
    uint8_t bit = (uint8_t)(1u << (irq < 8 ? irq : irq - 8));
    uint8_t cur = inb(port);
    outb(port, masked ? (uint8_t)(cur | bit) : (uint8_t)(cur & ~bit));
}

void pit_init(uint32_t hz) {
    timer_hz = hz ? hz : 1000;
    uint32_t divisor = 1193182u / timer_hz;
    if (divisor == 0) divisor = 1;
    if (divisor > 0xFFFF) divisor = 0xFFFF;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

void arch_sleep_ms(uint64_t ms) {
    uint64_t target = timer_ticks + ms;
    uint64_t flags = cpu_flags();
    /* A syscall enters with IF clear; hlt without interrupts would never
     * return.  Enable them just for the wait, then restore the caller's mask. */
    cpu_sti();
    while (timer_ticks < target) cpu_hlt();
    if (!(flags & 0x200)) cpu_cli();
}

/* ------------------------------------------------------------- exceptions */

static void dump_regs(regs_t *r) {
    extern char _kernel_text_start[], _kernel_text_end[], _kernel64_end[];
    kprintf("  rip=%016lx cs=%lx rflags=%016lx\n", r->rip, r->cs, r->rflags);
    kprintf("  rsp=%016lx ss=%lx vector=%lu err=%lx\n", r->rsp, r->ss, r->vector, r->err);
    kprintf("  rax=%016lx rbx=%016lx rcx=%016lx rdx=%016lx\n", r->rax, r->rbx, r->rcx, r->rdx);
    kprintf("  rsi=%016lx rdi=%016lx rbp=%016lx\n", r->rsi, r->rdi, r->rbp);
    kprintf("  r8 =%016lx r9 =%016lx r10=%016lx r11=%016lx\n", r->r8, r->r9, r->r10, r->r11);
    kprintf("  r12=%016lx r13=%016lx r14=%016lx r15=%016lx\n", r->r12, r->r13, r->r14, r->r15);
    /* The encoding around the fault identifies the instruction even when the
     * report comes from a build whose symbol addresses differ from ours.  Only
     * read inside the mapped kernel image: a wild RIP must not fault again in
     * the handler that is reporting it. */
    uint64_t text = (uint64_t)(uintptr_t)_kernel_text_start;
    uint64_t image_end = (uint64_t)(uintptr_t)_kernel64_end;
    if (r->rip >= text + 16 && r->rip < image_end && r->rip + 16 <= image_end) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)(r->rip - 16);
        kprintf("  code:");
        for (int i = 0; i < 32; i++) kprintf(" %02x", p[i]);
        kprintf("\n");
    }
    kprintf("  image: text %lx-%lx end %lx\n",
            (unsigned long)(uintptr_t)_kernel_text_start,
            (unsigned long)(uintptr_t)_kernel_text_end,
            (unsigned long)(uintptr_t)_kernel64_end);
}

static void exception(regs_t *r) {
    uint64_t vector = r->vector;
    uint64_t cr2 = 0;

    if (vector == 14) __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    if ((r->cs & 3) == 3 && (vector == 14 || vector == 13 || vector == 6 ||
                             vector == 0 || vector == 3 || vector == 16 || vector == 12)) {
        proc_user_fault(r);
        return;
    }

    cpu_cli();
    kprintf("\n\033[1;41m KERNEL EXCEPTION \033[0m vector %lu (%s)\n",
            vector, vector < 32 ? exception_names[vector] : "unknown");
    if (vector == 14) kprintf("  faulting address: %016lx (%s)\n", cr2,
                              (r->err & 1) ? "protection" : "not-present");
    dump_regs(r);
    kpanic("unrecoverable fault in kernel mode");
}

/* -------------------------------------------------------------- dispatch */

void isr_dispatch(regs_t *r) {
    uint64_t v = r->vector;

    if (v == 0x80) {
        r->rax = (uint64_t)syscall_exec(r->rax, r->rdi, r->rsi, r->rdx,
                                        r->r10, r->r8, r->r9);
        return;
    }

    if (v == 240) {
        smp_ipi();
        return;
    }

    if (v == 32) {
        timer_irq();
        pic_eoi(0);
        if ((r->cs & 3) == 3 && input_ctrl_c_pending()) {
            proc_user_kill(r);
            return;
        }
        if ((r->cs & 3) == 3) proc_timer_tick(r);
        return;
    }

    if (v == 33) {
        keyboard_irq();
        pic_eoi(1);
        return;
    }

    if (v == 44) {          /* IRQ12: auxiliary PS/2 port (mouse) */
        mouse_irq();
        pic_eoi(12);
        return;
    }

    if (v >= 32 && v < 48) {
        pic_eoi((int)(v - 32));
        return;
    }

    if (v < 32) exception(r);
}

/* ------------------------------------------------------------------- misc */

static char brand_buf[64];

const char *cpu_brand(void) {
    if (brand_buf[0]) return brand_buf;
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
    if (a >= 0x80000004u) {
        uint32_t *out = (uint32_t *)brand_buf;
        for (uint32_t leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
            __asm__ volatile("cpuid"
                             : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(leaf));
            *out++ = a;
            *out++ = b;
            *out++ = c;
            *out++ = d;
        }
        brand_buf[63] = 0;
        /* trim leading spaces */
        char *p = brand_buf;
        while (*p == ' ') p++;
        if (p != brand_buf) memmove(brand_buf, p, strlen(p) + 1);
        if (!brand_buf[0]) strcpy(brand_buf, "x86_64 processor");
    } else {
        strcpy(brand_buf, "x86_64 processor");
    }
    return brand_buf;
}

void arch_reboot(void) {
    platform_reboot();
}

void arch_poweroff(void) {
    platform_poweroff();
}

void arch_init(void) {
    uint64_t cr0, cr4;
    uint32_t f[4] = { 0, 0, 0, 0 };

    cpuid_leaf(0, 0, f);
    uint32_t max_leaf = f[0];
    if (max_leaf >= 1) {
        cpuid_leaf(1, 0, f);
        cpu_has_rdrand = (f[2] & (1u << 30)) != 0;   /* ECX.RDRAND */
    }
    if (max_leaf >= 7) {
        cpuid_leaf(7, 0, f);
        cpu_has_smep = (f[1] & (1u << 7)) != 0;      /* EBX.SMEP  */
        cpu_has_rdseed = (f[1] & (1u << 18)) != 0;   /* EBX.RDSEED */
    }

    /* Write-protect the page tables: a supervisor write to a read-only page
     * must fault, so the baseline's W^X check is true and a wild kernel
     * pointer cannot silently rewrite .text. */
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 16);                /* CR0.WP */
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 9) | (1ULL << 10); /* OSFXSR + OSXMMEXCPT */
    if (cpu_has_smep)
        cr4 |= (1ULL << 20);           /* SMEP: no ring-0 execution of user pages */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4));
    __asm__ volatile("fninit");

    /* Seed the generator from the TSC and its own address, then stir it a
     * few times so the first output is not a fixed function of the clock. */
    rng_state = splitmix64(cpu_rdtsc() ^ (uint64_t)(uintptr_t)&rng_state);
    for (int i = 0; i < 8; i++) rng_state = splitmix64(rng_state + cpu_rdtsc());

    gdt_init();
    idt_init();
    pic_init();
    pit_init(1000);
}
