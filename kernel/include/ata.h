/* Spiral - ATA PIO block device (primary master only)
 *
 * Polled programmed I/O keeps the driver interrupt-free: no IRQ14 handler, no
 * DMA descriptors, no shared state with the scheduler that does not exist.
 * That is enough for a boot disk that is read once and written on sync.
 */
#ifndef SPIRAL_ATA_H
#define SPIRAL_ATA_H

#include "kernel.h"

#define ATA_SECTOR_SIZE 512

typedef struct {
    bool     present;
    bool     lba48;
    uint32_t sectors;        /* total addressable 512-byte sectors */
    char     model[44];
    uint64_t reads, writes;
    uint64_t errors;
} ata_info_t;

bool     ata_init(void);
bool     ata_present(void);
const ata_info_t *ata_info(void);
bool     ata_read(uint32_t lba, uint32_t count, void *buf);
bool     ata_write(uint32_t lba, uint32_t count, const void *buf);
bool     ata_flush(void);
uint64_t ata_capacity_bytes(void);

#endif /* SPIRAL_ATA_H */
