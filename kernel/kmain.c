/* Spiral - kernel entry point */
#include "kernel.h"
#include "fs.h"
#include "proc.h"
#include "shell.h"
#include "compat.h"

extern const uint8_t _binary_initrd_tar_start[];
extern const uint8_t _binary_initrd_tar_end[];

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
    (void)mbi;

    serial_init();
    console_init();
    banner();

    if (magic != 0x2BADB002)
        kprintf("\033[1;33m[warn]\033[0m unexpected boot magic %08x\n", magic);

    arch_init();
    mm_init();
    input_init();
    fs_init();
    proc_init();
    shell_init();
    cpu_sti();

    kprintf("\033[32m[ ok ]\033[0m multiboot1 -> long mode, paging, NX, 4-level tables\n");
    kprintf("\033[32m[ ok ]\033[0m gdt + tss, idt 256 vectors, pic, pit %lu Hz\n", arch_ticks_hz());
    kprintf("\033[32m[ ok ]\033[0m cpu: %s\n", cpu_brand());

    uint64_t hused, hpeak, hfree, pused, ptotal;
    heap_stats(&hused, &hpeak, &hfree);
    page_stats(&pused, &ptotal);
    kprintf("\033[32m[ ok ]\033[0m heap %lu KiB, frames %lu x 4 KiB\n", hfree / 1024, ptotal);

    size_t initrd_len = (size_t)(_binary_initrd_tar_end - _binary_initrd_tar_start);
    int files = 0;
    if (initrd_len > 512) files = tar_unpack(fs_root(), _binary_initrd_tar_start, initrd_len);
    kprintf("\033[32m[ ok ]\033[0m initrd %lu bytes -> ramfs, %d files\n",
            (unsigned long)initrd_len, files);

    kprintf("\033[32m[ ok ]\033[0m personalities: linux-elf, android-dex, windows-pe, darwin-macho\n");
    kprintf("\033[32m[ ok ]\033[0m conch shell ready, boot complete at %lu ms\n\n",
            arch_ticks_ms());

#ifdef SPIRAL_SELFTEST
    int rc = selftest_run(true);
    arch_exit_qemu(rc ? 1 : 0);
#else
    shell_run();
#endif
}
