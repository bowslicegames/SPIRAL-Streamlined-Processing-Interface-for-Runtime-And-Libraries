/* Spiral OS arm64 - boot sequence and serial shell.
 *
 * This is the bring-up kernel: it proves the aarch64 boot path end to end
 * (EL2 drop, BSS, PL011, MMU + W^X, vectors, GICv2, timer, PSCI, FDT) and
 * gives the port a console to grow from.  It does not claim the x86 kernel's
 * filesystems, applications or desktop.
 */
#include "arm64.h"

static unsigned selftest_checks;
static unsigned selftest_failures;

static void log_ok(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprintf("\033[32m[ ok ]\033[0m %s\n", buf);
}

static void log_warn(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprintf("\033[1;33m[ .. ]\033[0m %s\n", buf);
}

static void log_fail(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprintf("\033[1;31m[FAIL]\033[0m %s\n", buf);
}

static void banner(void) {
    static const char *const art[] = {
        " ____        _           _    ___  ____",
        "/ ___| _ __ (_)_ __ __ _| |  / _ \\/ ___|",
        "\\___ \\| '_ \\| | '__/ _` | | | | | \\___ \\",
        " ___) | |_) | | | | (_| | | | |_| |___) |",
        "|____/| .__/|_|_|  \\__,_|_|  \\___/|____/",
        "      |_|",
    };
    kprintf("\033[1;36m");
    for (size_t i = 0; i < sizeof art / sizeof art[0]; i++) kprintf("%s\n", art[i]);
    kprintf("\033[0m");
    kprintf("  %s %s  -  arm64 bring-up  -  a compatibility-first operating system\n\n",
            SPIRAL_NAME, SPIRAL_VERSION);
}

static const char *text_or(const char *s, const char *fallback) {
    return s && s[0] ? s : fallback;
}

static void selftest_check(const char *name, bool passed) {
    selftest_checks++;
    if (passed) {
        log_ok("%s", name);
    } else {
        log_fail("%s", name);
        selftest_failures++;
    }
}

static int selftest_run(void) {
    selftest_checks = 0;
    selftest_failures = 0;

    kprintf("\nself-test:\n");

    uint64_t sctlr = ARM64_READ_SYSREG(sctlr_el1);
    selftest_check("mmu: translation enabled", (sctlr & 0x1) != 0);
    selftest_check("mmu: instruction and data caches enabled",
                   (sctlr & 0x1004) == 0x1004);

    uint64_t vbar = ARM64_READ_SYSREG(vbar_el1);
    selftest_check("exceptions: VBAR_EL1 points at the 2 KiB vector table",
                   vbar == (uint64_t)arm64_vectors && (vbar & 0x7FF) == 0);

    selftest_check("device tree: memory map discovered",
                   g_platform.have_dtb && g_platform.ram_size >= 32ULL * 1024 * 1024);
    selftest_check("console: PL011 initialised", uart_ready());
    selftest_check("gic: GICv2 distributor and CPU interface", gic_version() == 2);
    selftest_check("psci: system off/reset advertised by the device tree",
                   psci_available());

    uint64_t start = timer_uptime_ms();
    uint64_t ticks = timer_ticks();
    while (timer_uptime_ms() - start < 200) arm64_relax();
    uint64_t elapsed = timer_uptime_ms() - start;
    uint64_t advanced = timer_ticks() - ticks;
    /* A one-shot interrupt would advance the counter once and then stall;
     * 200 ms at 100 Hz must produce about twenty ticks. */
    selftest_check("timer: 100 Hz interrupt advances the tick counter",
                   elapsed >= 150 && advanced >= 10);

    char buf[64];
    int n = ksnprintf(buf, sizeof buf, "%s %u %x", "spiral", 1500u, 0xABCu);
    selftest_check("printf: formatted output is correct",
                   n == 15 && !strcmp(buf, "spiral 1500 abc"));

    unsigned char a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    unsigned char b[8];
    memcpy(b, a, sizeof b);
    selftest_check("string: memcpy and memcmp round-trip",
                   memcmp(a, b, sizeof a) == 0 && !strcmp("arm64", "arm64"));

    unsigned before = arm64_brk_recoveries();
    arm64_brk_test();
    selftest_check("exceptions: brk recovered and execution resumed",
                   arm64_brk_recoveries() == before + 1);

    uint64_t used, size;
    boot_alloc_stats(&used, &size);
    void *arena = boot_alloc(64, 64);
    selftest_check("boot arena: usable memory after the kernel",
                   size > 0 && arena && (((uintptr_t)arena & 63) == 0));

    kprintf("\nselftest: %u checks, %u failed\n", selftest_checks, selftest_failures);
    kprintf("selftest: %s\n", selftest_failures ? "FAIL" : "PASS");
    return selftest_failures ? 1 : 0;
}

