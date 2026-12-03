/* Spiral - IDE/ATA disk driver (PIO, polled)
 *
 * The controller is found on PCI (class 01/01) and driven through its own
 * BARs when the firmware put it in native mode, or through the legacy
 * 0x1F0/0x3F6 and 0x170/0x376 pairs otherwise.  All four drives are
 * probed: primary/secondary channel, master/slave.  There is no IRQ14
 * handler: every command is polled, so a disk works with interrupts off and
 * in a machine where the IRQ line is not routed.
 */
#include "ata.h"
#include "block.h"
#include "pci.h"

/* One PIO transfer per 512-byte sector instead of 256 separate port reads:
 * under KVM each port access is a VM exit, and a populated disk made boots
 * miss the 3000 ms baseline when every word exited.  The controller's data
 * register is byte-stream-like: rep insw/outsw have exactly inw/outw's
 * little-endian memory layout. */
static inline void ata_pio_read(uint16_t port, void *dst, unsigned words) {
    __asm__ volatile("rep insw"
                     : "+D"(dst), "+c"(words)
                     : "d"(port)
                     : "memory");
}

static inline void ata_pio_write(uint16_t port, const void *src, unsigned words) {
    __asm__ volatile("rep outsw"
                     : "+S"(src), "+c"(words)
                     : "d"(port)
                     : "memory");
}

#define ATA_DATA      0
#define ATA_ERR       1
#define ATA_FEATURES  1
#define ATA_SECCOUNT  2
#define ATA_LBA0      3
#define ATA_LBA1      4
#define ATA_LBA2      5
#define ATA_DRIVE     6
#define ATA_STATUS    7
#define ATA_COMMAND   7

#define ATA_SR_BSY  0x80
#define ATA_SR_DRDY 0x40
#define ATA_SR_DF   0x20
#define ATA_SR_DRQ  0x08
#define ATA_SR_ERR  0x01

#define ATA_CMD_READ      0x20
#define ATA_CMD_WRITE     0x30
#define ATA_CMD_READ48    0x24
#define ATA_CMD_WRITE48   0x34
#define ATA_CMD_FLUSH     0xE7
#define ATA_CMD_IDENTIFY  0xEC

typedef struct {
    uint16_t io, ctrl;
    bool     present;
    bool     lba48;
    uint32_t sectors;
    char     model[44];
    uint8_t  bus, dev, fn;
    int      slave;
    int      block;
} ide_drive_t;

static ide_drive_t drives[4];
static int drive_count;

static void ide_delay(void) {
    for (int i = 0; i < 4; i++) (void)inb(0x3F6);
}

/* Poll until BSY is clear.  A floating bus (0xFF) or an empty channel (0x00)
 * ends the probe immediately instead of spinning for the whole timeout. */
static bool ide_wait(const ide_drive_t *d, uint8_t ready_mask, bool want_drq) {
    for (int i = 0; i < 4000000; i++) {
        uint8_t st = inb(d->io + ATA_STATUS);
        if (st == 0xFF) return false;
        if (st == 0x00) {
            /* A deselected or just-reset channel can read 0 for a moment;
             * retry a bounded number of times instead of failing at once. */
            if (i > 4000) return false;
            cpu_relax();
            continue;
        }
        if (!(st & ATA_SR_BSY)) {
            if (st & (ATA_SR_ERR | ATA_SR_DF)) return false;
            if (want_drq && !(st & ATA_SR_DRQ)) { cpu_relax(); continue; }
            if (ready_mask && (st & ready_mask) != ready_mask) {
                cpu_relax();
                continue;
            }
            return true;
        }
        cpu_relax();
    }
    return false;
}

static bool ide_select(ide_drive_t *d, uint64_t lba, uint32_t count, bool write) {
    uint8_t drive = (uint8_t)(0xA0 | (d->slave ? 0x10 : 0));
    if (d->lba48) {
        /* Drive/head: bits 7:5 = 101, bit 4 selects the drive, bit 6 = LBA. */
        outb(d->io + ATA_DRIVE, (uint8_t)(0xE0 | (d->slave ? 0x10 : 0)));
        ide_delay();
        outb(d->io + ATA_FEATURES, 0);
        outb(d->io + ATA_SECCOUNT, (uint8_t)(count >> 8));
        outb(d->io + ATA_LBA0, (uint8_t)(lba >> 24));
        outb(d->io + ATA_LBA1, (uint8_t)(lba >> 32));
        outb(d->io + ATA_LBA2, (uint8_t)(lba >> 40));
        outb(d->io + ATA_SECCOUNT, (uint8_t)count);
        outb(d->io + ATA_LBA0, (uint8_t)lba);
        outb(d->io + ATA_LBA1, (uint8_t)(lba >> 8));
        outb(d->io + ATA_LBA2, (uint8_t)(lba >> 16));
        outb(d->io + ATA_COMMAND, write ? ATA_CMD_WRITE48 : ATA_CMD_READ48);
    } else {
        if (lba > 0x0FFFFFFFULL) return false;
        outb(d->io + ATA_DRIVE, (uint8_t)(drive | ((lba >> 24) & 0x0F)));
        ide_delay();
        outb(d->io + ATA_FEATURES, 0);
        outb(d->io + ATA_SECCOUNT, (uint8_t)count);
        outb(d->io + ATA_LBA0, (uint8_t)lba);
        outb(d->io + ATA_LBA1, (uint8_t)(lba >> 8));
        outb(d->io + ATA_LBA2, (uint8_t)(lba >> 16));
        outb(d->io + ATA_COMMAND, write ? ATA_CMD_WRITE : ATA_CMD_READ);
    }
    return true;
}

