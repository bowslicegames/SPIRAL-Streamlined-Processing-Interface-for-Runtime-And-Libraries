/* Spiral - the hardware baseline, measured on the running machine
 *
 * Nothing here is QEMU-specific: CPUID, EFER, CR0, the Multiboot handoff,
 * ACPI tables, the PCI bus and the probed disks are all standard x86-64
 * interfaces, so the same checks run on a physical machine, under UEFI or
 * under another hypervisor.  The limits are the ones docs/BASELINE.md sets.
 */
#include "baseline.h"
#include "bootinfo.h"
#include "acpi.h"
#include "pci.h"
#include "block.h"
#include "net.h"
#include "platform.h"
#include "paging.h"

static const baseline_target_t targets[BASELINE_MAX_TARGETS] = {
    { "firmware",   "boot handoff",          "Multiboot 1 or 2",                  BASELINE_REQUIRED },
    { "long-mode",  "64-bit long mode",       "4-level paging, NX capable",        BASELINE_REQUIRED },
    { "nx",         "no-execute pages",        "EFER.NXE=1, kernel W^X",            BASELINE_REQUIRED },
    { "wp",         "write-protected kernel",  "CR0.WP=1",                          BASELINE_REQUIRED },
    { "memory",     "usable RAM",             ">= 128 MiB",                        BASELINE_REQUIRED },
    { "boot-time",  "boot to shell",          "<= 3000 ms",                        BASELINE_REQUIRED },
    { "acpi",       "power management",       "FADT power register, S5",           BASELINE_REQUIRED },
    { "pci",        "device bus",             "PCI config space",                  BASELINE_REQUIRED },
    { "disk",       "persistent storage",     ">= 16 MiB IDE, AHCI or NVMe",       BASELINE_RECOMMENDED },
    { "framebuffer","linear framebuffer",     "Multiboot or Bochs VBE",            BASELINE_RECOMMENDED },
    { "network",    "network adapter",        "Intel 82540EM or RTL8139",          BASELINE_RECOMMENDED },
    { "smep-smap",  "supervisor access guard","SMEP and SMAP capability",           BASELINE_RECOMMENDED },
};

static uint64_t boot_at_ms;

