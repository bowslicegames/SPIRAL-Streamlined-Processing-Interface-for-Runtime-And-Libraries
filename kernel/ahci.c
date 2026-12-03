/* Spiral - Serial ATA (AHCI) disk driver, polled
 *
 * The controller is a PCI device (class 01/06/01).  Its register block is
 * mapped through the paging window, one command slot is used and every
 * command is polled through PxCI/PxIS; no interrupt is required, so the
 * disk works with interrupts off and on firmware that did not route IRQ 14/15.
 *
 * DMA buffers are the kernel's identity-mapped pages, so a virtual address
 * is a physical address here.  Bounce pages keep every transfer 4 KiB
 * aligned and inside one page, which the PRDT requires.
 */
#include "ahci.h"
#include "block.h"
#include "pci.h"
#include "paging.h"

#define AHCI_CAP     0x00
#define AHCI_GHC     0x04
#define AHCI_IS      0x08
#define AHCI_PI      0x0C
#define AHCI_VS      0x10

#define PORT_BASE    0x100
#define PORT_STRIDE  0x80

#define PX_CLB    0x00
#define PX_CLBU   0x04
#define PX_FB     0x08
#define PX_FBU    0x0C
#define PX_IS     0x10
#define PX_IE     0x14
#define PX_CMD    0x18
#define PX_TFD    0x20
#define PX_SIG    0x24
#define PX_SSTS   0x28
#define PX_SCTL   0x2C
#define PX_SERR   0x30
#define PX_CI     0x38

#define GHC_HR  (1u << 0)
#define GHC_AE  (1u << 31)

#define CMD_ST  (1u << 0)
#define CMD_SUD (1u << 1)
#define CMD_POD (1u << 2)
#define CMD_FRE (1u << 4)
#define CMD_FR  (1u << 14)
#define CMD_CR  (1u << 15)

#define SIG_ATA 0x00000101u

typedef struct {
    volatile uint32_t *hba;
    int      port;
    uint32_t *clb;
    uint32_t *fis;
    uint32_t *ct;
    uint8_t  model[44];
    uint64_t sectors;
    bool     ready;
    int      block;
    char     name[16];
    uint8_t  bus, dev, fn;
    uint64_t reads, writes;
} ahci_port_t;

static volatile uint32_t *hba;
static uint32_t *cmd_table;
static uint32_t *cmd_bounce;    /* 4 KiB, physical = virtual */
static ahci_port_t ports[4];
static int port_count;

static inline uint32_t ar(uint32_t off) { return *(volatile uint32_t *)((uint8_t *)hba + off); }
static inline void aw(uint32_t off, uint32_t v) { *(volatile uint32_t *)((uint8_t *)hba + off) = v; }

static uint32_t *port_reg(ahci_port_t *p, uint32_t off) {
    return (uint32_t *)((uint8_t *)hba + PORT_BASE + PORT_STRIDE * (uint32_t)p->port + off);
}
static inline uint32_t pr(ahci_port_t *p, uint32_t off) { return *port_reg(p, off); }
static inline void pw(ahci_port_t *p, uint32_t off, uint32_t v) { *port_reg(p, off) = v; }

static bool wait_clear(ahci_port_t *p, uint32_t off, uint32_t mask) {
    for (uint32_t i = 0; i < 20000; i++) {
        if (!(pr(p, off) & mask)) return true;
        arch_sleep_ms(1);
    }
    return false;
}

static bool port_stop(ahci_port_t *p) {
    uint32_t cmd = pr(p, PX_CMD);
    cmd &= ~CMD_ST;
    pw(p, PX_CMD, cmd);
    if (!wait_clear(p, PX_CMD, CMD_CR)) return false;
    cmd &= ~CMD_FRE;
    pw(p, PX_CMD, cmd);
    return wait_clear(p, PX_CMD, CMD_FR);
}

static bool port_start(ahci_port_t *p) {
    pw(p, PX_CMD, pr(p, PX_CMD) | CMD_FRE);
    pw(p, PX_CMD, pr(p, PX_CMD) | CMD_ST);
    /* CR is set by the HBA while the command engine runs; it clears only
     * when ST is cleared again. */
    return (pr(p, PX_CMD) & CMD_ST) != 0;
}

