/* Spiral - PCI enumeration through firmware configuration space
 *
 * Reads use ECAM when ACPI describes it and fall back to the legacy
 * 0xCF8/0xCFC pair otherwise.  A machine can have its Ethernet, SATA,
 * NVMe and display controllers on any bus; nothing here assumes the QEMU
 * pc layout.
 */
#include "pci.h"
#include "acpi.h"
#include "paging.h"

#define PCI_LEGACY_ADDR 0xCF8
#define PCI_LEGACY_DATA 0xCFC
#define PCI_ECAM_LIMIT  (256u * 1024u * 1024u)   /* 256 buses x 1 MiB */

static pci_dev_t devices[PCI_MAX_DEVICES];
static int device_count;
static volatile uint8_t *ecam;
static uint64_t ecam_base;
static uint8_t ecam_start, ecam_end;
static bool ecam_ready;

/* --------------------------------------------------------- config access */

static bool ecam_contains(uint8_t bus) {
    return ecam_ready && bus >= ecam_start && bus <= ecam_end;
}

static uint32_t cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) {
    if (ecam_contains(bus)) {
        uint64_t a = ((uint64_t)(bus - ecam_start) << 20) |
                     ((uint64_t)dev << 15) | ((uint64_t)fn << 12) |
                     (off & 0xFC);
        return *(volatile uint32_t *)(ecam + a);
    }
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)dev << 11) | ((uint32_t)fn << 8) |
                    (off & 0xFC);
    outl(PCI_LEGACY_ADDR, addr);
    return inl(PCI_LEGACY_DATA);
}

static void cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off,
                        uint32_t v) {
    if (ecam_contains(bus)) {
        uint64_t a = ((uint64_t)(bus - ecam_start) << 20) |
                     ((uint64_t)dev << 15) | ((uint64_t)fn << 12) |
                     (off & 0xFC);
        *(volatile uint32_t *)(ecam + a) = v;
        return;
    }
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)dev << 11) | ((uint32_t)fn << 8) |
                    (off & 0xFC);
    outl(PCI_LEGACY_ADDR, addr);
    outl(PCI_LEGACY_DATA, v);
}

uint32_t pci_cfg_read32(const pci_dev_t *d, uint16_t off) {
    return d ? cfg_read32(d->bus, d->dev, d->fn, off) : 0xFFFFFFFFu;
}

uint16_t pci_cfg_read16(const pci_dev_t *d, uint16_t off) {
    uint32_t v = pci_cfg_read32(d, off & ~0x3u);
    return (uint16_t)(v >> ((off & 2) * 8));
}

uint8_t pci_cfg_read8(const pci_dev_t *d, uint16_t off) {
    uint32_t v = pci_cfg_read32(d, off & ~0x3u);
    return (uint8_t)(v >> ((off & 3) * 8));
}

void pci_cfg_write32(const pci_dev_t *d, uint16_t off, uint32_t v) {
    if (d) cfg_write32(d->bus, d->dev, d->fn, off, v);
}

void pci_cfg_write16(const pci_dev_t *d, uint16_t off, uint16_t v) {
    if (!d) return;
    uint16_t aligned = (uint16_t)(off & ~0x3u);
    uint32_t cur = cfg_read32(d->bus, d->dev, d->fn, aligned);
    uint32_t shift = (uint32_t)((off & 2) * 8);
    cur = (cur & ~(0xFFFFu << shift)) | ((uint32_t)v << shift);
    cfg_write32(d->bus, d->dev, d->fn, aligned, cur);
}

void pci_enable(const pci_dev_t *d, bool io, bool mem, bool bus_master) {
    if (!d) return;
    uint16_t cmd = pci_cfg_read16(d, 0x04);
    if (io) cmd |= 0x1;
    if (mem) cmd |= 0x2;
    if (bus_master) cmd |= 0x4;
    pci_cfg_write16(d, 0x04, cmd);
}

/* ------------------------------------------------------------------- bars */