static inline uint64_t read_cr0(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline uint64_t read_cr4(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

const baseline_target_t *baseline_targets(int *count) {
    if (count) *count = BASELINE_MAX_TARGETS;
    return targets;
}

void baseline_note_boot(uint64_t ms) { boot_at_ms = ms; }
uint64_t baseline_boot_ms(void) { return boot_at_ms; }

static void put(baseline_result_t *r, const baseline_target_t *t, bool pass,
                const char *detail) {
    r->id = t->id;
    r->label = t->label;
    r->pass = pass;
    r->required = t->level == BASELINE_REQUIRED;
    strncpy(r->detail, detail, sizeof r->detail - 1);
    r->detail[sizeof r->detail - 1] = 0;
}

int baseline_measure(baseline_result_t *out, int max) {
    if (max > BASELINE_MAX_TARGETS) max = BASELINE_MAX_TARGETS;
    const bootinfo_t *b = bootinfo();
    const platform_info_t *p = platform_info();
    const acpi_info_t *a = acpi_info();
    uint64_t efer = p->has_msr ? rdmsr(0xC0000080) : 0;
    uint64_t cr0 = read_cr0();
    uint64_t cr4 = read_cr4();
    uint64_t ram_mib = b->mem_total_bytes / (1024 * 1024);
    bool nx = (efer & (1ULL << 11)) != 0;
    bool wp = (cr0 & (1ULL << 16)) != 0;
    bool lma = (efer & (1ULL << 10)) != 0;
    bool paging = (cr0 & (1ULL << 31)) != 0;
    bool pae = (cr4 & (1ULL << 5)) != 0;
    bool la57 = (cr4 & (1ULL << 12)) != 0;
    bool long_ok = lma && paging && pae && !la57;
    bool acpi_ok = a->present && a->fadt && a->pm1a_cnt != 0;
    bool smep = p->has_smep;   /* capabilities from CPUID */
    bool smap = p->has_smap;
    int n = 0;
    char d[64];

    if (n < max) {
        ksnprintf(d, sizeof d, "%s", b->valid ? bootinfo_name() : "none");
        put(&out[n++], &targets[0], b->valid, d);
    }
    if (n < max) {
        if (long_ok)
            ksnprintf(d, sizeof d, "4-level paging, LMA=1");
        else
            ksnprintf(d, sizeof d, "LMA=%u PG=%u LA57=%u", lma ? 1 : 0,
                      paging ? 1 : 0, la57 ? 1 : 0);
        put(&out[n++], &targets[1], long_ok, d);
    }
    if (n < max) {
        /* NX set in EFER is only half the promise: the kernel's own pages
         * must carry the permissions the linker segments ask for. */
        extern char _kernel_text_start[], _kernel_rodata_start[], _kernel_data_start[];
        uint64_t pt = paging_query((uint64_t)(uintptr_t)_kernel_text_start + 64);
        uint64_t pr = paging_query((uint64_t)(uintptr_t)_kernel_rodata_start + 64);
        uint64_t pd = paging_query((uint64_t)(uintptr_t)_kernel_data_start + 64);
        bool wx = (pt & PTE_PRESENT) && !(pt & PTE_WRITE) &&
                  (pr & PTE_NX) && (pd & PTE_WRITE) && (pd & PTE_NX);
        ksnprintf(d, sizeof d, "EFER.NXE=%u kernel text %s", nx ? 1 : 0,
                  wx ? "R-X, data NX" : "permissions wrong");
        put(&out[n++], &targets[2], nx && wx, d);
    }
    if (n < max) {
        ksnprintf(d, sizeof d, "CR0.WP=%u", wp ? 1 : 0);
        put(&out[n++], &targets[3], wp, d);
    }
    if (n < max) {
        ksnprintf(d, sizeof d, "%lu MiB usable", (unsigned long)ram_mib);
        put(&out[n++], &targets[4], ram_mib >= BASELINE_RAM_LIMIT_MIB, d);
    }
    if (n < max) {
        if (boot_at_ms)
            ksnprintf(d, sizeof d, "%lu ms", (unsigned long)boot_at_ms);
        else
            ksnprintf(d, sizeof d, "not measured yet");
        put(&out[n++], &targets[5],
            boot_at_ms && boot_at_ms <= BASELINE_BOOT_LIMIT_MS, d);
    }
    if (n < max) {
        if (acpi_ok)
            ksnprintf(d, sizeof d, "FADT, PM1a %04x, S5 %s", a->pm1a_cnt,
                      a->s5_known ? "known" : "default");
        else if (a->present)
            ksnprintf(d, sizeof d, "RSDP rev %u, no FADT power register",
                      a->revision);
        else
            ksnprintf(d, sizeof d, "absent");
        put(&out[n++], &targets[6], acpi_ok, d);
    }
    if (n < max) {
        ksnprintf(d, sizeof d, "%d device%s, %s", p->pci_devices,
                  p->pci_devices == 1 ? "" : "s",
                  p->ecam ? "ECAM" : "legacy ports");
        put(&out[n++], &targets[7], p->pci_devices > 0, d);
    }
    if (n < max) {
        const block_dev_t *bd = block_primary();
        uint64_t mib = bd ? bd->sectors / 2048 : 0;
        if (bd)
            ksnprintf(d, sizeof d, "%s %s, %lu MiB", bd->name, bd->driver,
                      (unsigned long)mib);
        else
            ksnprintf(d, sizeof d, "no disk: /home is volatile");
        put(&out[n++], &targets[8], bd && mib >= BASELINE_DISK_LIMIT_MIB, d);
    }
    if (n < max) {
        ksnprintf(d, sizeof d, "%s", p->framebuffer ? "linear" : "text only");
        put(&out[n++], &targets[9], p->framebuffer, d);
    }
    if (n < max) {
        ksnprintf(d, sizeof d, "%s", net_ready() ? net_info()->model : "none");
        put(&out[n++], &targets[10], net_ready(), d);
    }
    if (n < max) {
        bool smep_on = smep && (cr4 & (1ULL << 20)) != 0;
        if (smep && smap)
            ksnprintf(d, sizeof d, "SMEP and SMAP offered, SMEP %s",
                      smep_on ? "on" : "OFF");
        else if (p->has_smep || p->has_smap)
            ksnprintf(d, sizeof d, "%s offered%s", p->has_smep ? "SMEP" : "SMAP",
                      smep ? (smep_on ? ", CR4.SMEP on" : ", CR4.SMEP OFF") : "");
        else
            ksnprintf(d, sizeof d, "not offered by this CPU");
        put(&out[n++], &targets[11], smep && smap && smep_on, d);
    }
    return n;
}

bool baseline_meets(void) {
    baseline_result_t r[BASELINE_MAX_TARGETS];
    int n = baseline_measure(r, BASELINE_MAX_TARGETS);
    for (int i = 0; i < n; i++)
        if (r[i].required && !r[i].pass) return false;
    return true;
}

void baseline_summary(stream_t *out) {
    baseline_result_t r[BASELINE_MAX_TARGETS];
    int n = baseline_measure(r, BASELINE_MAX_TARGETS);
    int req = 0, req_pass = 0, opt = 0, opt_pass = 0;
    stream_printf(out, "Spiral hardware baseline (measured on this machine)\n");
    for (int i = 0; i < n; i++) {
        const char *tag;
        if (r[i].required) {
            req++;
            if (r[i].pass) req_pass++;
            tag = r[i].pass ? "\033[32mPASS\033[0m" : "\033[1;31mFAIL\033[0m";
        } else {
            opt++;
            if (r[i].pass) opt_pass++;
            tag = r[i].pass ? "\033[32mPASS\033[0m" : "\033[33mOPT \033[0m";
        }
        stream_printf(out, "  %s  %-12s %-24s %s\n", tag, r[i].id,
                      r[i].label, r[i].detail);
    }
    stream_printf(out, "  %d of %d required targets, %d of %d optional\n",
                  req_pass, req, opt_pass, opt);
    stream_printf(out, "  limits: %u MiB RAM, %u MiB disk, %u ms boot; "
                  "see docs/BASELINE.md and docs/IMPROVEMENTS.md\n",
                  BASELINE_RAM_LIMIT_MIB, BASELINE_DISK_LIMIT_MIB,
                  BASELINE_BOOT_LIMIT_MS);
}

void baseline_boot_line(void) {
    baseline_result_t r[BASELINE_MAX_TARGETS];
    int n = baseline_measure(r, BASELINE_MAX_TARGETS);
    int req = 0, req_pass = 0;
    for (int i = 0; i < n; i++) {
        if (!r[i].required) continue;
        req++;
        if (r[i].pass) req_pass++;
    }
    const char *who = req_pass == req ? "\033[32m[ ok ]\033[0m"
                                      : "\033[1;33m[warn]\033[0m";
    kprintf("%s baseline %d/%d required targets met (%lu ms, "
            "%lu MiB RAM, %s firmware)\n", who, req_pass, req,
            (unsigned long)boot_at_ms, (unsigned long)
            (bootinfo()->mem_total_bytes / (1024 * 1024)),
            platform_firmware());
}

int baseline_selftest(stream_t *out) {
    int fails = 0;
    int count = 0;
    const baseline_target_t *t = baseline_targets(&count);
    if (count == BASELINE_MAX_TARGETS && t) {
        stream_printf(out, "  test baseline targets %d\n", count);
    } else {
        stream_printf(out, "  test baseline targets bad count\n");
        fails++;
    }
    baseline_result_t r[BASELINE_MAX_TARGETS];
    int n = baseline_measure(r, BASELINE_MAX_TARGETS);
    bool ok = n == BASELINE_MAX_TARGETS;
    for (int i = 0; i < n; i++)
        if (r[i].required && !r[i].pass) ok = false;
    if (!ok) {
        stream_printf(out, "  baseline required targets failed on this machine\n");
        for (int i = 0; i < n; i++)
            if (r[i].required && !r[i].pass)
                stream_printf(out, "    %s: %s\n", r[i].id, r[i].detail);
        fails++;
    }
    if (!boot_at_ms || boot_at_ms > BASELINE_BOOT_LIMIT_MS) {
        stream_printf(out, "  baseline boot %lu ms (limit %u)\n",
                      (unsigned long)boot_at_ms, BASELINE_BOOT_LIMIT_MS);
        fails++;
    }
    return fails;
}
