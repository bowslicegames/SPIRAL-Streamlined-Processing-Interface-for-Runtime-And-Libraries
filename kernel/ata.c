/* Spiral - ATA PIO block device */
#include "ata.h"

#define ATA_IO     0x1F0
#define ATA_CTRL   0x3F6

#define ATA_REG_DATA  0
#define ATA_REG_ERR   1
#define ATA_REG_FEAT  1
#define ATA_REG_SEC   2
#define ATA_REG_LBA0  3
#define ATA_REG_LBA1  4
#define ATA_REG_LBA2  5
#define ATA_REG_DRIVE 6
#define ATA_REG_STATUS 7
#define ATA_REG_CMD   7

#define ATA_SR_BSY  0x80
#define ATA_SR_DRDY 0x40
#define ATA_SR_DF   0x20
#define ATA_SR_DRQ  0x08
#define ATA_SR_ERR  0x01

#define ATA_CMD_READ  0x20
#define ATA_CMD_WRITE 0x30
#define ATA_CMD_READ48  0x24
#define ATA_CMD_WRITE48 0x34
#define ATA_CMD_FLUSH 0xE7
#define ATA_CMD_IDENT 0xEC

static ata_info_t info;

static void delay_400ns(void) {
    for (int i = 0; i < 4; i++) (void)inb(ATA_CTRL);
}

/* Poll until BSY is clear and the wanted status bits are set.  Returns false
 * on a device error or a timeout; both leave the channel idle again. */
static bool wait_status(uint8_t want, bool want_drq) {
    for (int i = 0; i < 4000000; i++) {
        uint8_t st = inb(ATA_IO + ATA_REG_STATUS);
        if (st == 0xFF) return false;              /* floating bus: no device */
        if (!(st & ATA_SR_BSY)) {
            if (st & (ATA_SR_ERR | ATA_SR_DF)) { info.errors++; return false; }
            if (want_drq && !(st & ATA_SR_DRQ)) { cpu_relax(); continue; }
            if (want && (st & want) != want) { cpu_relax(); continue; }
            return true;
        }
        cpu_relax();
    }
    info.errors++;
    return false;
}

static uint16_t identify_word(const uint16_t *id, int w) {
    return id[w];
}

static void identify_model(const uint16_t *id) {
    int o = 0;
    for (int w = 27; w <= 46; w++) {
        info.model[o++] = (char)(id[w] >> 8);
        info.model[o++] = (char)(id[w] & 0xFF);
    }
    info.model[o] = 0;
    /* trim trailing spaces */
    while (o > 0 && (info.model[o - 1] == ' ' || info.model[o - 1] == 0)) info.model[--o] = 0;
}

bool ata_init(void) {
    memset(&info, 0, sizeof info);
    outb(ATA_CTRL, 0x02);              /* nIEN: poll, do not raise IRQ14 */
    delay_400ns();

    outb(ATA_IO + ATA_REG_DRIVE, 0xA0);
    delay_400ns();
    uint8_t st = inb(ATA_IO + ATA_REG_STATUS);
    if (st == 0xFF || st == 0x00) return false;     /* nothing on the channel */

    outb(ATA_IO + ATA_REG_SEC, 0);
    outb(ATA_IO + ATA_REG_LBA0, 0);
    outb(ATA_IO + ATA_REG_LBA1, 0);
    outb(ATA_IO + ATA_REG_LBA2, 0);
    outb(ATA_IO + ATA_REG_CMD, ATA_CMD_IDENT);
    delay_400ns();

    st = inb(ATA_IO + ATA_REG_STATUS);
    if (st == 0) return false;
    if (inb(ATA_IO + ATA_REG_LBA1) || inb(ATA_IO + ATA_REG_LBA2)) return false;

    if (!wait_status(0, true)) return false;

    uint16_t id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(ATA_IO + ATA_REG_DATA);
    delay_400ns();

    if (!identify_word(id, 0)) return false;
    identify_model(id);

    bool lba28 = (id[49] & (1u << 9)) != 0;
    info.lba48 = (id[83] & (1u << 10)) != 0;
    if (!lba28 && !info.lba48) return false;

    uint32_t sectors28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    if (info.lba48) {
        /* Words 100..103 are the 48-bit count, little-endian: 100 is the low
         * word and 103 the highest.  Getting this backwards clamps the size. */
        uint32_t lo = (uint32_t)id[100] | ((uint32_t)id[101] << 16);
        uint32_t hi = (uint32_t)id[102] | ((uint32_t)id[103] << 16);
        if (hi) {
            info.sectors = 0xFFFFFFFFu;   /* larger than LBA28 can address */
        } else if (lo) {
            info.sectors = lo;
        } else {
            info.sectors = sectors28;
        }
    } else {
        info.sectors = sectors28;
    }
    if (info.sectors == 0) return false;

    info.present = true;
    return true;
}