static bool ide_read_op(block_dev_t *b, uint64_t lba, uint32_t count, void *buf) {
    ide_drive_t *d = b->priv;
    uint8_t *out = buf;
    if (!d || !d->present) return false;

    while (count) {
        uint32_t chunk = count > 128 ? 128 : count;
        /* Select the drive before touching the status register: the probe
         * leaves the (absent) slave selected, and a status read with a
         * missing slave returns 0x00 on the channel. */
        if (!ide_select(d, lba, chunk, false)) return false;
        if (!ide_wait(d, ATA_SR_DRDY, false)) return false;
        for (uint32_t s = 0; s < chunk; s++) {
            if (!ide_wait(d, 0, true)) return false;
            ata_pio_read(d->io + ATA_DATA, out, 256);
            out += 512;
            ide_delay();
        }
        /* Wait for the command to complete before the next select: a
         * drive/head write while BSY is set is ignored, which would leave
         * the next command unissued and the next status read without DRQ. */
        if (!ide_wait(d, ATA_SR_DRDY, false)) return false;
        lba += chunk;
        count -= chunk;
    }
    return true;
}

static bool ide_write_op(block_dev_t *b, uint64_t lba, uint32_t count,
                         const void *buf) {
    ide_drive_t *d = b->priv;
    const uint8_t *in = buf;
    if (!d || !d->present) return false;

    while (count) {
        uint32_t chunk = count > 128 ? 128 : count;
        if (!ide_select(d, lba, chunk, true)) return false;
        if (!ide_wait(d, ATA_SR_DRDY, false)) return false;
        for (uint32_t s = 0; s < chunk; s++) {
            if (!ide_wait(d, 0, true)) return false;
            ata_pio_write(d->io + ATA_DATA, in, 256);
            in += 512;
            ide_delay();
        }
        if (!ide_wait(d, ATA_SR_DRDY, false)) return false;
        lba += chunk;
        count -= chunk;
    }
    return true;
}

static bool ide_flush_op(block_dev_t *b) {
    ide_drive_t *d = b->priv;
    if (!d || !d->present) return false;
    /* Select the drive without issuing a read command: a zero-sector read
     * would start a bogus command and leave the channel busy for the flush. */
    outb(d->io + ATA_DRIVE, (uint8_t)(0xA0 | (d->slave ? 0x10 : 0)));
    ide_delay();
    if (!ide_wait(d, ATA_SR_DRDY, false)) return false;
    outb(d->io + ATA_COMMAND, ATA_CMD_FLUSH);
    ide_delay();
    return ide_wait(d, ATA_SR_DRDY, false);
}

static void identify_model(ide_drive_t *d, const uint16_t *id) {
    int o = 0;
    for (int w = 27; w <= 46; w++) {
        d->model[o++] = (char)(id[w] >> 8);
        d->model[o++] = (char)(id[w] & 0xFF);
    }
    d->model[o] = 0;
    while (o > 0 && (d->model[o - 1] == ' ' || d->model[o - 1] == 0))
        d->model[--o] = 0;
}

