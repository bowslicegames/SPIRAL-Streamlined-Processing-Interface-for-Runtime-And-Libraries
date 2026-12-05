/* Spiral - MBR/GPT partition tables and the native journalled filesystem */
#ifndef SPIRAL_PART_H
#define SPIRAL_PART_H

#include "kernel.h"
#include "block.h"
#include "fs.h"

#define PART_MAX 16

typedef struct {
    uint64_t start_lba;
    uint64_t sectors;
    uint8_t  type;        /* MBR type byte, or 0xEE for a GPT protective entry */
    bool     bootable;
    bool     gpt;         /* entry came from the GPT */
    char     name[40];    /* GPT partition name, empty for MBR */
} part_entry_t;

/* Read a partition table from a device.  Returns the number of entries, or a
 * negative errno.  `table_gpt` reports which scheme was accepted. */
int  part_scan(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt);

/* Replace the table with `n` entries.  Writes a protective MBR plus a primary
 * and backup GPT when n > 4, otherwise a classic MBR. */
int  part_write(block_dev_t *dev, const part_entry_t *parts, int n);

/* Create a table with one Linux partition covering the rest of the disk. */
int  part_format_single(block_dev_t *dev, const char *name);

/* ------------------------------------------------------------ spiralfs */
/* A small journalled filesystem: 4 KiB blocks, inodes, directories, extents
 * and a redo journal.  A mount replays a committed journal after a crash and
 * discards an uncommitted one, so a torn write never becomes visible. */
#define SPIRALFS_MAGIC 0x53504653u   /* "SPFS" */

typedef struct spiralfs spiralfs_t;

int  spiralfs_format(block_dev_t *dev, uint64_t start_lba, uint64_t sectors);
spiralfs_t *spiralfs_mount(block_dev_t *dev, uint64_t start_lba, uint64_t sectors);
void spiralfs_unmount(spiralfs_t *fs);
int  spiralfs_import_tree(spiralfs_t *fs, fs_node *root);   /* installer copy */
int  spiralfs_export_tree(spiralfs_t *fs, fs_node *root);
int  spiralfs_statfs(spiralfs_t *fs, uint64_t *blocks, uint64_t *free_blocks,
                     uint64_t *files, uint64_t *journal_replays);

/* Unit vectors on an in-memory block device: format, create/write/read,
 * crash replay, checksum rejection, ENOSPC. */
bool part_selftest(void);
bool spiralfs_selftest(void);

#endif /* SPIRAL_PART_H */
