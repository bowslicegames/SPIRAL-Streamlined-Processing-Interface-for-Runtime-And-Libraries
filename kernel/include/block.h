/* Spiral - block devices
 *
 * One interface for every disk: IDE/ATA, SATA/AHCI and NVMe register here,
 * and the store, the shell and the desktop above them see 512-byte logical
 * sectors.  The firmware (or the controller) owns the hardware, so nothing
 * in this layer assumes a port, a slot or a hypervisor.
 */
#ifndef SPIRAL_BLOCK_H
#define SPIRAL_BLOCK_H

#include "kernel.h"
#include "fs.h"

#define BLOCK_SECTOR      512u
#define BLOCK_MAX_DEVICES 4

typedef struct block_dev block_dev_t;

struct block_dev {
    bool        used;
    int         index;
    const char *driver;           /* "ide", "ahci", "nvme" */
    char        name[16];         /* "sda", "nvme0" */
    char        model[44];
    uint8_t     bus, dev, fn;
    bool        removable;
    bool        lba48;
    uint64_t    sectors;          /* 512-byte logical sectors */
    uint32_t    sector_size;      /* native logical sector size */
    void       *priv;

    bool (*read)(block_dev_t *dev, uint64_t lba, uint32_t count, void *buf);
    bool (*write)(block_dev_t *dev, uint64_t lba, uint32_t count, const void *buf);
    bool (*flush)(block_dev_t *dev);
};

void  block_init(void);
int   block_count(void);
const block_dev_t *block_at(int index);
const block_dev_t *block_primary(void);
int   block_primary_index(void);

bool  block_read(int dev, uint64_t lba, uint32_t count, void *buf);
bool  block_write(int dev, uint64_t lba, uint32_t count, const void *buf);
bool  block_flush(int dev);
uint64_t block_capacity_bytes(int dev);
const char *block_driver_name(int dev);

/* Register a device.  Model is copied; the name must be static. */
int   block_register(const char *driver, const char *name, const char *model,
                     uint8_t bus, uint8_t dev, uint8_t fn, bool removable,
                     bool lba48, uint64_t sectors, uint32_t sector_size,
                     void *priv,
                     bool (*read)(block_dev_t *, uint64_t, uint32_t, void *),
                     bool (*write)(block_dev_t *, uint64_t, uint32_t, const void *),
                     bool (*flush)(block_dev_t *));

void  block_summary(stream_t *out);
int   block_selftest(stream_t *out);

#endif /* SPIRAL_BLOCK_H */
