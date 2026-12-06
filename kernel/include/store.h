/* Spiral - persistent file store
 *
 * The ramfs is the live filesystem.  This section owns the disk copy: it
 * serialises the whole tree into one of two slots on an ATA disk and loads the
 * newest valid slot at boot.  Two alternating slots plus a CRC mean an
 * interrupted sync can only lose the newer generation, never the older one.
 *
 * Payload layout (streamed, one sector bounce buffer):
 *   'RECR' u8 type u8 pad u16 pathlen u32 size path data ...
 *   'END!' u32
 *
 * The whole design exists to stay small: one 512-byte buffer, no journal, no
 * block cache.  A sync of the demo tree is a few hundred KiB of PIO.
 */
#ifndef SPIRAL_STORE_H
#define SPIRAL_STORE_H

#include "kernel.h"
#include "fs.h"

typedef struct {
    bool     ready;
    uint32_t sectors;
    uint32_t capacity_bytes;
    uint32_t generation;
    uint32_t bytes;
    uint32_t records;
    uint32_t slot;            /* current on-disk slot: 0 or 1 */
    uint32_t writes;
    uint64_t sync_ms;
    bool     last_ok;
    char     last_error[80];
} store_info_t;

bool     store_init(void);
bool     store_sync(bool force);
void     store_tick(void);
/* Stop using the disk without touching it.  The installer calls this when the
 * user installs to the disk the live system booted from: the tree is already
 * in memory, and a background sync must not race the new partition table. */
void     store_detach(void);
const store_info_t *store_info(void);

/* Block device backing the live store, or -1 when it is not mounted. */
int store_device(void);
uint64_t store_free_bytes(void);
bool     store_ready(void);
int      store_selftest(stream_t *out);

#endif /* SPIRAL_STORE_H */