/* --------------------------------------------------------------------- shell */
static char *skip_spaces(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static int read_line(char *buf, int cap) {
    int n = 0;
    for (;;) {
        int c = uart_getc_blocking();

        if (c == '\r' || c == '\n') {
            kprintf("\n");
            return n;
        }
        if (c == 0x7F || c == 0x08) {
            if (n) {
                n--;
                kprintf("\b \b");
            }
            continue;
        }
        if (c == 3) {   /* Ctrl-C: abandon the line */
            n = 0;
            kprintf("^C\n");
            return 0;
        }
        if (c == 27) {  /* swallow a simple arrow-key escape sequence */
            uart_getc_blocking();
            uart_getc_blocking();
            continue;
        }
        if (c < 32) continue;
        if (n < cap - 1) {
            buf[n++] = (char)c;
            kputc((char)c);
        }
    }
}

static void shell_mem(void) {
    uint64_t used, size;
    boot_alloc_stats(&used, &size);

    kprintf("RAM:         0x%lx + %lu MiB\n",
            (unsigned long)g_platform.ram_base,
            (unsigned long)(g_platform.ram_size / (1024 * 1024)));
    kprintf("kernel:      0x%lx..0x%lx (%lu KiB)\n", 0x40080040UL,
            (unsigned long)mmu_kernel_end(),
            (unsigned long)((mmu_kernel_end() - 0x40080040UL) / 1024));
    kprintf("boot arena:  0x%lx + %lu KiB, %lu KiB used\n",
            (unsigned long)ARM64_ALIGN_UP(mmu_kernel_end(), ARM64_PAGE_SIZE),
            (unsigned long)(size / 1024), (unsigned long)(used / 1024));
    kprintf("pages:       4 KiB, 39-bit identity map, kernel text R-X, rodata R-NX, data RW-NX\n");
}

static void shell_cpus(void) {
    kprintf("cpus:        %u from the device tree\n", g_platform.cpu_count);
    kprintf("current EL:  EL%lu\n", (unsigned long)cpu_current_el());
    kprintf("midr_el1:    0x%lx\n", (unsigned long)cpu_midr());
    kprintf("counter:     %lu Hz, %lu ticks, %lu ms uptime\n",
            (unsigned long)timer_frequency(),
            (unsigned long)timer_ticks(),
            (unsigned long)timer_uptime_ms());
}

static void shell_dtb(void) {
    if (!g_platform.have_dtb) {
        kprintf("device tree: none\n");
        return;
    }
    kprintf("device tree: %u bytes\n", g_platform.dtb_size);
    kprintf("model:       %s\n", text_or(g_platform.model, "(none)"));
    kprintf("compatible:  %s\n", text_or(g_platform.compatible, "(none)"));
    kprintf("bootargs:    %s\n", text_or(g_platform.bootargs, "(none)"));
    kprintf("psci:        %s\n", text_or(g_platform.psci_method, "(none)"));
    kprintf("uart:        0x%lx\n", (unsigned long)g_platform.uart_base);
    kprintf("gic:         0x%lx / 0x%lx\n", (unsigned long)g_platform.gic_dist,
            (unsigned long)g_platform.gic_cpu);
}

static void shell_help(void) {
    kprintf("commands:\n");
    kprintf("  help       this list\n");
    kprintf("  version    kernel version and build\n");
    kprintf("  uname      system identity\n");
    kprintf("  mem        RAM map, kernel range and boot arena\n");
    kprintf("  cpus       CPU count, exception level and timer\n");
    kprintf("  dtb        what the device tree advertised\n");
    kprintf("  uptime     milliseconds and timer ticks since boot\n");
    kprintf("  selftest   run the bring-up checks\n");
    kprintf("  brk        trigger and recover a breakpoint exception\n");
    kprintf("  echo TEXT  print TEXT\n");
    kprintf("  clear      clear the terminal\n");
    kprintf("  reboot     PSCI SYSTEM_RESET\n");
    kprintf("  poweroff   PSCI SYSTEM_OFF\n");
}

static void run_command(char *line) {
    char *cmd = skip_spaces(line);
    if (!*cmd) return;

    char *arg = cmd;
    while (*arg && *arg != ' ' && *arg != '\t') arg++;
    if (*arg) {
        *arg++ = 0;
        arg = skip_spaces(arg);
    }

    if (!strcmp(cmd, "help")) {
        shell_help();
    } else if (!strcmp(cmd, "version")) {
        kprintf("%s %s (arm64)\n", SPIRAL_NAME, SPIRAL_VERSION);
        kprintf("built %s %s with GCC %s\n", __DATE__, __TIME__, __VERSION__);
        kprintf("kernel 0x40080040..0x%lx, 4 KiB pages\n",
                (unsigned long)mmu_kernel_end());
    } else if (!strcmp(cmd, "uname")) {
        kprintf("Spiral arm64 %s bring-up\n", SPIRAL_VERSION);
    } else if (!strcmp(cmd, "mem")) {
        shell_mem();
    } else if (!strcmp(cmd, "cpus")) {
        shell_cpus();
    } else if (!strcmp(cmd, "dtb")) {
        shell_dtb();
    } else if (!strcmp(cmd, "uptime")) {
        kprintf("%lu ms uptime, %lu timer ticks\n",
                (unsigned long)timer_uptime_ms(),
                (unsigned long)timer_ticks());
    } else if (!strcmp(cmd, "selftest")) {
        selftest_run();
    } else if (!strcmp(cmd, "brk")) {
        arm64_brk_test();
        kprintf("resumed after brk\n");
    } else if (!strcmp(cmd, "echo")) {
        kprintf("%s\n", arg);
    } else if (!strcmp(cmd, "clear")) {
        kprintf("\033[2J\033[H");
    } else if (!strcmp(cmd, "reboot")) {
        psci_system_reset();
    } else if (!strcmp(cmd, "poweroff")) {
        psci_system_off();
    } else {
        kprintf("unknown command '%s', try 'help'\n", cmd);
    }
}

static void shell_run(void) __attribute__((noreturn));
static void shell_run(void) {
    char line[192];
    kprintf("Type 'help' for the bring-up commands.\n\n");

    for (;;) {
        kprintf("\033[1;36mspiral-arm64>\033[0m ");
        int n = read_line(line, sizeof line);
        if (n <= 0) continue;
        line[n] = 0;
        run_command(line);
    }
}

/* ---------------------------------------------------------------------- boot */
void arm64_main(uint64_t dtb) {
    fdt_init(dtb);
    uart_init(g_platform.uart_base ? g_platform.uart_base : ARM64_DEFAULT_UART);

    banner();

    mmu_init();
    exception_init();
    bool gic_ok = gic_init();
    timer_init();
    boot_alloc_init();
    psci_init();

    kprintf("  boot: aarch64 EL%lu, %s, %s device tree\n",
            (unsigned long)cpu_current_el(),
            text_or(g_platform.model, "QEMU virt"),
            g_platform.have_dtb ? "parsed" : "absent");

    log_ok("platform: %s (%s), %lu MiB RAM at 0x%lx, %u CPU(s)",
           text_or(g_platform.model, "unknown"),
           text_or(g_platform.compatible, "unknown"),
           (unsigned long)(g_platform.ram_size / (1024 * 1024)),
           (unsigned long)g_platform.ram_base, g_platform.cpu_count);

    if (g_platform.have_dtb)
        log_ok("device tree: %u bytes, bootargs %s", g_platform.dtb_size,
               text_or(g_platform.bootargs, "(none)"));
    else
        log_warn("device tree: absent, using QEMU virt defaults");

    log_ok("console: PL011 at 0x%lx, polled TX, RX interrupt",
           (unsigned long)g_platform.uart_base);

    if (mmu_enabled())
        log_ok("mmu: 39-bit identity map, 4 KiB pages, kernel text R-X, rodata R-NX, data RW-NX");
    else
        log_fail("mmu: translation did not enable");

    log_ok("exceptions: VBAR_EL1 0x%lx, 16 vectors",
           (unsigned long)ARM64_READ_SYSREG(vbar_el1));

    if (gic_ok)
        log_ok("gic: GICv2, distributor 0x%lx, CPU interface 0x%lx, timer PPI %d, PL011 SPI %d",
               (unsigned long)g_platform.gic_dist,
               (unsigned long)g_platform.gic_cpu, 30, 33);
    else
        log_warn("gic: no GICv2 distributor (version %d), interrupts disabled", gic_version());

    log_ok("timer: %lu Hz counter, 100 Hz tick, PPI 30",
           (unsigned long)timer_frequency());

    if (psci_available())
        log_ok("psci: %s conduit, SYSTEM_OFF and SYSTEM_RESET",
               text_or(g_platform.psci_method, "hvc"));
    else
        log_warn("psci: not advertised; poweroff and reboot will halt");

    {
        uint64_t used, size;
        boot_alloc_stats(&used, &size);
        log_ok("boot arena: %lu KiB after the kernel, %lu KiB used",
               (unsigned long)(size / 1024), (unsigned long)(used / 1024));
    }

    if (gic_ok) __asm__ volatile("msr daifclr, #2" ::: "memory");

    if (g_platform.bootargs && strstr(g_platform.bootargs, "spiral.selftest=1")) {
        selftest_run();
        psci_system_off();
    }

    shell_run();
}
