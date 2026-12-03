/* Spiral - block device registry */
#include "block.h"
#include "ata.h"
#include "ahci.h"
#include "nvme.h"

static block_dev_t devices[BLOCK_MAX_DEVICES];
static int device_count;
static bool probed;

void block_init(void) {
    if (probed) return;
    probed = true;
    memset(devices, 0, sizeof devices);
    device_count = 0;

    /* SATA and NVMe first: on a machine that has both, the modern disk is
     * the one that holds the installed system.  IDE is the fallback. */
    ahci_probe();
    nvme_probe();
    ide_probe();
}

int block_register(const char *driver, const char *name, const char *model,
                   uint8_t bus, uint8_t dev, uint8_t fn, bool removable,
                   bool lba48, uint64_t sectors, uint32_t sector_size,
                   void *priv,
                   bool (*read)(block_dev_t *, uint64_t, uint32_t, void *),
                   bool (*write)(block_dev_t *, uint64_t, uint32_t, const void *),
                   bool (*flush)(block_dev_t *)) {
    if (device_count >= BLOCK_MAX_DEVICES || !read || !write) return -1;
    block_dev_t *d = &devices[device_count];
    memset(d, 0, sizeof *d);
    d->used = true;
    d->index = device_count;
    d->driver = driver;
    d->bus = bus;
    d->dev = dev;
    d->fn = fn;
    d->removable = removable;
    d->lba48 = lba48;
    d->sectors = sectors;
    d->sector_size = sector_size ? sector_size : BLOCK_SECTOR;
    d->priv = priv;
    d->read = read;
    d->write = write;
    d->flush = flush;
    strncpy(d->name, name, sizeof d->name - 1);
    strncpy(d->model, model, sizeof d->model - 1);
    return device_count++;
}

int block_count(void) { return device_count; }

const block_dev_t *block_at(int index) {
    if (index < 0 || index >= device_count) return NULL;
    return &devices[index];
}

const block_dev_t *block_primary(void) {
    for (int i = 0; i < device_count; i++)
        if (!devices[i].removable) return &devices[i];
    return NULL;
}

int block_primary_index(void) {
    const block_dev_t *d = block_primary();
    return d ? d->index : -1;
}

static block_dev_t *dev_at(int index) {
    if (index < 0 || index >= device_count) return NULL;
    return &devices[index];
}

bool block_read(int index, uint64_t lba, uint32_t count, void *buf) {
    block_dev_t *d = dev_at(index);
    if (!d || !count) return false;
    if (lba + count > d->sectors) return false;
    return d->read(d, lba, count, buf);
}

bool block_write(int index, uint64_t lba, uint32_t count, const void *buf) {
    block_dev_t *d = dev_at(index);
    if (!d || !count) return false;
    if (lba + count > d->sectors) return false;
    return d->write(d, lba, count, buf);
}

bool block_flush(int index) {
    block_dev_t *d = dev_at(index);
    if (!d) return false;
    return d->flush ? d->flush(d) : true;
}

uint64_t block_capacity_bytes(int index) {
    block_dev_t *d = dev_at(index);
    return d ? d->sectors * BLOCK_SECTOR : 0;
}

const char *block_driver_name(int index) {
    block_dev_t *d = dev_at(index);
    return d ? d->driver : "none";
}

void block_summary(stream_t *out) {
    if (!device_count) {
        stream_printf(out, "block: no disk found (IDE, AHCI and NVMe probed)\n");
        return;
    }
    for (int i = 0; i < device_count; i++) {
        const block_dev_t *d = &devices[i];
        stream_printf(out, "block: %s %s %s, %lu MiB (%lu sectors), %u-byte sectors\n",
                      d->name, d->driver, d->model,
                      (unsigned long)(d->sectors / 2048),
                      (unsigned long)d->sectors, d->sector_size);
    }
}

int block_selftest(stream_t *out) {
    int fails = 0;
    if (!device_count) {
        stream_printf(out, "  no disk: IDE/AHCI/NVMe found nothing\n");
        return 0;
    }
    for (int i = 0; i < device_count; i++) {
        const block_dev_t *d = &devices[i];
        uint8_t *sector = kmalloc(BLOCK_SECTOR);
        bool ok = sector != NULL;
        if (ok) {
            memset(sector, 0, BLOCK_SECTOR);
            ok = d->read((block_dev_t *)d, 0, 1, sector);
        }
        stream_printf(out, "  %s %-5s sector 0 read  %s\n", d->name, d->driver,
                      ok ? "ok" : "FAIL");
        if (!ok) fails++;
        kfree(sector);
    }
    return fails;
}