bool ata_present(void) { return info.present; }
const ata_info_t *ata_info(void) { return &info; }
uint64_t ata_capacity_bytes(void) {
    return (uint64_t)info.sectors * ATA_SECTOR_SIZE;
}

/* Both PIO paths are present.  LBA48 is used whenever IDENTIFY advertises it,
 * including for low addresses, so the path is exercised by the 16 MiB test
 * disk.  LBA28 remains the fallback for older devices. */
static void select_lba(uint32_t lba, uint32_t count, bool lba48, bool write) {
    if (lba48) {
        outb(ATA_IO + ATA_REG_DRIVE, 0x40);
        delay_400ns();
        outb(ATA_IO + ATA_REG_FEAT, 0);
        outb(ATA_IO + ATA_REG_SEC, (uint8_t)(count >> 8));
        outb(ATA_IO + ATA_REG_LBA0, (uint8_t)((uint64_t)lba >> 24));
        outb(ATA_IO + ATA_REG_LBA1, (uint8_t)((uint64_t)lba >> 32));
        outb(ATA_IO + ATA_REG_LBA2, (uint8_t)((uint64_t)lba >> 40));
        outb(ATA_IO + ATA_REG_SEC, (uint8_t)count);
        outb(ATA_IO + ATA_REG_LBA0, (uint8_t)lba);
        outb(ATA_IO + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(ATA_IO + ATA_REG_LBA2, (uint8_t)(lba >> 16));
        outb(ATA_IO + ATA_REG_CMD, write ? ATA_CMD_WRITE48 : ATA_CMD_READ48);
    } else {
        outb(ATA_IO + ATA_REG_DRIVE, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));
        delay_400ns();
        outb(ATA_IO + ATA_REG_FEAT, 0);
        outb(ATA_IO + ATA_REG_SEC, (uint8_t)count);
        outb(ATA_IO + ATA_REG_LBA0, (uint8_t)lba);
        outb(ATA_IO + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(ATA_IO + ATA_REG_LBA2, (uint8_t)(lba >> 16));
        outb(ATA_IO + ATA_REG_CMD, write ? ATA_CMD_WRITE : ATA_CMD_READ);
    }
}

bool ata_read(uint32_t lba, uint32_t count, void *buf) {
    if (!info.present || !count) return false;
    if ((uint64_t)lba + count > info.sectors) return false;
    uint8_t *out = buf;

    while (count) {
        uint32_t chunk = count > 128 ? 128 : count;
        if (!wait_status(ATA_SR_DRDY, false)) return false;
        select_lba(lba, chunk, info.lba48, false);

        for (uint32_t s = 0; s < chunk; s++) {
            if (!wait_status(0, true)) return false;
            for (int i = 0; i < 256; i++) {
                uint16_t v = inw(ATA_IO + ATA_REG_DATA);
                out[0] = (uint8_t)v;
                out[1] = (uint8_t)(v >> 8);
                out += 2;
            }
            delay_400ns();
        }
        info.reads += chunk;
        lba += chunk;
        count -= chunk;
    }
    return true;
}

bool ata_write(uint32_t lba, uint32_t count, const void *buf) {
    if (!info.present || !count) return false;
    if ((uint64_t)lba + count > info.sectors) return false;
    const uint8_t *in = buf;

    while (count) {
        uint32_t chunk = count > 128 ? 128 : count;
        if (!wait_status(ATA_SR_DRDY, false)) return false;
        select_lba(lba, chunk, info.lba48, true);

        for (uint32_t s = 0; s < chunk; s++) {
            if (!wait_status(0, true)) return false;
            for (int i = 0; i < 256; i++) {
                uint16_t v = (uint16_t)(in[0] | ((uint16_t)in[1] << 8));
                outw(ATA_IO + ATA_REG_DATA, v);
                in += 2;
            }
            delay_400ns();
        }
        info.writes += chunk;
        lba += chunk;
        count -= chunk;
    }
    return true;
}

bool ata_flush(void) {
    if (!info.present) return false;
    if (!wait_status(ATA_SR_DRDY, false)) return false;
    outb(ATA_IO + ATA_REG_CMD, ATA_CMD_FLUSH);
    delay_400ns();
    return wait_status(ATA_SR_DRDY, false);
}
