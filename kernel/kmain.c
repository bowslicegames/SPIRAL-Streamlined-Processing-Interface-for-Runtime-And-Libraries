/* Spiral - kernel entry point */
#include "kernel.h"
#include "fs.h"
#include "proc.h"
#include "shell.h"
#include "compat.h"
#include "gfx.h"
#include "subsys.h"
#include "desktop.h"
#include "store.h"
#include "installer.h"
#include "apps.h"
#include "block.h"
#include "net.h"
#include "wifi.h"
#include "bootinfo.h"
#include "platform.h"
#include "baseline.h"
#include "xhci.h"
#include "paging.h"
#include "smp.h"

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
    for (size_t i = 0; i < sizeof art / sizeof art[0]; i++)
        kprintf("%s\n", art[i]);
    kprintf("\033[0m");
    kprintf("  %s %s  -  %s  -  a compatibility-first operating system\n\n",
            SPIRAL_NAME, SPIRAL_VERSION, SPIRAL_ARCH);
}

/* kmain never returns, and its prologue runs before the guard exists; keep its
 * frame out of the canary scheme so the entry frame cannot compare a stale
 * zero against the seeded guard. */
__attribute__((no_stack_protector))
void kmain(uint32_t magic, uint32_t mbi) {
    /* Seed before the first protected frame.  CPUID feature flags are set by
     * arch_init(), so early boot mixes the TSC through arch_random_u64(); the
     * guard is supervisor-only and never exposed to user mode. */
    stackprotect_init();
    bootinfo_init(magic, mbi);
    serial_init();
    console_init();
    banner();

    if (!bootinfo()->valid)
        kprintf("\033[1;33m[warn]\033[0m unrecognised boot magic %08x\n", magic);

    arch_init();
    mm_init();
    /* The bootstrap map is RWX; the kernel enforces its own W^X before any
     * driver allocates memory or maps a device. */
    bool wx_ok = paging_protect_kernel();
    /* CPU, ACPI, PCI and the disks are discovered before any section owns
     * them, so the store and the desktop see the same hardware. */
    platform_init();
    smp_boot();

    /* The framebuffer is probed before the sections start so the desktop and
     * the pointer can use the real screen size from the first frame. */
    bool have_gfx = gfx_init();
    proc_init();
    subsys_init();          /* fs, input, graphics, shell, desktop, personas */
    cpu_sti();

    kprintf("\033[32m[ ok ]\033[0m %s -> long mode, paging, NX, 4-level tables\n",
            bootinfo_name());
    if (wx_ok)
        kprintf("\033[32m[ ok ]\033[0m W^X: text R-X, rodata R+NX, data R+NX%s\n",
                arch_smep_enabled() ? ", CR4.SMEP on" : " (SMEP not offered)");
    else
        kprintf("\033[1;33m[warn]\033[0m W^X: kernel page split incomplete, some 2 MiB pages stay RWX\n");
    kprintf("\033[32m[ ok ]\033[0m randomness: %s\n", arch_random_source());
    kprintf("\033[32m[ ok ]\033[0m stack canaries: %s guard, every protected kernel frame\n",
            stackprotect_ready() && stackprotect_guard() ? "seeded" : "MISSING");
    if (arch_cpu_count() > 1)
        kprintf("\033[32m[ ok ]\033[0m smp: %d of %d CPUs online, APIC id %u, IPI %02x\n",
                smp_cpu_count(), arch_cpu_count(), (unsigned)smp_apic_id(),
                SMP_IPI_VECTOR);
    else if (arch_cpu_count() > 0)
        kprintf("\033[32m[ ok ]\033[0m smp: 1 of 1 CPU online, APIC id %u (no APs advertised)\n",
                (unsigned)smp_apic_id());
    else
        kprintf("\033[1;33m[warn]\033[0m smp: no MADT processor list, single-CPU PIC boot\n");
    kprintf("\033[32m[ ok ]\033[0m gdt + tss, idt 256 vectors, pic, pit %lu Hz\n", arch_ticks_hz());
    kprintf("\033[32m[ ok ]\033[0m cpu: %s\n", cpu_brand());

    uint64_t hused, hpeak, hfree, pused, ptotal;
    heap_stats(&hused, &hpeak, &hfree);
    page_stats(&pused, &ptotal);
    kprintf("\033[32m[ ok ]\033[0m heap %lu KiB, frames %lu x 4 KiB\n", hfree / 1024, ptotal);

    kprintf("\033[32m[ ok ]\033[0m initrd %lu bytes -> ramfs, %d files\n",
            (unsigned long)subsys_initrd_bytes(), subsys_initrd_files());

    if (!store_ready() && installer_volume_ready()) {
        kprintf("\033[32m[ ok ]\033[0m installed volume /dev/%s: root filesystem loaded from the disk\n",
                installer_volume_path());
    }
    if (store_ready()) {
        const store_info_t *s = store_info();
        const block_dev_t *bd = block_primary();
        kprintf("\033[32m[ ok ]\033[0m disk /dev/%s: %s (%s), %lu MiB, snapshot gen %lu (%lu files)\n",
                bd ? bd->name : "?", bd ? bd->model : "unknown",
                bd ? bd->driver : "none",
                (unsigned long)(bd ? bd->sectors / 2048 : 0),
                (unsigned long)s->generation, (unsigned long)s->records);
    } else if (!installer_volume_ready()) {
        {
            const store_info_t *si = store_info();
            kprintf("\033[1;33m[ .. ]\033[0m no disk: %s, ramfs only, /home is volatile\n",
                    si && si->last_error[0] ? si->last_error : "none found");
        }
    }

    {
        const platform_info_t *p = platform_info();
        kprintf("\033[32m[ ok ]\033[0m platform %s firmware, loader %s, %u MiB, "
                "ACPI %s, PCI %d devices\n",
                p->firmware, p->loader ? p->loader : "unknown",
                (unsigned)(p->mem_bytes / (1024 * 1024)),
                p->acpi ? "present" : "absent", p->pci_devices);
    }

    wifi_init();
    {
        const wifi_info_t *w = wifi_info();
        if (w->present)
            kprintf("\033[32m[ ok ]\033[0m wifi: %s\n", w->backend);
        else
            kprintf("\033[1;33m[ .. ]\033[0m wifi: no radio\n");
    }

    if (net_ready()) {
        const net_info_t *n = net_info();
        kprintf("\033[32m[ ok ]\033[0m network: %s %02x:%02x:%02x:%02x:%02x:%02x, link %s\n",
                n->model, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4],
                n->mac[5], n->link_up ? "up" : "down");
    } else {
        kprintf("\033[1;33m[ .. ]\033[0m no network adapter (e1000 or rtl8139); local features only\n");
    }

    {
        const xhci_info_t *u = xhci_info();
        if (u->present)
            kprintf("\033[32m[ ok ]\033[0m usb: %s, %d HID device(s): %d keyboard, %d mouse\n",
                    u->version, u->devices, u->keyboards, u->mice);
        else
            kprintf("\033[1;33m[ .. ]\033[0m usb: %s\n",
                    u->note[0] ? u->note : "no xHCI controller (ps/2 input only)");
    }

    kprintf("\033[32m[ ok ]\033[0m personalities: linux-elf, android-dex, windows-pe, darwin-macho\n");
    kprintf("\033[32m[ ok ]\033[0m applications: %d installed under /apps, 5 built in\n",
            apps_count());
    kprintf("\033[32m[ ok ]\033[0m sections: console fs storage network input graphics shell desktop personas\n");
    if (have_gfx && desktop_active()) {
        const gfx_info_t *gi = gfx_info();
        kprintf("\033[32m[ ok ]\033[0m desktop: %lux%lux%lu %s, mouse + keyboard + touch\n",
                (unsigned long)gi->width, (unsigned long)gi->height,
                (unsigned long)gi->bpp, gi->source);
    } else {
        kprintf("\033[1;33m[warn]\033[0m no linear framebuffer: text console only\n");
    }
    baseline_note_boot(arch_ticks_ms());
    kprintf("\033[32m[ ok ]\033[0m conch shell ready, boot complete at %lu ms\n",
            (unsigned long)baseline_boot_ms());
    baseline_boot_line();
    kprintf("\n");

#ifdef SPIRAL_SELFTEST
    int rc = selftest_run(true);
    platform_test_exit(rc ? 1 : 0);
#else
    /* With a framebuffer the desktop owns the screen; the serial console keeps
     * working because the window terminal mirrors its output there. */
    if (have_gfx && desktop_active()) desktop_loop();
    shell_run();
#endif
}
