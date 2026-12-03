/* Spiral - platform discovery
 *
 * The kernel does not assume a hypervisor.  It asks the CPU, the firmware and
 * the PCI bus what the machine is, and reports whatever is missing instead of
 * inventing it.  Nothing here is QEMU-specific: the ACPI path is the same
 * one a physical machine or another hypervisor provides, and the legacy
 * config/reset fallbacks are real chipset interfaces.
 */
#include "platform.h"
#include "bootinfo.h"
#include "acpi.h"
#include "pci.h"
#include "block.h"
#include "paging.h"
#include "xhci.h"

static platform_info_t pi;

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(sub));
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
}

static void cpu_probe(void) {
    uint32_t r[4];

    cpuid(0, 0, r);
    uint32_t max_leaf = r[0];
    pi.cpu_vendor[0] = (char)(r[1] & 0xFF);
    pi.cpu_vendor[1] = (char)((r[1] >> 8) & 0xFF);
    pi.cpu_vendor[2] = (char)((r[1] >> 16) & 0xFF);
    pi.cpu_vendor[3] = (char)((r[1] >> 24) & 0xFF);
    pi.cpu_vendor[4] = (char)(r[3] & 0xFF);
    pi.cpu_vendor[5] = (char)((r[3] >> 8) & 0xFF);
    pi.cpu_vendor[6] = (char)((r[3] >> 16) & 0xFF);
    pi.cpu_vendor[7] = (char)((r[3] >> 24) & 0xFF);
    pi.cpu_vendor[8] = (char)(r[2] & 0xFF);
    pi.cpu_vendor[9] = (char)((r[2] >> 8) & 0xFF);
    pi.cpu_vendor[10] = (char)((r[2] >> 16) & 0xFF);
    pi.cpu_vendor[11] = (char)((r[2] >> 24) & 0xFF);
    pi.cpu_vendor[12] = 0;

    uint32_t family = 0, model = 0, stepping = 0;
    if (max_leaf >= 1) {
        cpuid(1, 0, r);
        uint32_t eax = r[0];
        stepping = eax & 0x0F;
        model = (eax >> 4) & 0x0F;
        family = (eax >> 8) & 0x0F;
        if (family == 0x0F) family += (eax >> 20) & 0xFF;
        if (family == 0x06 || family == 0x0F) model += ((eax >> 16) & 0x0F) << 4;
        pi.has_msr = (r[3] & (1u << 5)) != 0;
        pi.has_apic = (r[3] & (1u << 9)) != 0;
        pi.has_htt = (r[3] & (1u << 28)) != 0;
        pi.has_xsave = (r[2] & (1u << 26)) != 0;
        uint32_t logical = (r[1] >> 16) & 0xFF;
        pi.logical_cpus = logical ? logical : 1;
    } else {
        pi.logical_cpus = 1;
    }
    pi.family = family;
    pi.model = model;
    pi.stepping = stepping;
    strncpy(pi.cpu_brand, cpu_brand(), sizeof pi.cpu_brand - 1);

    cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000001u) {
        cpuid(0x80000001u, 0, r);
        pi.has_nx = (r[3] & (1u << 20)) != 0;
    }
    if (max_leaf >= 7) {
        cpuid(7, 0, r);
        pi.has_smep = (r[1] & (1u << 7)) != 0;
        pi.has_smap = (r[1] & (1u << 20)) != 0;
    }
}

void platform_init(void) {
    memset(&pi, 0, sizeof pi);
    paging_init();
    acpi_init();
    pci_init();
    block_init();

    const bootinfo_t *b = bootinfo();
    const acpi_info_t *a = acpi_info();
    pi.boot_valid = b->valid;
    pi.boot_multiboot2 = b->multiboot2;
    pi.loader = b->loader;
    pi.firmware = bootinfo_name();
    pi.mem_bytes = b->mem_total_bytes;

    pi.acpi = a->present;
    pi.acpi_revision = a->revision;
    pi.ecam = a->ecam;
    pi.ecam_base = a->ecam_base;
    pi.ioapics = a->ioapics;
    pi.hpet = a->hpet;
    pi.hpet_base = a->hpet_base;

    pi.pci_devices = pci_count();
    pi.framebuffer = b->fb_present || pci_find_id(0x1234, 0x1111, 0) != NULL;
    pi.storage = block_primary() != NULL;

    cpu_probe();

    /* TSC frequency against the PIT tick counter.  40 ms is long enough for
     * a stable value and short enough not to delay boot noticeably. */
    uint64_t t0 = cpu_rdtsc();
    arch_sleep_ms(40);
    uint64_t t1 = cpu_rdtsc();
    if (t1 > t0) pi.tsc_hz = (t1 - t0) * 25;   /* 1000/40 = 25 */
}