static uint64_t bar_size_of(uint8_t bus, uint8_t dev, uint8_t fn, int bar,
                            bool is_io, uint64_t *phys, bool *is_64) {
    uint16_t off = (uint16_t)(0x10 + bar * 4);
    uint32_t raw = cfg_read32(bus, dev, fn, off);
    uint64_t base = is_io ? (raw & ~0x3u) : (raw & ~0xFu);
    bool wide = false;

    if (!is_io && ((raw >> 1) & 3u) == 2u && bar < 5) {
        uint32_t high = cfg_read32(bus, dev, fn, (uint16_t)(off + 4));
        base |= (uint64_t)high << 32;
        wide = true;
    }

    cfg_write32(bus, dev, fn, off, 0xFFFFFFFFu);
    uint32_t low_mask = cfg_read32(bus, dev, fn, off);
    uint32_t high_mask = 0;
    if (wide) {
        cfg_write32(bus, dev, fn, (uint16_t)(off + 4), 0xFFFFFFFFu);
        high_mask = cfg_read32(bus, dev, fn, (uint16_t)(off + 4));
        cfg_write32(bus, dev, fn, (uint16_t)(off + 4), (uint32_t)(base >> 32));
    }
    cfg_write32(bus, dev, fn, off, raw);

    /* A 32-bit BAR's size is a 32-bit value: sign-extending its complement
     * into a uint64_t would turn 0xFFFF0000 into ~0xFFFF0000 + 1, i.e.
     * 0xFFFFFFFF00010000, and the window check would then refuse the map. */
    uint64_t size;
    if (wide) {
        uint64_t mask = ((uint64_t)low_mask | ((uint64_t)high_mask << 32)) &
                        (is_io ? ~0x3ULL : ~0xFULL);
        if (!mask) return 0;
        size = ~mask + 1;
    } else {
        uint32_t mask = low_mask & (is_io ? ~0x3u : ~0xFu);
        if (!mask) return 0;
        size = (uint32_t)(~mask + 1);
    }
    if (!is_io) size &= ~0xFULL;
    if (phys) *phys = base;
    if (is_64) *is_64 = wide;
    return size;
}

/* -------------------------------------------------------------- enumerate */

static void add_device(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t id) {
    if (device_count >= PCI_MAX_DEVICES) return;
    pci_dev_t *d = &devices[device_count++];
    memset(d, 0, sizeof *d);
    d->used = true;
    d->bus = bus;
    d->dev = dev;
    d->fn = fn;
    d->vendor = (uint16_t)(id & 0xFFFFu);
    d->device = (uint16_t)(id >> 16);
    d->revision = (uint8_t)cfg_read32(bus, dev, fn, 0x08);
    uint32_t cls = cfg_read32(bus, dev, fn, 0x08);
    d->class_code = (uint8_t)(cls >> 24);
    d->subclass = (uint8_t)(cls >> 16);
    d->prog_if = (uint8_t)(cls >> 8);
    d->header_type = (uint8_t)cfg_read32(bus, dev, fn, 0x0C);
    d->irq = (uint8_t)cfg_read32(bus, dev, fn, 0x3C);

    for (int i = 0; i < 6; i++) {
        uint32_t raw = cfg_read32(bus, dev, fn, (uint16_t)(0x10 + i * 4));
        d->bar_raw[i] = raw;
        if (!raw) continue;
        bool io = (raw & 1u) != 0;
        d->bar_io[i] = io;
        uint64_t phys = 0;
        bool wide = false;
        uint64_t size = bar_size_of(bus, dev, fn, i, io, &phys, &wide);
        d->bar_phys[i] = phys;
        d->bar_size[i] = size;
        if (wide) i++;    /* the upper half of a 64-bit BAR is not a BAR */
    }
}