/* ------------------------------------------------------------------ command */

static bool ahci_command(ahci_port_t *p, uint8_t command, uint64_t lba,
                         uint32_t count, void *buf, uint32_t bytes,
                         bool write) {
    if (!p->ready) return false;
    if (pr(p, PX_CI) & 1u) return false;      /* slot 0 still busy */

    uint64_t buf_phys = (uint64_t)(uintptr_t)buf;

    /* Command header for slot 0. */
    uint32_t *hdr = p->clb;
    memset(hdr, 0, 32);
    hdr[0] = 5u | (1u << 16);                 /* CFL = 5 dwords, PRDTL = 1 */
    if (write) hdr[0] |= (1u << 6);
    hdr[2] = (uint32_t)(uint64_t)(uintptr_t)p->ct;
    hdr[3] = (uint32_t)((uint64_t)(uintptr_t)p->ct >> 32);

    /* Register H2D FIS lives in the command table's CFIS area (offset 0),
     * not in the FIS receive area. */
    uint8_t *f = (uint8_t *)p->ct;
    memset(f, 0, 0x80);
    f[0] = 0x27;
    f[1] = 0x80;
    f[2] = command;
    f[3] = 0;
    f[4] = (uint8_t)lba;
    f[5] = (uint8_t)(lba >> 8);
    f[6] = (uint8_t)(lba >> 16);
    f[7] = 0x40;                              /* LBA mode */
    f[8] = (uint8_t)(lba >> 24);
    f[9] = (uint8_t)(lba >> 32);
    f[10] = (uint8_t)(lba >> 40);
    f[12] = (uint8_t)count;
    f[13] = (uint8_t)(count >> 8);

    /* PRDT entry in the command table (offset 0x80). */
    uint64_t *prdt = (uint64_t *)((uint8_t *)cmd_table + 0x80);
    prdt[0] = buf_phys;
    /* PRDT entry: 8-byte DBA, 4 reserved bytes, then the byte count at
     * offset 0x0C (bit 31 is the interrupt flag). */
    uint32_t *dbc = (uint32_t *)((uint8_t *)cmd_table + 0x8C);
    *dbc = bytes ? bytes - 1 : 0;

    /* FIS receive area must already be set; clear status and issue. */
    pw(p, PX_IS, 0xFFFFFFFFu);
    __asm__ volatile("sfence" ::: "memory");
    pw(p, PX_CI, 1u);

    for (uint32_t spin = 0; spin < 4000000; spin++) {
        if (!(pr(p, PX_CI) & 1u)) {
            uint32_t is = pr(p, PX_IS);
            uint32_t tfd = pr(p, PX_TFD);
            pw(p, PX_IS, is);
            return !(tfd & 0x01u) && !(is & (1u << 30));
        }
        cpu_relax();
    }
    uint32_t cmd = pr(p, PX_CMD);
    cmd &= ~CMD_ST;
    pw(p, PX_CMD, cmd);
    (void)wait_clear(p, PX_CMD, CMD_CR);
    pw(p, PX_CMD, cmd | CMD_ST);
    return false;
}

/* One 4 KiB block through the bounce page. */
static bool ahci_xfer(ahci_port_t *p, uint64_t lba, uint32_t sectors,
                      void *buf, bool write) {
    uint8_t *data = buf;
    uint8_t *bounce = (uint8_t *)cmd_bounce;

    while (sectors) {
        uint32_t n = sectors > 8 ? 8 : sectors;
        uint32_t bytes = n * BLOCK_SECTOR;
        if (write) memcpy(bounce, data, bytes);
        if (!ahci_command(p, write ? 0x35 : 0x25, lba, n, bounce, bytes, write))
            return false;
        if (!write) memcpy(data, bounce, bytes);
        data += bytes;
        lba += n;
        sectors -= n;
    }
    return true;
}

static bool ahci_read_op(block_dev_t *b, uint64_t lba, uint32_t count, void *buf) {
    ahci_port_t *p = b->priv;
    bool ok = p && p->ready && ahci_xfer(p, lba, count, buf, false);
    if (ok) p->reads++;
    return ok;
}