const platform_info_t *platform_info(void) { return &pi; }
const char *platform_firmware(void) { return pi.firmware; }
bool platform_has_acpi(void) { return pi.acpi; }

void platform_summary(stream_t *out) {
    stream_printf(out, "platform: %s firmware, loader %s\n",
                  pi.firmware, pi.loader ? pi.loader : "unknown");
    stream_printf(out, "  cpu     %s (%s), %u logical, family %u model %u step %u\n",
                  pi.cpu_brand[0] ? pi.cpu_brand : "x86_64",
                  pi.cpu_vendor, pi.logical_cpus, pi.family, pi.model, pi.stepping);
    if (pi.mem_bytes)
        stream_printf(out, "  memory  %lu MiB usable\n",
                      (unsigned long)(pi.mem_bytes / (1024 * 1024)));
    else
        stream_printf(out, "  memory  size not supplied by the loader\n");
    if (pi.tsc_hz)
        stream_printf(out, "  tsc     %lu MHz\n",
                      (unsigned long)(pi.tsc_hz / 1000000));
    else
        stream_printf(out, "  tsc     not calibrated\n");
    stream_printf(out, "  acpi    %s, rev %u, %d IOAPIC%s, HPET %s\n",
                  pi.acpi ? "present" : "absent", pi.acpi_revision,
                  pi.ioapics, pi.ioapics == 1 ? "" : "s",
                  pi.hpet ? "present" : "absent");
    stream_printf(out, "  pci     %d device%s, %s configuration space\n",
                  pi.pci_devices, pi.pci_devices == 1 ? "" : "s",
                  pi.ecam ? "ECAM" : "legacy");
    stream_printf(out, "  storage %d disk%s%s\n",
                  block_count(), block_count() == 1 ? "" : "s",
                  block_count() ? "" : " (IDE, AHCI and NVMe probed)");
    stream_printf(out, "  display %s\n",
                  pi.framebuffer ? "linear framebuffer" : "text console only");
    {
        const xhci_info_t *u = xhci_info();
        if (u->present)
            stream_printf(out, "  usb     %s, %d HID device(s) on %d root port(s)\n",
                          u->version, u->devices, u->ports);
        else
            stream_printf(out, "  usb     no xHCI controller\n");
    }
    stream_printf(out, "  cpu flags %s%s%s%s%s\n",
                  pi.has_msr ? "msr " : "", pi.has_apic ? "apic " : "",
                  pi.has_nx ? "nx " : "", pi.has_smep ? "smep " : "",
                  pi.has_smap ? "smap " : "");
}

void platform_reboot(void) {
    cpu_cli();
    /* ACPI reset returns only if the write did not take effect; the chipset
     * and 8042 fallbacks below are part of the same reboot attempt. */
    acpi_reboot();
    outb(0xCF9, 0x06);                     /* chipset reset control */
    for (volatile int i = 0; i < 100000; i++) io_wait();
    outb(0x64, 0xFE);                      /* 8042 reset line */
    for (volatile int i = 0; i < 10000; i++) io_wait();
    struct { uint16_t limit; uint64_t base; } null_idt = { 0, 0 };
    __asm__ volatile("lidt %0; int3" ::"m"(null_idt));
    arch_halt_forever();
}

void platform_poweroff(void) {
    const acpi_info_t *a = acpi_info();
    if (!a->present || !a->fadt || !a->pm1a_cnt)
        kprintf("\n[ .. ] power off: no ACPI power register, system halted\n");
    acpi_poweroff();
    arch_halt_forever();
}

void platform_test_exit(int code) {
#ifdef SPIRAL_TEST_EXIT
    outl(0xF4, (uint32_t)((code << 1) | 1));
#endif
    platform_poweroff();
}
