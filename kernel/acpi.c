/* Spiral - ACPI table discovery and the few registers the kernel needs
 *
 * No interpreter: a checksum-validated walk of the RSDT/XSDT, then FADT for
 * power/reset, MADT for the interrupt controllers, MCFG for PCIe ECAM and
 * HPET for the timer.  A table that fails its checksum is skipped with a
 * warning; it is never trusted.
 */
#include "acpi.h"
#include "bootinfo.h"
#include "paging.h"

#define ACPI_MAX_TABLE_BYTES (2u * 1024u * 1024u)

static acpi_info_t ac;

static inline uint8_t  rd8p(const uint8_t *p, uint32_t o)  { return p[o]; }
static inline uint16_t rd16p(const uint8_t *p, uint32_t o) {
    uint16_t v; memcpy(&v, p + o, sizeof v); return v;
}
static inline uint32_t rd32p(const uint8_t *p, uint32_t o) {
    uint32_t v; memcpy(&v, p + o, sizeof v); return v;
}
static inline uint64_t rd64p(const uint8_t *p, uint32_t o) {
    uint64_t v; memcpy(&v, p + o, sizeof v); return v;
}

static bool checksum_ok(const uint8_t *p, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++) sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

static const uint8_t *map_rsdp(uint64_t phys) {
    const uint8_t *p = paging_map(phys, 36);
    if (!p) return NULL;
    if (memcmp(p, "RSD PTR ", 8)) return NULL;
    uint8_t revision = p[15];
    uint32_t length = revision >= 2 ? rd32p(p, 20) : 20;
    if (length < 20 || length > 64) return NULL;
    if (!checksum_ok(p, 20)) return NULL;
    if (revision >= 2) {
        if (length < 36 || !checksum_ok(p, 36)) return NULL;
    }
    return p;
}

/* Every signed table is mapped through the paging window and checked before
 * its fields are used. */
static const uint8_t *map_table(uint64_t phys, uint32_t *length) {
    /* Firmware tables live in 52-bit physical memory; anything above that
     * has reserved address bits and would install an invalid page-table
     * entry, so it is rejected before it is mapped. */
    if (!phys || (phys >> 52)) return NULL;
    const uint8_t *hdr = paging_map(phys, 36);
    if (!hdr) return NULL;
    uint32_t len = rd32p(hdr, 4);
    if (len < 36 || len > ACPI_MAX_TABLE_BYTES) return NULL;
    const uint8_t *t = paging_map(phys, len);
    if (!t) return NULL;
    if (!checksum_ok(t, len)) return NULL;
    if (length) *length = len;
    return t;
}

static uint64_t rsdp_find(void) {
    /* The RSDP lives in the first 1 KiB of the EBDA, or in the BIOS read-only
     * area between 0xE0000 and 0xFFFFF.  Both are inside the bootstrap
     * identity map. */
    uint32_t ebda = (uint32_t)rd16p((const uint8_t *)(uintptr_t)0x40E, 0) << 4;
    if (ebda >= 0x400 && ebda < 0xA0000) {
        for (uint64_t p = ebda; p < ebda + 1024; p += 16)
            if (map_rsdp(p)) return p;
    }
    for (uint64_t p = 0xE0000; p < 0x100000; p += 16)
        if (map_rsdp(p)) return p;
    return 0;
}