static bool ahci_write_op(block_dev_t *b, uint64_t lba, uint32_t count,
                          const void *buf) {
    ahci_port_t *p = b->priv;
    bool ok = p && p->ready && ahci_xfer(p, lba, count, (void *)buf, true);
    if (ok) p->writes++;
    return ok;
}

static bool ahci_flush_op(block_dev_t *b) {
    ahci_port_t *p = b->priv;
    if (!p || !p->ready) return false;
    return ahci_command(p, 0xEA, 0, 0, cmd_bounce, 0, false);
}

/* ------------------------------------------------------------------- probe */

static bool port_identify(ahci_port_t *p) {
    uint8_t *id = (uint8_t *)cmd_bounce;
    memset(id, 0, 512);
    bool cmd_ok = ahci_command(p, 0xEC, 0, 1, id, 512, false);
    if (!cmd_ok) return false;
    if (!id[0]) return false;

    int o = 0;
    for (int w = 27; w <= 46; w++) {
        p->model[o++] = id[w * 2 + 1];
        p->model[o++] = id[w * 2];
    }
    p->model[o] = 0;
    while (o > 0 && (p->model[o - 1] == ' ' || p->model[o - 1] == 0))
        p->model[--o] = 0;

    /* IDENTIFY words are 16-bit and little-endian in memory; byte 2*w is
     * the low half of word w. */
    uint64_t sectors = (uint64_t)(id[200] | (id[201] << 8)) |
                       ((uint64_t)(id[202] | (id[203] << 8)) << 16) |
                       ((uint64_t)(id[204] | (id[205] << 8)) << 32) |
                       ((uint64_t)(id[206] | (id[207] << 8)) << 48);
    uint64_t fallback = (uint64_t)(id[120] | (id[121] << 8)) |
                        ((uint64_t)(id[122] | (id[123] << 8)) << 16);
    if (!sectors) sectors = fallback;
    if (!sectors) return false;

    uint32_t log_size = (uint32_t)(id[212] | (id[213] << 8)) & 0x0F;
    uint32_t sector_size = 1u << (log_size + 9);
    if (sector_size != 512) {
        kprintf("\033[1;33m[warn]\033[0m AHCI %s: %u-byte logical sectors "
                "not supported, disk skipped\n", p->model, sector_size);
        return false;
    }

    p->sectors = sectors;
    p->ready = true;
    return true;
}

static void register_port(ahci_port_t *p, uint8_t bus, uint8_t dev,
                          uint8_t fn) {
    int index = port_count;
    if (index >= (int)ARRAY_LEN(ports)) return;
    /* The registry keeps a pointer, so the driver state must live in the
     * static array rather than in the probe's stack frame. */
    ahci_port_t *slot = &ports[index];
    *slot = *p;
    ksnprintf(slot->name, sizeof slot->name, "sd%c", (char)('a' + index));
    slot->block = block_register("ahci", slot->name, (const char *)slot->model, bus, dev, fn,
                                 false, true, slot->sectors, 512, slot,
                                 ahci_read_op, ahci_write_op, ahci_flush_op);
    if (slot->block < 0) return;
    port_count++;
}

