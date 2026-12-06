/* Spiral - MBR/GPT partition tables and the native journalled filesystem */
#ifndef SPIRAL_PART_H
#define SPIRAL_PART_H

#include "kernel.h"
#include "block.h"
#include "fs.h"

#define PART_MAX 16

#ifndef ENOTEMPTY
#define ENOTEMPTY 39
#endif
#ifndef EFBIG
#define EFBIG 27
#endif

/* Shared CRC-32 (IEEE 802.3, reflected) used by both tables and journal. */
uint32_t part_crc32(const void *data, size_t len);

typedef struct {
    uint64_t start_lba;
    uint64_t sectors;
    uint8_t  type;        /* MBR type byte, or 0xEE for a GPT protective entry */
    bool     bootable;
    bool     gpt;         /* entry came from the GPT */
    uint8_t  slot;        /* its index in the on-disk table, 0-based */
    char     name[40];    /* GPT partition name, empty for MBR */
} part_entry_t;

/* Read a partition table from a device.  Returns the number of entries, or a
 * negative errno.  `table_gpt` reports which scheme was accepted. */
int  part_scan(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt);

/* Same, but `used_total` always receives the number of used entries in the
 * table, even when it is larger than `max` and the tail did not fit.  A
 * caller that plans where to put new partitions must check it: with only the
 * first `max` entries it cannot know where the table ends. */
int  part_scan_full(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt,
                    uint32_t *used_total);

/* Replace the table with `n` entries.  Writes a protective MBR plus a primary
 * and backup GPT when n > 4, otherwise a classic MBR. */
int  part_write(block_dev_t *dev, const part_entry_t *parts, int n);

/* Create a table with one Linux partition covering the rest of the disk. */
int  part_format_single(block_dev_t *dev, const char *name);

/* Add partitions to an existing table without touching the entries that are
 * already there: the installer's dual-boot path.  Every new entry must sit in
 * free space; a full table returns -ENOSPC. */
int  part_insert(block_dev_t *dev, const part_entry_t *add, int n);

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
/* Import the tree and remove volume entries the tree no longer has: the
 * installed system's write-back path. */
int  spiralfs_sync_tree(spiralfs_t *fs, fs_node *root);
int  spiralfs_statfs(spiralfs_t *fs, uint64_t *blocks, uint64_t *free_blocks,
                     uint64_t *files, uint64_t *journal_replays);

/* File operations.  Paths are absolute and canonical; "." is accepted, ".."
 * is not (the filesystem does not store a parent pointer). */
typedef struct {
    char     name[56];
    uint32_t inode;
    uint8_t  type;          /* 1 file, 2 directory */
    uint32_t size;
} spiralfs_dirent_t;

typedef struct {
    uint32_t inode;
    uint8_t  type;
    uint16_t links;
    uint32_t size;
    uint32_t blocks;        /* allocated data blocks */
} spiralfs_stat_t;

int  spiralfs_mkdir(spiralfs_t *fs, const char *path);
int  spiralfs_create(spiralfs_t *fs, const char *path, bool dir, uint32_t *ino);
int  spiralfs_write(spiralfs_t *fs, const char *path, uint64_t off,
                    const void *buf, size_t len);
long spiralfs_read(spiralfs_t *fs, const char *path, uint64_t off,
                   void *buf, size_t len);
int  spiralfs_truncate(spiralfs_t *fs, const char *path, uint64_t size);
int  spiralfs_unlink(spiralfs_t *fs, const char *path);
int  spiralfs_rename(spiralfs_t *fs, const char *from, const char *to);
int  spiralfs_list(spiralfs_t *fs, const char *path, spiralfs_dirent_t *out,
                   int max);
int  spiralfs_stat(spiralfs_t *fs, const char *path, spiralfs_stat_t *out);

/* Fault injection for the crash tests: 1 after the pending journal header,
 * 2 after the records, 3 after the commit header, 4 after the checkpoint. */
extern void (*spiralfs_test_hook)(int point);
#define SPIRALFS_HOOK_PENDING  1
#define SPIRALFS_HOOK_RECORDS  2
#define SPIRALFS_HOOK_COMMIT   3
#define SPIRALFS_HOOK_DONE     4

/* Unit vectors on an in-memory block device: format, create/write/read,
 * crash replay, checksum rejection, ENOSPC. */
bool part_selftest(void);
bool spiralfs_selftest(void);

#endif /* SPIRAL_PART_H */