static void parse_fadt(const uint8_t *t, uint32_t len) {
    if (len < 0x5D) return;
    ac.fadt = true;
    /* FADT register blocks are 4-byte fields; only the low 16 bits are the
     * system I/O port. */
    ac.pm1a_cnt = (uint16_t)rd32p(t, 0x40);
    ac.pm1b_cnt = (uint16_t)rd32p(t, 0x44);
    ac.pm1_cnt_len = rd8p(t, 0x59);

    /* The extended fields (reset register, X_DSDT) exist only from ACPI 2.0.
     * A revision-1 FADT ends before them; reading anyway returns whatever
     * follows the table, which on one machine was 0x2001000000000f -- a
     * reserved-bit address that cannot be mapped. */
    uint8_t fadt_revision = rd8p(t, 8);
    if (fadt_revision >= 2 && len >= 0x88) {
        /* Generic Address Structure: space, width, offset, access, then the
         * 8-byte address at 0x78 (0x74 + 4), not 0x79. */
        uint64_t reset_addr = rd64p(t, 0x78);
        uint8_t space = rd8p(t, 0x74);
        uint8_t width = rd8p(t, 0x74 + 1);
        uint8_t value = rd8p(t, 0x80);
        if (width && reset_addr && reset_addr <= 0xFFFF && space == 1) {
            ac.reset = true;
            ac.reset_is_io = true;
            ac.reset_port = (uint16_t)reset_addr;
            ac.reset_value = value;
        }
    }

    /* The S5 sleep type lives in the DSDT as `Name(_S5_, Package(){..})`.
     * The AML search below only reads the package constants; there is no
     * interpreter and no code execution. */
    uint64_t dsdt = rd32p(t, 0x28);
    if (fadt_revision >= 2 && len >= 0x94) {
        uint64_t x = rd64p(t, 0x8C);
        if (x && !(x >> 48)) dsdt = x;
    }
    uint32_t dlen = 0;
    const uint8_t *d = map_table(dsdt, &dlen);
    if (!d) return;

    for (uint32_t i = 0; i + 8 < dlen; i++) {
        if (memcmp(d + i, "_S5_", 4)) continue;
        uint32_t p = i + 4;
        if (rd8p(d, p) != 0x12) continue;    /* PackageOp */
        uint8_t pkglen = rd8p(d, p + 1);
        p += 2;
        uint32_t extra = pkglen >> 6;
        if (extra > 3) break;
        p += extra;                            /* skip the length bytes */
        uint8_t count = rd8p(d, p++);
        if (!count) break;

        uint8_t value = 0;
        bool have = false;
        uint8_t b = rd8p(d, p);
        if (b == 0x0A) { value = rd8p(d, p + 1); have = true; }
        else if (b <= 0x0F) { value = b; have = true; }
        if (!have) continue;

        ac.s5_type = (uint8_t)(value & 7);
        ac.s5_known = true;
        return;
    }
}

static void parse_madt(const uint8_t *t, uint32_t len) {
    ac.madt = true;
    if (len >= 40) ac.lapic_base = rd32p(t, 36);
    uint32_t off = 44;
    while (off + 2 <= len) {
        uint8_t type = rd8p(t, off);
        uint8_t elen = rd8p(t, off + 1);
        if (elen < 2 || off + elen > len) break;
        if (type == 0 && elen >= 8) {
            /* Processor Local APIC: byte 3 is the APIC id, bits 0-1 of the
             * flags say whether the processor is usable.  Disabled entries
             * are skipped, so the count is the one the machine offers. */
            uint8_t id = rd8p(t, off + 3);
            uint32_t flags = rd32p(t, off + 4);
            if (!(flags & 1)) continue;   /* disabled processor */
            if (ac.cpus < 16) ac.cpu_apic_id[ac.cpus] = id;
            ac.cpus++;
        }
        if (type == 1 && elen >= 12 && ac.ioapics < 4) {
            ac.ioapic_addr[ac.ioapics] = rd32p(t, off + 4);
            ac.ioapic_gsi[ac.ioapics] = rd32p(t, off + 8);
            ac.ioapics++;
        }
        off += elen;
    }
}

static void parse_mcfg(const uint8_t *t, uint32_t len) {
    if (len < 60) return;
    uint32_t off = 44;
    while (off + 16 <= len) {
        uint64_t base = rd64p(t, off);
        uint16_t segment = rd16p(t, off + 8);
        uint8_t start = rd8p(t, off + 10);
        uint8_t end = rd8p(t, off + 11);
        if (base && start <= end && segment == 0) {
            ac.ecam = true;
            ac.ecam_base = base;
            ac.ecam_start_bus = start;
            ac.ecam_end_bus = end;
            return;
        }
        off += 16;
    }
}

static void parse_hpet(const uint8_t *t, uint32_t len) {
    if (len < 52) return;
    uint64_t base = rd64p(t, 40);
    if (!base) return;
    ac.hpet = true;
    ac.hpet_base = base;
}

static void dispatch(const uint8_t *t, uint32_t len) {
    if (!memcmp(t, "FACP", 4)) parse_fadt(t, len);
    else if (!memcmp(t, "APIC", 4)) parse_madt(t, len);
    else if (!memcmp(t, "MCFG", 4)) parse_mcfg(t, len);
    else if (!memcmp(t, "HPET", 4)) parse_hpet(t, len);
}

