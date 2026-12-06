/* Spiral - disk installer
 *
 * Writes a bootable system to a disk: a GPT (or an appended pair of
 * partitions on a dual-boot disk), a spiralfs root with the live tree, and
 * the three-stage boot chain from bootdisk.h.  The live image keeps running
 * from memory; the installed disk boots on its own afterwards.
 */
#ifndef SPIRAL_INSTALLER_H
#define SPIRAL_INSTALLER_H

#include "kernel.h"
#include "block.h"
#include "fs.h"

typedef enum {
    INSTALLER_WHOLE = 0,      /* erase the disk, GPT with two partitions */
    INSTALLER_DUAL  = 1,      /* keep every existing partition and its MBR */
} installer_mode_t;

/* Install `src` on `dev`.  Progress goes to `out` when it is not NULL. */
int installer_install(block_dev_t *dev, installer_mode_t mode, fs_node *src,
                      stream_t *out);

/* Partition/format/copy/verify round-trip on an in-memory disk, once per
 * layout. */
bool installer_selftest(void);

/* Installed root volume.  When the raw snapshot store cannot own the disk
 * (because it is partitioned), the boot path mounts the spiralfs partition
 * marked by /etc/install.conf and runs from its tree. */
bool        installer_boot_volume(block_dev_t *dev);
bool        installer_sync_volume(bool force);
bool        installer_volume_ready(void);
int         installer_volume_device(void);   /* block index, or -1 */
uint64_t    installer_volume_bytes(void);    /* size of the root partition */
void        installer_volume_tick(void);
/* Drop the installed volume.  Installing rewrites the table under it, so the
 * old mount must not be written through afterwards. */
void        installer_volume_close(void);
const char *installer_volume_path(void);

/* Locate the installed root without mounting it as the live root. */
bool installer_find_volume(block_dev_t *dev, uint64_t *lba, uint64_t *sectors,
                          int *part_no);

#endif /* SPIRAL_INSTALLER_H */