void pci_init(void) {
    memset(devices, 0, sizeof devices);
    device_count = 0;
    ecam = NULL;
    ecam_ready = false;

    const acpi_info_t *a = acpi_info();
    if (a->ecam) {
        uint64_t size = ((uint64_t)(a->ecam_end_bus - a->ecam_start_bus) + 1) << 20;
        if (size && size <= PCI_ECAM_LIMIT) {
            ecam = paging_map(a->ecam_base, (size_t)size);
            if (ecam) {
                ecam_ready = true;
                ecam_base = a->ecam_base;
                ecam_start = a->ecam_start_bus;
                ecam_end = a->ecam_end_bus;
            }
        }
    }

    /* MCFG declares which buses exist.  On a machine whose firmware owns
     * only bus 0 (or a small range), walking all 256 makes boot wait for
     * 8 Ki config reads that can only miss; use the declared range and
     * keep the full scan for firmware without MCFG. */
    uint32_t first = 0, last = 255;
    if (ecam_ready) {
        first = ecam_start;
        last = ecam_end;
    }
    for (uint32_t bus = first; bus <= last; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            uint32_t id0 = cfg_read32((uint8_t)bus, dev, 0, 0);
            if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
            /* A present function 0 means the slot is populated.  Do not trust
             * the multi-function bit alone: some LPC bridges advertise a
             * single function while SATA/USB sit in functions 1-7, which hid
             * the q35 AHCI controller from the scan. */
            add_device((uint8_t)bus, dev, 0, id0);
            for (uint8_t fn = 1; fn < 8; fn++) {
                uint32_t id = cfg_read32((uint8_t)bus, dev, fn, 0);
                if ((id & 0xFFFFu) == 0xFFFFu) continue;
                add_device((uint8_t)bus, dev, fn, id);
            }
        }
    }
    (void)ecam_base;
}

int pci_count(void) { return device_count; }

const pci_dev_t *pci_at(int index) {
    if (index < 0 || index >= device_count) return NULL;
    return &devices[index];
}

const pci_dev_t *pci_find_class(uint8_t cls, uint8_t sub, uint8_t prog_if, int nth) {
    int seen = 0;
    for (int i = 0; i < device_count; i++) {
        const pci_dev_t *d = &devices[i];
        if (d->class_code != cls || d->subclass != sub) continue;
        if (prog_if != 0xFF && d->prog_if != prog_if) continue;
        if (seen++ == nth) return d;
    }
    return NULL;
}

const pci_dev_t *pci_find_id(uint16_t vendor, uint16_t device, int nth) {
    int seen = 0;
    for (int i = 0; i < device_count; i++) {
        const pci_dev_t *d = &devices[i];
        if (d->vendor != vendor || d->device != device) continue;
        if (seen++ == nth) return d;
    }
    return NULL;
}

static const char *class_name(uint8_t c, uint8_t s) {
    if (c == 0x01 && s == 0x01) return "IDE";
    if (c == 0x01 && s == 0x06) return "SATA/AHCI";
    if (c == 0x01 && s == 0x08) return "NVMe";
    if (c == 0x02 && s == 0x00) return "Ethernet";
    if (c == 0x03) return "Display";
    if (c == 0x0C && s == 0x03) return "USB";
    if (c == 0x04) return "Multimedia";
    if (c == 0x06) return "Bridge";
    return "Device";
}

void pci_summary(stream_t *out) {
    stream_printf(out, "pci: %d device%s via %s configuration space\n",
                  device_count, device_count == 1 ? "" : "s",
                  ecam_ready ? "ECAM" : "legacy");
    for (int i = 0; i < device_count; i++) {
        const pci_dev_t *d = &devices[i];
        stream_printf(out, "  %02x:%02x.%x  %04x:%04x  %-10s irq %u\n",
                      d->bus, d->dev, d->fn, d->vendor, d->device,
                      class_name(d->class_code, d->subclass), d->irq);
        for (int b = 0; b < 6; b++) {
            if (!d->bar_raw[b]) continue;
            if (b && d->bar_io[b - 1]) continue;
            stream_printf(out, "    bar%d %s %08lx size %lu\n", b,
                          d->bar_io[b] ? "io " : "mem",
                          (unsigned long)d->bar_phys[b],
                          (unsigned long)d->bar_size[b]);
        }
    }
}