void acpi_init(void) {
    memset(&ac, 0, sizeof ac);

    /* The Multiboot 2 ACPI tags embed a copy of the RSDP the firmware
     * actually used (including UEFI, where there is no legacy scan area).
     * Fall back to the EBDA/BIOS scan for Multiboot 1 and older loaders. */
    const bootinfo_t *b = bootinfo();
    const uint8_t *rsdp = NULL;
    uint64_t rsdp_phys = 0;
    if (b->acpi_rsdp_valid && b->acpi_rsdp_len >= 20 &&
        !memcmp(b->acpi_rsdp, "RSD PTR ", 8) &&
        checksum_ok(b->acpi_rsdp, 20) &&
        (b->acpi_rsdp_len < 36 || checksum_ok(b->acpi_rsdp, 36)))
        rsdp = b->acpi_rsdp;
    if (!rsdp) {
        /* A supplied copy can be stale; the legacy scan is the documented
         * fallback, not a QEMU-only path. */
        rsdp_phys = rsdp_find();
        rsdp = rsdp_phys ? map_rsdp(rsdp_phys) : NULL;
    }
    if (!rsdp) return;

    ac.present = true;
    ac.revision = rsdp[15];
    memcpy(ac.oem_id, rsdp + 9, 6);
    ac.oem_id[6] = 0;

    uint64_t rsdt = rd32p(rsdp, 16);
    uint64_t xsdt = ac.revision >= 2 ? rd64p(rsdp, 24) : 0;

    uint32_t len = 0;
    const uint8_t *root = NULL;
    bool wide = false;
    if (xsdt) {
        root = map_table(xsdt, &len);
        wide = root != NULL;
        ac.xsdt = wide;
    }
    if (!root && rsdt) root = map_table(rsdt, &len);
    if (!root) {
        kprintf("\033[1;33m[warn]\033[0m ACPI: RSDP at %08lx, no valid RSDT/XSDT\n",
                (unsigned long)rsdp_phys);
        return;
    }

    uint32_t entry = wide ? 8 : 4;
    uint32_t count = (len - 36) / entry;
    if (count > 64) count = 64;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t phys = wide ? rd64p(root, 36 + i * 8)
                             : (uint64_t)rd32p(root, 36 + i * 4);
        uint32_t tlen = 0;
        const uint8_t *t = map_table(phys, &tlen);
        if (!t) continue;
        ac.tables++;
        dispatch(t, tlen);
    }
}

const acpi_info_t *acpi_info(void) { return &ac; }

void acpi_summary(stream_t *out) {
    if (!ac.present) {
        stream_printf(out, "acpi: no RSDP (firmware tables not available)\n");
        return;
    }
    stream_printf(out, "acpi: rev %u, %s, %u tables, oem %s\n",
                  ac.revision, ac.xsdt ? "XSDT" : "RSDT", ac.tables, ac.oem_id);
    if (ac.fadt)
        stream_printf(out, "  power   pm1a %04x, pm1b %04x, reset %s\n",
                      ac.pm1a_cnt, ac.pm1b_cnt,
                      ac.reset ? "FADT register" : "not exposed");
    if (ac.madt)
        stream_printf(out, "  apic    lapic %08x, %d CPU%s, %d IOAPIC%s, %s\n",
                      ac.lapic_base, ac.cpus, ac.cpus == 1 ? "" : "s",
                      ac.ioapics, ac.ioapics == 1 ? "" : "s",
                      "routed by the PIC at boot");
    if (ac.ecam)
        stream_printf(out, "  ecam    %08lx, bus %u..%u\n",
                      (unsigned long)ac.ecam_base, ac.ecam_start_bus, ac.ecam_end_bus);
    if (ac.hpet)
        stream_printf(out, "  hpet    %08lx, PIT is the tick source\n",
                      (unsigned long)ac.hpet_base);
    if (!ac.fadt || !ac.pm1a_cnt)
        stream_printf(out, "  power   no ACPI power register found\n");
}

void acpi_poweroff(void) {
    if (ac.present && ac.fadt && ac.pm1a_cnt) {
        uint8_t type = ac.s5_known ? ac.s5_type : 5;
        uint16_t value = (uint16_t)((1u << 13) | ((uint16_t)type << 10));
        outw(ac.pm1a_cnt, value);
        if (ac.pm1b_cnt) outw(ac.pm1b_cnt, value);
        for (volatile uint32_t i = 0; i < 2000000; i++) io_wait();
    }
    arch_halt_forever();
}

bool acpi_reboot(void) {
    if (!ac.present || !ac.fadt) return false;
    if (!ac.reset || !ac.reset_is_io) return false;
    outb(ac.reset_port, ac.reset_value);
    for (volatile uint32_t i = 0; i < 2000000; i++) io_wait();
    /* Returning means the write did not reset the machine.  The caller must
     * continue to the chipset/8042 fallbacks rather than halting here. */
    return false;
}
