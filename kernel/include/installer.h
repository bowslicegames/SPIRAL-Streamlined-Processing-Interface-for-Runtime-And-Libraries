/* Spiral - disk installer
 *
 * Writes a GPT with one partition, formats it as spiralfs, copies a source
 * tree into it and verifies the result by mounting the filesystem again.
 * The live image keeps running from memory; this prepares a data/system disk.
 */
#ifndef SPIRAL_INSTALLER_H
#define SPIRAL_INSTALLER_H

#include "kernel.h"
#include "block.h"
#include "fs.h"

/* Install `src` on `dev`.  Destroys the existing partition table and the
 * first partition's contents.  Progress goes to `out` when it is not NULL. */
int installer_install(block_dev_t *dev, fs_node *src, stream_t *out);

/* Partition/format/import/verify round-trip on an in-memory disk. */
bool installer_selftest(void);

#endif /* SPIRAL_INSTALLER_H */
