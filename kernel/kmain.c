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
#include "apps.h"
#include "ata.h"
#include "net.h"
#include "wifi.h"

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

void kmain(uint32_t magic, uint32_t mbi) {
    serial_init();
    console_init();
    banner();

    if (magic != 0x2BADB002)
        kprintf("\033[1;33m[warn]\033[0m unexpected boot magic %08x\n", magic);

    arch_init();
    mm_init();

    /* The framebuffer is probed before the sections start so the desktop and
     * the pointer can use the real screen size from the first frame. */
    bool have_gfx = gfx_init(mbi);
    proc_init();
    subsys_init();          /* fs, input, graphics, shell, desktop, personas */
    cpu_sti();

    kprintf("\033[32m[ ok ]\033[0m multiboot1 -> long mode, paging, NX, 4-level tables\n");
    kprintf("\033[32m[ ok ]\033[0m gdt + tss, idt 256 vectors, pic, pit %lu Hz\n", arch_ticks_hz());
    kprintf("\033[32m[ ok ]\033[0m cpu: %s\n", cpu_brand());

    uint64_t hused, hpeak, hfree, pused, ptotal;
    heap_stats(&hused, &hpeak, &hfree);
    page_stats(&pused, &ptotal);
    kprintf("\033[32m[ ok ]\033[0m heap %lu KiB, frames %lu x 4 KiB\n", hfree / 1024, ptotal);

    kprintf("\033[32m[ ok ]\033[0m initrd %lu bytes -> ramfs, %d files\n",
            (unsigned long)subsys_initrd_bytes(), subsys_initrd_files());

    if (store_ready()) {
        const store_info_t *s = store_info();
        kprintf("\033[32m[ ok ]\033[0m disk /dev/ata0: %s, %lu MiB, snapshot gen %lu (%lu files)\n",
                ata_info()->model, (unsigned long)(ata_capacity_bytes() / (1024 * 1024)),
                (unsigned long)s->generation, (unsigned long)s->records);
    } else {
        kprintf("\033[1;33m[ .. ]\033[0m no ATA disk: ramfs only, /home is volatile\n");
    }

    wifi_init();

    if (net_ready()) {
        const net_info_t *n = net_info();
        kprintf("\033[32m[ ok ]\033[0m network: %s %02x:%02x:%02x:%02x:%02x:%02x, link %s\n",
                n->model, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4],
                n->mac[5], n->link_up ? "up" : "down");
    } else {
        kprintf("\033[1;33m[ .. ]\033[0m no network adapter (e1000); local features only\n");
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
    kprintf("\033[32m[ ok ]\033[0m conch shell ready, boot complete at %lu ms\n\n",
            arch_ticks_ms());

#ifdef SPIRAL_SELFTEST
    int rc = selftest_run(true);
    arch_exit_qemu(rc ? 1 : 0);
#else
    /* With a framebuffer the desktop owns the screen; the serial console keeps
     * working because the window terminal mirrors its output there. */
    if (have_gfx && desktop_active()) desktop_loop();
    shell_run();
#endif
}