void ahci_probe(void) {
    const pci_dev_t *d = pci_find_class(0x01, 0x06, 0x01, 0);
    if (!d) return;
    if (d->bar_size[5] < 0x1100 || d->bar_io[5] || !d->bar_phys[5]) {
        kprintf("[ .. ] AHCI: BAR5 missing or too small\n");
        return;
    }

    hba = paging_map(d->bar_phys[5], 0x2000);
    if (!hba) {
        kprintf("[warn] AHCI: cannot map the register block\n");
        return;
    }
    pci_enable(d, false, true, true);

    uint32_t cap = ar(AHCI_CAP);
    uint32_t slots = (cap & 0x1Fu) + 1;
    if (!slots) return;

    aw(AHCI_GHC, ar(AHCI_GHC) | GHC_AE);
    aw(AHCI_GHC, ar(AHCI_GHC) | GHC_HR);
    for (uint32_t i = 0; i < 1000000 && (ar(AHCI_GHC) & GHC_HR); i++)
        cpu_relax();
    aw(AHCI_GHC, ar(AHCI_GHC) | GHC_AE);
    aw(AHCI_GHC, ar(AHCI_GHC) & ~(1u << 1));   /* GHC.IE = 0: polled */

    uint32_t implemented = ar(AHCI_PI);
    if (!implemented) {
        kprintf("[ .. ] AHCI: no implemented ports\n");
        return;
    }

    cmd_table = page_alloc();
    if (!cmd_table) return;
    memset(cmd_table, 0, PAGE_SIZE);
    cmd_bounce = page_alloc();
    if (!cmd_bounce) return;
    memset(cmd_bounce, 0, PAGE_SIZE);

    port_count = 0;
    for (int port = 0; port < 32 && port_count < 4; port++) {
        if (!(implemented & (1u << port))) continue;
        ahci_port_t p;
        memset(&p, 0, sizeof p);
        p.hba = hba;
        p.port = port;
        p.bus = d->bus;
        p.dev = d->dev;
        p.fn = d->fn;

        uint32_t ssts = pr(&p, PX_SSTS);
        if ((ssts & 0x0F) != 3) continue;

        /* The signature register is only valid after a COMRESET; firmware
         * leaves it at 0xffffffff until the port has been brought up. */
        uint32_t sctl = pr(&p, PX_SCTL);
        pw(&p, PX_SCTL, (sctl & ~0xFu) | 1u);   /* DET = 1: COMRESET */
        arch_sleep_ms(2);
        pw(&p, PX_SCTL, sctl & ~0xFu);          /* DET = 0: normal */
        for (int w = 0; w < 500; w++) {
            ssts = pr(&p, PX_SSTS);
            if ((ssts & 0x0F) == 3 && ((ssts >> 8) & 0x0F) == 1) break;
            arch_sleep_ms(1);
        }
        uint32_t det = ssts & 0x0F;
        uint32_t ipm = (ssts >> 8) & 0x0F;
        uint32_t sig = pr(&p, PX_SIG);
        if (det != 3 || ipm != 1) continue;
        /* Some firmware and emulated controllers leave SIG at 0xffffffff
         * even with a usable ATA disk; IDENTIFY below is the real check. */
        if (sig != SIG_ATA && sig != 0xFFFFFFFFu) continue;

        p.clb = page_alloc();
        p.fis = page_alloc();
        if (!p.clb || !p.fis) {
            if (p.clb) page_free(p.clb);
            if (p.fis) page_free(p.fis);
            continue;
        }
        memset(p.clb, 0, PAGE_SIZE);
        memset(p.fis, 0, PAGE_SIZE);

        p.ct = cmd_table;
        bool stopped = port_stop(&p);
        if (!stopped) continue;
        pw(&p, PX_CLB, (uint32_t)(uint64_t)(uintptr_t)p.clb);
        pw(&p, PX_CLBU, (uint32_t)((uint64_t)(uintptr_t)p.clb >> 32));
        pw(&p, PX_FB, (uint32_t)(uint64_t)(uintptr_t)p.fis);
        pw(&p, PX_FBU, (uint32_t)((uint64_t)(uintptr_t)p.fis >> 32));
        pw(&p, PX_SERR, 0xFFFFFFFFu);
        pw(&p, PX_IS, 0xFFFFFFFFu);
        bool started = port_start(&p);
        if (!started) continue;
        p.ready = true;                 /* the port can accept commands now */

        bool identified = port_identify(&p);
        if (!identified) continue;
        register_port(&p, d->bus, d->dev, d->fn);
    }

    if (!port_count)
        kprintf("[ .. ] AHCI: controller at %02x:%02x.%x, no SATA disk\n",
                d->bus, d->dev, d->fn);
    else
        kprintf("\033[32m[ ok ]\033[0m AHCI: %d SATA disk%s at %02x:%02x.%x\n",
                port_count, port_count == 1 ? "" : "s", d->bus, d->dev, d->fn);
}