static bool identify(uint16_t io, uint16_t ctrl, int slave, ide_drive_t *d) {
    memset(d, 0, sizeof *d);
    d->io = io;
    d->ctrl = ctrl;
    d->slave = slave;

    outb(ctrl, 0x02);              /* nIEN: poll, no IRQ14 */
    ide_delay();

    outb(io + ATA_DRIVE, (uint8_t)(0xA0 | (slave ? 0x10 : 0)));
    ide_delay();
    uint8_t st = inb(io + ATA_STATUS);
    if (st == 0xFF || st == 0x00) return false;

    outb(io + ATA_SECCOUNT, 0);
    outb(io + ATA_LBA0, 0);
    outb(io + ATA_LBA1, 0);
    outb(io + ATA_LBA2, 0);
    outb(io + ATA_COMMAND, ATA_CMD_IDENTIFY);
    ide_delay();

    st = inb(io + ATA_STATUS);
    if (st == 0) return false;
    /* A non-ATA device (ATAPI/SATA bridge) puts its signature in LBA1/2. */
    if (inb(io + ATA_LBA1) || inb(io + ATA_LBA2)) return false;

    if (!ide_wait(d, 0, true)) return false;

    uint16_t id[256];
    ata_pio_read(io + ATA_DATA, id, 256);
    ide_delay();

    if (!id[0]) return false;
    identify_model(d, id);

    bool lba28 = (id[49] & (1u << 9)) != 0;
    bool lba48 = (id[83] & (1u << 10)) != 0;
    if (!lba28 && !lba48) return false;

    uint32_t sectors28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    uint32_t sectors = sectors28;
    if (lba48) {
        uint32_t lo = (uint32_t)id[100] | ((uint32_t)id[101] << 16);
        uint32_t hi = (uint32_t)id[102] | ((uint32_t)id[103] << 16);
        if (lo) sectors = lo;
        if (hi) sectors = 0xFFFFFFFFu;     /* larger than LBA28 can address */
    }
    if (!sectors) return false;

    /* Logical sector size: word 106 bits 3..0 are a log2 power of two.
     * A 4K-native disk would need read-modify-write at this layer; it is
     * reported and skipped rather than silently mis-addressed. */
    uint32_t log_size = (id[106] & 0x0F);
    uint32_t sector_size = 1u << (log_size + 9);
    if (sector_size != 512) {
        kprintf("\033[1;33m[warn]\033[0m IDE %s: %u-byte logical sectors "
                "not supported, disk skipped\n", d->model, sector_size);
        return false;
    }

    d->lba48 = lba48;
    d->sectors = sectors;
    d->present = true;
    return true;
}

static void register_drive(ide_drive_t *d, uint8_t bus, uint8_t dev, uint8_t fn,
                           int index) {
    char name[16];
    ksnprintf(name, sizeof name, "hd%c", (char)('a' + index));
    int slot = block_register("ide", name, d->model, bus, dev, fn, false,
                              d->lba48, d->sectors, 512, d,
                              ide_read_op, ide_write_op, ide_flush_op);
    d->block = slot;
}

static void probe_channel(uint16_t io, uint16_t ctrl, uint8_t bus, uint8_t dev,
                          uint8_t fn) {
    for (int slave = 0; slave < 2 && drive_count < 4; slave++) {
        ide_drive_t *d = &drives[drive_count];
        if (!identify(io, ctrl, slave, d)) continue;
        register_drive(d, bus, dev, fn, drive_count);
        drive_count++;
    }
}

void ide_probe(void) {
    const pci_dev_t *ide = pci_find_class(0x01, 0x01, 0xFF, 0);
    bool native_primary = false, native_secondary = false;
    uint16_t pri_io = 0x1F0, pri_ctrl = 0x3F6;
    uint16_t sec_io = 0x170, sec_ctrl = 0x376;
    uint8_t bus = 0, dev = 0, fn = 0;

    if (ide) {
        bus = ide->bus; dev = ide->dev; fn = ide->fn;
        pci_enable(ide, true, true, true);   /* I/O + memory + bus master */
        bool native = (ide->prog_if & 0x80) != 0;   /* bus-master capable */
        native_primary = native && (ide->prog_if & 0x01) != 0;
        native_secondary = native && (ide->prog_if & 0x04) != 0;
        if (native_primary && ide->bar_size[0] >= 8 && ide->bar_size[1] >= 4) {
            pri_io = (uint16_t)ide->bar_phys[0];
            pri_ctrl = (uint16_t)ide->bar_phys[1];
        }
        if (native_secondary && ide->bar_size[2] >= 8 && ide->bar_size[3] >= 4) {
            sec_io = (uint16_t)ide->bar_phys[2];
            sec_ctrl = (uint16_t)ide->bar_phys[3];
        }
    }

    probe_channel(pri_io, pri_ctrl, bus, dev, fn);
    probe_channel(sec_io, sec_ctrl, bus, dev, fn);

    /* Leave both channels on the master: probing the nonexistent slave
     * selects it, and the next status read would return 0 until the master
     * is re-selected. */
    outb(pri_io + ATA_DRIVE, 0xA0);
    ide_delay();
    outb(sec_io + ATA_DRIVE, 0xA0);
    ide_delay();

    if (!drive_count)
        kprintf("[ .. ] IDE: no disk on the primary or secondary channel\n");
}
