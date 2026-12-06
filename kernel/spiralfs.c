/* Spiral - native journalled filesystem (spiralfs)
 *
 * This is the writable filesystem an installed system boots from.  It is
 * deliberately small: 4 KiB blocks, 128-byte inodes, 64-byte directory
 * entries, 24 direct block pointers per inode and a redo journal.  A file can
 * therefore be at most 96 KiB, which is enough for configuration, documents
 * and the shell utilities, and it keeps every structure small enough to be
 * checked by hand.
 *
 * On-disk layout (all block numbers are 4 KiB):
 *
 *   block 0            superblock (magic SPFS, geometry, free counts, crc32)
 *   block 1            inode bitmap (bit set = inode in use)
 *   block 2            block bitmap (bit set = block allocated)
 *   blocks 3..6        inode table, 32 inodes per block, 128 inodes
 *   blocks 7..30       journal: sector 0 is the header, then 20 records of
 *                      9 sectors (1 record header + 4 KiB data)
 *   blocks 31..end     data blocks; block 31 always belongs to the root
 *                      directory
 *
 * A transaction is committed by writing the pending journal header, the
 * records, then a single committed header sector, and only then applying the
 * records to their real blocks.  A mount that finds a committed header
 * replays it; a mount that finds a pending header without a commit discards
 * it, so a crash in the middle of a commit cannot expose a half-written
 * metadata set.  Every record carries a CRC32 of its data.
 *
 * Only one volume is mounted at a time per spiralfs_t, and the filesystem is
 * not re-entrant: the kernel's filesystem calls are serialised by the shell
 * and the installer, exactly like the ramfs they replace.
 */
#include "part.h"

#define SF_BLOCK          4096u
#define SF_SECTORS        (SF_BLOCK / 512u)
#define SF_VERSION        1u
#define SF_INODE_COUNT    128u
#define SF_INODE_SIZE     128u
#define SF_INODES_PER_BLK (SF_BLOCK / SF_INODE_SIZE)
#define SF_INODE_TABLE    3u
#define SF_INODE_BLOCKS   ((SF_INODE_COUNT * SF_INODE_SIZE) / SF_BLOCK)
#define SF_INODE_BITMAP   1u
#define SF_BLOCK_BITMAP   2u
#define SF_JOURNAL_START  7u
#define SF_JOURNAL_BLOCKS 24u
#define SF_DATA_START     (SF_JOURNAL_START + SF_JOURNAL_BLOCKS)   /* 31 */
#define SF_DIRECT         24u
#define SF_NAME_MAX       55u
#define SF_DIRENT_SIZE    64u
#define SF_DIRENTS_PER_BLK (SF_BLOCK / SF_DIRENT_SIZE)
#define SF_TXN_MAX        20
#define SF_RECORD_SECTORS 9u                 /* 1 header + 8 data */
#define SF_JOURNAL_RECORDS 20u               /* fits in the 24-block journal */
#define SF_WRITE_CHUNK    8u                 /* data blocks per transaction */
#define SF_MAX_FILE       ((uint64_t)SF_DIRECT * SF_BLOCK)

#define SF_MAGIC          0x53504653u        /* "SPFS" */
#define SF_JOURNAL_MAGIC  0x4A465053u        /* "SPFJ" */

#define SF_FREE    0
#define SF_FILE    1
#define SF_DIR     2

typedef struct __attribute__((packed)) {
    uint32_t magic, version, block_size, block_count;
    uint32_t inode_count, inode_table, inode_table_blocks;
    uint32_t inode_bitmap, block_bitmap;
    uint32_t journal_start, journal_blocks;
    uint32_t data_start, root_inode;
    uint32_t free_blocks, free_inodes;
    uint32_t flags;
    uint32_t crc;
} sf_super_t;

typedef struct __attribute__((packed)) {
    uint16_t mode, links;
    uint32_t size;
    uint32_t blocks[SF_DIRECT];
    uint32_t reserved[6];
} sf_inode_t;

typedef struct __attribute__((packed)) {
    uint32_t inode;
    uint8_t  namelen, type;
    uint16_t reserved;
    char     name[SF_DIRENT_SIZE - 8];
} sf_dirent_t;

typedef struct {
    uint32_t block;
    uint8_t  data[SF_BLOCK];
} sf_rec_t;

struct spiralfs {
    block_dev_t *dev;
    uint64_t     start_lba;
    uint32_t     block_count;
    sf_super_t   sb;
    sf_super_t   saved;
    uint32_t     seq;
    uint64_t     replays;
    int          nrec;
    sf_rec_t     rec[SF_TXN_MAX];
    uint8_t      scratch[SF_BLOCK];
};

void (*spiralfs_test_hook)(int point);

/* ---------------------------------------------------------------- helpers */

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static bool dev_read(spiralfs_t *fs, uint64_t lba, uint32_t count, void *buf) {
    if (!fs->dev->read) return false;
    return fs->dev->read(fs->dev, fs->start_lba + lba, count, buf);
}

static bool dev_write(spiralfs_t *fs, uint64_t lba, uint32_t count, const void *buf) {
    if (!fs->dev->write) return false;
    return fs->dev->write(fs->dev, fs->start_lba + lba, count, buf);
}

static bool bit_get(const uint8_t *map, uint32_t i) {
    return (map[i / 8] >> (i % 8)) & 1u;
}

static void bit_set(uint8_t *map, uint32_t i, bool value) {
    if (value) map[i / 8] |= (uint8_t)(1u << (i % 8));
    else       map[i / 8] &= (uint8_t)~(1u << (i % 8));
}

static uint32_t super_crc(const sf_super_t *sb) {
    return part_crc32(sb, sizeof *sb - sizeof sb->crc);
}

/* --------------------------------------------------------------- reading */

static bool sf_raw_block(spiralfs_t *fs, uint32_t blk, void *dst) {
    if (blk >= fs->block_count) return false;
    return dev_read(fs, (uint64_t)blk * SF_SECTORS, SF_SECTORS, dst);
}

/* Copy a block, preferring the transaction's staged copy. */
static bool sf_block_read(spiralfs_t *fs, uint32_t blk, void *dst) {
    if (blk >= fs->block_count) return false;
    for (int i = 0; i < fs->nrec; i++)
        if (fs->rec[i].block == blk) {
            memcpy(dst, fs->rec[i].data, SF_BLOCK);
            return true;
        }
    return sf_raw_block(fs, blk, dst);
}

/* Stage a writable copy of a block.  NULL means the transaction is full. */
static uint8_t *sf_block_dirty(spiralfs_t *fs, uint32_t blk) {
    if (blk >= fs->block_count) return NULL;
    for (int i = 0; i < fs->nrec; i++)
        if (fs->rec[i].block == blk) return fs->rec[i].data;
    if (fs->nrec >= SF_TXN_MAX) return NULL;
    sf_rec_t *r = &fs->rec[fs->nrec];
    if (!sf_raw_block(fs, blk, r->data)) return NULL;
    r->block = blk;
    fs->nrec++;
    return r->data;
}

/* ------------------------------------------------------------ journal I/O */

static int journal_write_header(spiralfs_t *fs, uint32_t count, uint32_t state) {
    uint8_t h[512];
    memset(h, 0, sizeof h);
    put32(h + 0, SF_JOURNAL_MAGIC);
    put32(h + 4, fs->seq + 1);
    put32(h + 8, count);
    put32(h + 12, state);
    put32(h + 16, 0);
    put32(h + 20, part_crc32(h, 20));
    if (!dev_write(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS, 1, h))
        return -EIO;
    return 0;
}

typedef struct {
    uint32_t seq, count, state;
} journal_header_t;

static bool journal_read_header(spiralfs_t *fs, journal_header_t *out) {
    uint8_t h[512];
    if (!dev_read(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS, 1, h)) return false;
    if (get32(h) != SF_JOURNAL_MAGIC) {
        /* A zeroed header means the journal has never been used. */
        out->seq = out->count = out->state = 0;
        return true;
    }
    uint32_t crc = get32(h + 20);
    uint8_t copy[512];
    memcpy(copy, h, sizeof copy);
    put32(copy + 20, 0);
    if (part_crc32(copy, 20) != crc) return false;
    out->seq = get32(h + 4);
    out->count = get32(h + 8);
    out->state = get32(h + 12);
    if (out->count > SF_JOURNAL_RECORDS) return false;
    if (out->state > 2) return false;
    return true;
}

static int journal_record_offset(uint32_t index) {
    return (int)(1 + index * SF_RECORD_SECTORS);
}

/* Apply a committed journal.  Called only from mount, before any staged
 * transaction exists. */
static int journal_replay(spiralfs_t *fs) {
    journal_header_t jh;
    if (!journal_read_header(fs, &jh)) return -EIO;
    fs->seq = jh.seq;

    if (jh.state == 0) return 0;
    if (jh.count == 0 || jh.count > SF_JOURNAL_RECORDS) return -EIO;

    if (jh.state == 1) {
        /* Pending without a commit record: the writer died mid-transaction.
         * Discard it; the old metadata is still authoritative. */
        return journal_write_header(fs, 0, 0);
    }

    /* state == 2: the commit sector is durable.  Verify every record before
     * touching the metadata, so one corrupt record rejects the whole replay
     * instead of applying half a transaction. */
    for (uint32_t i = 0; i < jh.count; i++) {
        uint8_t hdr[512];
        int off = journal_record_offset(i);
        if (!dev_read(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off,
                      1, hdr))
            return -EIO;
        uint32_t target = get32(hdr);
        uint32_t want = get32(hdr + 4);
        if (target >= fs->sb.block_count) return -EIO;
        if (!dev_read(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off + 1,
                      SF_SECTORS, fs->scratch))
            return -EIO;
        if (part_crc32(fs->scratch, SF_BLOCK) != want) return -EIO;
    }

    for (uint32_t i = 0; i < jh.count; i++) {
        uint8_t hdr[512];
        int off = journal_record_offset(i);
        if (!dev_read(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off,
                      1, hdr))
            return -EIO;
        uint32_t target = get32(hdr);
        if (!dev_read(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off + 1,
                      SF_SECTORS, fs->scratch))
            return -EIO;
        if (!dev_write(fs, (uint64_t)target * SF_SECTORS, SF_SECTORS, fs->scratch))
            return -EIO;
    }
    if (fs->dev->flush) fs->dev->flush(fs->dev);
    fs->replays++;
    return journal_write_header(fs, 0, 0);
}

/* --------------------------------------------------------------- commits */

/* Stage the superblock as block 0.  Every commit does this, so the free
 * counters and the journal sequence move together. */
static int stage_super(spiralfs_t *fs) {
    fs->sb.crc = super_crc(&fs->sb);
    uint8_t *b = sf_block_dirty(fs, 0);
    if (!b) return -ENOMEM;
    memset(b, 0, SF_BLOCK);
    memcpy(b, &fs->sb, sizeof fs->sb);
    return 0;
}

static int commit(spiralfs_t *fs) {
#ifdef SPIRAL_SELFTEST
    if (spiralfs_test_hook) spiralfs_test_hook(0);
#endif
    if (fs->nrec == 0) return 0;
    if (stage_super(fs) < 0) return -ENOMEM;

    uint32_t count = (uint32_t)fs->nrec;
    if (count > SF_JOURNAL_RECORDS) return -EIO;

    int rc = journal_write_header(fs, count, 1);
    if (rc < 0) return rc;
#ifdef SPIRAL_SELFTEST
    if (spiralfs_test_hook) spiralfs_test_hook(SPIRALFS_HOOK_PENDING);
#endif

    for (uint32_t i = 0; i < count; i++) {
        uint8_t hdr[512];
        memset(hdr, 0, sizeof hdr);
        put32(hdr, fs->rec[i].block);
        put32(hdr + 4, part_crc32(fs->rec[i].data, SF_BLOCK));
        int off = journal_record_offset(i);
        if (!dev_write(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off,
                       1, hdr))
            return -EIO;
        if (!dev_write(fs, (uint64_t)fs->sb.journal_start * SF_SECTORS + (uint64_t)off + 1,
                       SF_SECTORS, fs->rec[i].data))
            return -EIO;
    }
#ifdef SPIRAL_SELFTEST
    if (spiralfs_test_hook) spiralfs_test_hook(SPIRALFS_HOOK_RECORDS);
#endif

    rc = journal_write_header(fs, count, 2);
    if (rc < 0) return rc;
#ifdef SPIRAL_SELFTEST
    if (spiralfs_test_hook) spiralfs_test_hook(SPIRALFS_HOOK_COMMIT);
#endif

    for (uint32_t i = 0; i < count; i++) {
        if (!dev_write(fs, (uint64_t)fs->rec[i].block * SF_SECTORS, SF_SECTORS,
                       fs->rec[i].data))
            return -EIO;
    }
    if (fs->dev->flush) fs->dev->flush(fs->dev);
    rc = journal_write_header(fs, 0, 0);
    if (rc < 0) return rc;
#ifdef SPIRAL_SELFTEST
    if (spiralfs_test_hook) spiralfs_test_hook(SPIRALFS_HOOK_DONE);
#endif

    fs->seq++;
    fs->nrec = 0;
    return 0;
}

static void tx_begin(spiralfs_t *fs) {
    fs->nrec = 0;
    fs->saved = fs->sb;
}

/* Finish an operation: commit on success, discard the staged blocks and
 * restore the free counters on failure so the in-memory superblock never
 * disagrees with the disk. */
static int tx_end(spiralfs_t *fs, int rc) {
    if (rc < 0) {
        fs->nrec = 0;
        fs->sb = fs->saved;
        return rc;
    }
    rc = commit(fs);
    if (rc < 0) {
        fs->nrec = 0;
        fs->sb = fs->saved;
    }
    return rc;
}

/* --------------------------------------------------------------- bitmaps */

static int alloc_block(spiralfs_t *fs, uint32_t *out) {
    uint8_t *map = sf_block_dirty(fs, SF_BLOCK_BITMAP);
    if (!map) return -ENOMEM;
    for (uint32_t i = fs->sb.data_start; i < fs->sb.block_count; i++) {
        if (bit_get(map, i)) continue;
        bit_set(map, i, true);
        if (fs->sb.free_blocks) fs->sb.free_blocks--;
        *out = i;
        return 0;
    }
    return -ENOMEM;
}

static int free_block(spiralfs_t *fs, uint32_t blk) {
    if (blk < fs->sb.data_start || blk >= fs->sb.block_count) return -EIO;
    uint8_t *map = sf_block_dirty(fs, SF_BLOCK_BITMAP);
    if (!map) return -ENOMEM;
    if (!bit_get(map, blk)) return -EIO;
    bit_set(map, blk, false);
    fs->sb.free_blocks++;
    return 0;
}

static int alloc_inode(spiralfs_t *fs, uint32_t *out) {
    uint8_t *map = sf_block_dirty(fs, SF_INODE_BITMAP);
    if (!map) return -ENOMEM;
    for (uint32_t i = 2; i < fs->sb.inode_count; i++) {
        if (bit_get(map, i)) continue;
        bit_set(map, i, true);
        if (fs->sb.free_inodes) fs->sb.free_inodes--;
        *out = i;
        return 0;
    }
    return -ENOMEM;
}

static int free_inode(spiralfs_t *fs, uint32_t ino) {
    if (ino < 2 || ino >= fs->sb.inode_count) return -EIO;
    uint8_t *map = sf_block_dirty(fs, SF_INODE_BITMAP);
    if (!map) return -ENOMEM;
    if (!bit_get(map, ino)) return -EIO;
    bit_set(map, ino, false);
    fs->sb.free_inodes++;
    return 0;
}

/* ---------------------------------------------------------------- inodes */

static int inode_read(spiralfs_t *fs, uint32_t ino, sf_inode_t *out) {
    if (ino >= fs->sb.inode_count) return -EINVAL;
    uint32_t blk = fs->sb.inode_table + ino / SF_INODES_PER_BLK;
    if (!sf_block_read(fs, blk, fs->scratch)) return -EIO;
    memcpy(out, fs->scratch + (ino % SF_INODES_PER_BLK) * SF_INODE_SIZE, sizeof *out);
    return out->mode ? 0 : -ENOENT;
}

static int inode_write(spiralfs_t *fs, uint32_t ino, const sf_inode_t *in) {
    if (ino >= fs->sb.inode_count) return -EINVAL;
    uint32_t blk = fs->sb.inode_table + ino / SF_INODES_PER_BLK;
    uint8_t *b = sf_block_dirty(fs, blk);
    if (!b) return -ENOMEM;
    memcpy(b + (ino % SF_INODES_PER_BLK) * SF_INODE_SIZE, in, sizeof *in);
    return 0;
}

static uint32_t inode_data_blocks(const sf_inode_t *in) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < SF_DIRECT; i++) if (in->blocks[i]) n++;
    return n;
}

static int free_inode_data(spiralfs_t *fs, const sf_inode_t *in) {
    for (uint32_t i = 0; i < SF_DIRECT; i++) {
        if (!in->blocks[i]) continue;
        int rc = free_block(fs, in->blocks[i]);
        if (rc < 0) return rc;
    }
    return 0;
}

/* ------------------------------------------------------------ directories */

static int dir_find(spiralfs_t *fs, uint32_t dir, const char *name,
                    uint32_t *ino_out, uint8_t *type_out) {
    sf_inode_t in;
    int rc = inode_read(fs, dir, &in);
    if (rc < 0) return rc;
    if (in.mode != SF_DIR) return -ENOTDIR;
    size_t nlen = strlen(name);
    if (!nlen || nlen > SF_NAME_MAX) return -ENOENT;
    uint32_t nblocks = (in.size + SF_BLOCK - 1) / SF_BLOCK;
    for (uint32_t i = 0; i < nblocks && i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        if (!sf_block_read(fs, in.blocks[i], fs->scratch)) return -EIO;
        for (uint32_t s = 0; s < SF_DIRENTS_PER_BLK; s++) {
            const sf_dirent_t *de = (const sf_dirent_t *)(fs->scratch + s * SF_DIRENT_SIZE);
            if (!de->inode || de->namelen != nlen) continue;
            if (!memcmp(de->name, name, nlen)) {
                if (ino_out) *ino_out = de->inode;
                if (type_out) *type_out = de->type;
                return 0;
            }
        }
    }
    return -ENOENT;
}

static int dir_add(spiralfs_t *fs, uint32_t dir, const char *name,
                   uint32_t child, uint8_t type) {
    sf_inode_t in;
    int rc = inode_read(fs, dir, &in);
    if (rc < 0) return rc;
    if (in.mode != SF_DIR) return -ENOTDIR;
    size_t nlen = strlen(name);
    if (!nlen || nlen > SF_NAME_MAX) return -ENAMETOOLONG;

    uint32_t nblocks = (in.size + SF_BLOCK - 1) / SF_BLOCK;
    for (uint32_t i = 0; i < nblocks && i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        if (!sf_block_read(fs, in.blocks[i], fs->scratch)) return -EIO;
        for (uint32_t s = 0; s < SF_DIRENTS_PER_BLK; s++) {
            const sf_dirent_t *de = (const sf_dirent_t *)(fs->scratch + s * SF_DIRENT_SIZE);
            if (de->inode) continue;
            uint8_t *b = sf_block_dirty(fs, in.blocks[i]);
            if (!b) return -ENOMEM;
            sf_dirent_t *slot = (sf_dirent_t *)(b + s * SF_DIRENT_SIZE);
            memset(slot, 0, sizeof *slot);
            slot->inode = child;
            slot->namelen = (uint8_t)nlen;
            slot->type = type;
            memcpy(slot->name, name, nlen);
            return 0;
        }
    }

    if (nblocks >= SF_DIRECT) return -ENOMEM;
    uint32_t blk;
    rc = alloc_block(fs, &blk);
    if (rc < 0) return rc;
    uint8_t *b = sf_block_dirty(fs, blk);
    if (!b) return -ENOMEM;
    memset(b, 0, SF_BLOCK);
    in.blocks[nblocks] = blk;
    in.size += SF_BLOCK;
    rc = inode_write(fs, dir, &in);
    if (rc < 0) return rc;
    sf_dirent_t *slot = (sf_dirent_t *)b;
    slot->inode = child;
    slot->namelen = (uint8_t)nlen;
    slot->type = type;
    memcpy(slot->name, name, nlen);
    return 0;
}

static int dir_remove(spiralfs_t *fs, uint32_t dir, const char *name) {
    sf_inode_t in;
    int rc = inode_read(fs, dir, &in);
    if (rc < 0) return rc;
    if (in.mode != SF_DIR) return -ENOTDIR;
    size_t nlen = strlen(name);
    uint32_t nblocks = (in.size + SF_BLOCK - 1) / SF_BLOCK;
    for (uint32_t i = 0; i < nblocks && i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        if (!sf_block_read(fs, in.blocks[i], fs->scratch)) return -EIO;
        for (uint32_t s = 0; s < SF_DIRENTS_PER_BLK; s++) {
            const sf_dirent_t *de = (const sf_dirent_t *)(fs->scratch + s * SF_DIRENT_SIZE);
            if (!de->inode || de->namelen != nlen) continue;
            if (memcmp(de->name, name, nlen)) continue;
            uint8_t *b = sf_block_dirty(fs, in.blocks[i]);
            if (!b) return -ENOMEM;
            memset(b + s * SF_DIRENT_SIZE, 0, SF_DIRENT_SIZE);
            return 0;
        }
    }
    return -ENOENT;
}

static bool dir_is_empty(spiralfs_t *fs, uint32_t dir) {
    sf_inode_t in;
    if (inode_read(fs, dir, &in) < 0 || in.mode != SF_DIR) return false;
    uint32_t nblocks = (in.size + SF_BLOCK - 1) / SF_BLOCK;
    for (uint32_t i = 0; i < nblocks && i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        if (!sf_block_read(fs, in.blocks[i], fs->scratch)) return false;
        for (uint32_t s = 0; s < SF_DIRENTS_PER_BLK; s++) {
            const sf_dirent_t *de = (const sf_dirent_t *)(fs->scratch + s * SF_DIRENT_SIZE);
            if (!de->inode) continue;
            if (de->namelen == 1 && de->name[0] == '.') continue;
            if (de->namelen == 2 && de->name[0] == '.' && de->name[1] == '.') continue;
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------- path walk */

static int resolve_parent(spiralfs_t *fs, const char *path, uint32_t *parent,
                          char *leaf, size_t cap) {
    if (!path || path[0] != '/') return -EINVAL;
    uint32_t cur = fs->sb.root_inode;
    const char *p = path;

    for (;;) {
        while (*p == '/') p++;
        if (!*p) return -EINVAL;
        char comp[SF_NAME_MAX + 1];
        size_t n = 0;
        while (p[n] && p[n] != '/') {
            if (n >= SF_NAME_MAX) return -ENAMETOOLONG;
            comp[n] = p[n];
            n++;
        }
        comp[n] = 0;
        p += n;
        while (*p == '/') p++;
        bool last = (*p == 0);

        if (!strcmp(comp, ".")) {
            if (last) return -EINVAL;
            continue;
        }
        if (!strcmp(comp, "..")) return -EINVAL;   /* no parent pointer */

        if (last) {
            if (n + 1 > cap) return -ENAMETOOLONG;
            memcpy(leaf, comp, n + 1);
            *parent = cur;
            return 0;
        }

        uint32_t next;
        uint8_t type;
        int rc = dir_find(fs, cur, comp, &next, &type);
        if (rc < 0) return rc;
        if (type != SF_DIR) return -ENOTDIR;
        cur = next;
    }
}

static int resolve_path(spiralfs_t *fs, const char *path, uint32_t *ino_out) {
    if (!path) return -EINVAL;
    if (!strcmp(path, "/")) {
        *ino_out = fs->sb.root_inode;
        return 0;
    }
    uint32_t parent;
    char leaf[SF_NAME_MAX + 1];
    int rc = resolve_parent(fs, path, &parent, leaf, sizeof leaf);
    if (rc < 0) return rc;
    return dir_find(fs, parent, leaf, ino_out, NULL);
}

/* ------------------------------------------------------------- operations */

static int create_inode(spiralfs_t *fs, const char *path, bool is_dir,
                        uint32_t *ino_out) {
    uint32_t parent;
    char leaf[SF_NAME_MAX + 1];
    int rc = resolve_parent(fs, path, &parent, leaf, sizeof leaf);
    if (rc < 0) return rc;

    uint32_t existing;
    if (dir_find(fs, parent, leaf, &existing, NULL) == 0) return -EEXIST;

    tx_begin(fs);
    uint32_t ino;
    rc = alloc_inode(fs, &ino);
    if (rc < 0) return tx_end(fs, rc);

    sf_inode_t in;
    memset(&in, 0, sizeof in);
    in.mode = is_dir ? SF_DIR : SF_FILE;
    in.links = 1;

    if (is_dir) {
        uint32_t blk;
        rc = alloc_block(fs, &blk);
        if (rc < 0) return tx_end(fs, rc);
        in.blocks[0] = blk;
        in.size = SF_BLOCK;
        uint8_t *b = sf_block_dirty(fs, blk);
        if (!b) return tx_end(fs, -ENOMEM);
        memset(b, 0, SF_BLOCK);
        sf_dirent_t *dot = (sf_dirent_t *)b;
        dot->inode = ino;
        dot->namelen = 1;
        dot->type = SF_DIR;
        dot->name[0] = '.';
        sf_dirent_t *dotdot = (sf_dirent_t *)(b + SF_DIRENT_SIZE);
        dotdot->inode = parent;
        dotdot->namelen = 2;
        dotdot->type = SF_DIR;
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';
    }

    rc = inode_write(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    rc = dir_add(fs, parent, leaf, ino, (uint8_t)(is_dir ? SF_DIR : SF_FILE));
    if (rc < 0) return tx_end(fs, rc);
    rc = tx_end(fs, 0);
    if (rc < 0) return rc;
    if (ino_out) *ino_out = ino;
    return 0;
}

int spiralfs_create(spiralfs_t *fs, const char *path, bool dir, uint32_t *ino) {
    if (!fs) return -EINVAL;
    return create_inode(fs, path, dir, ino);
}

int spiralfs_mkdir(spiralfs_t *fs, const char *path) {
    return spiralfs_create(fs, path, true, NULL);
}

static int write_chunk(spiralfs_t *fs, uint32_t ino, uint32_t first_block,
                       const uint8_t *buf, uint32_t nblocks, uint64_t off,
                       uint64_t end) {
    tx_begin(fs);
    sf_inode_t in;
    int rc = inode_read(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    if (in.mode == SF_DIR) return tx_end(fs, -EISDIR);

    for (uint32_t i = 0; i < nblocks; i++) {
        uint32_t bi = first_block + i;
        if (bi >= SF_DIRECT) return tx_end(fs, -EFBIG);
        if (!in.blocks[bi]) {
            uint32_t blk;
            rc = alloc_block(fs, &blk);
            if (rc < 0) return tx_end(fs, rc);
            in.blocks[bi] = blk;
            uint8_t *zero = sf_block_dirty(fs, blk);
            if (!zero) return tx_end(fs, -ENOMEM);
            memset(zero, 0, SF_BLOCK);
        }
        uint8_t *blk = sf_block_dirty(fs, in.blocks[bi]);
        if (!blk) return tx_end(fs, -ENOMEM);
        uint64_t block_start = (uint64_t)bi * SF_BLOCK;
        uint64_t seg_start = off > block_start ? off : block_start;
        uint64_t seg_end = end < block_start + SF_BLOCK ? end : block_start + SF_BLOCK;
        if (seg_end > seg_start)
            memcpy(blk + (seg_start - block_start), buf + (seg_start - off),
                   (size_t)(seg_end - seg_start));
    }

    if (in.size < end) in.size = (uint32_t)end;
    rc = inode_write(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    return tx_end(fs, 0);
}

int spiralfs_write(spiralfs_t *fs, const char *path, uint64_t off,
                   const void *buf, size_t len) {
    if (!fs || (!buf && len)) return -EINVAL;
    uint32_t ino;
    int rc = resolve_path(fs, path, &ino);
    if (rc < 0) return rc;
    if (len == 0) return 0;
    if (off + len > SF_MAX_FILE) return -EFBIG;

    const uint8_t *p = buf;
    uint64_t end = off + len;
    uint64_t pos = off;
    while (pos < end) {
        uint32_t bi = (uint32_t)(pos / SF_BLOCK);
        uint32_t nblocks = 1;
        uint64_t chunk_end = (uint64_t)(bi + 1) * SF_BLOCK;
        while (nblocks < SF_WRITE_CHUNK && chunk_end < end) {
            nblocks++;
            chunk_end += SF_BLOCK;
        }
        if (chunk_end > end) chunk_end = end;
        if (bi + nblocks > SF_DIRECT) return -EFBIG;

        rc = write_chunk(fs, ino, bi, p, nblocks, pos, chunk_end);
        if (rc < 0) return rc;
        p += chunk_end - pos;
        pos = chunk_end;
    }
    return (int)len;
}

long spiralfs_read(spiralfs_t *fs, const char *path, uint64_t off,
                   void *buf, size_t len) {
    if (!fs || !buf) return -EINVAL;
    uint32_t ino;
    int rc = resolve_path(fs, path, &ino);
    if (rc < 0) return rc;
    sf_inode_t in;
    rc = inode_read(fs, ino, &in);
    if (rc < 0) return rc;
    if (in.mode == SF_DIR) return -EISDIR;
    if (off >= in.size) return 0;
    if (off + len > in.size) len = (size_t)(in.size - off);

    uint8_t *dst = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t bi = (uint32_t)(pos / SF_BLOCK);
        uint32_t in_block = (uint32_t)(pos % SF_BLOCK);
        uint32_t take = SF_BLOCK - in_block;
        if (take > len - done) take = (uint32_t)(len - done);
        if (bi >= SF_DIRECT || !in.blocks[bi]) {
            memset(dst + done, 0, take);
        } else {
            if (!sf_block_read(fs, in.blocks[bi], fs->scratch)) return -EIO;
            memcpy(dst + done, fs->scratch + in_block, take);
        }
        done += take;
    }
    return (long)len;
}

int spiralfs_truncate(spiralfs_t *fs, const char *path, uint64_t size) {
    if (!fs) return -EINVAL;
    uint32_t ino;
    int rc = resolve_path(fs, path, &ino);
    if (rc < 0) return rc;
    if (size > SF_MAX_FILE) return -EFBIG;

    tx_begin(fs);
    sf_inode_t in;
    rc = inode_read(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    if (in.mode == SF_DIR) return tx_end(fs, -EISDIR);

    uint32_t keep = (uint32_t)((size + SF_BLOCK - 1) / SF_BLOCK);
    for (uint32_t i = keep; i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        rc = free_block(fs, in.blocks[i]);
        if (rc < 0) return tx_end(fs, rc);
        in.blocks[i] = 0;
    }
    if (size < in.size && (size % SF_BLOCK) != 0 && keep > 0 && keep <= SF_DIRECT) {
        uint32_t blk = in.blocks[keep - 1];
        if (blk) {
            uint8_t *b = sf_block_dirty(fs, blk);
            if (!b) return tx_end(fs, -ENOMEM);
            memset(b + (size % SF_BLOCK), 0, SF_BLOCK - (size % SF_BLOCK));
        }
    }
    in.size = (uint32_t)size;
    rc = inode_write(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    return tx_end(fs, 0);
}

int spiralfs_unlink(spiralfs_t *fs, const char *path) {
    if (!fs) return -EINVAL;
    uint32_t parent;
    char leaf[SF_NAME_MAX + 1];
    int rc = resolve_parent(fs, path, &parent, leaf, sizeof leaf);
    if (rc < 0) return rc;
    if (parent == fs->sb.root_inode && (!strcmp(leaf, ".") || !strcmp(leaf, "..")))
        return -EINVAL;

    uint32_t ino;
    uint8_t type;
    rc = dir_find(fs, parent, leaf, &ino, &type);
    if (rc < 0) return rc;

    tx_begin(fs);
    sf_inode_t in;
    rc = inode_read(fs, ino, &in);
    if (rc < 0) return tx_end(fs, rc);
    if (in.mode == SF_DIR && !dir_is_empty(fs, ino))
        return tx_end(fs, -ENOTEMPTY);

    rc = dir_remove(fs, parent, leaf);
    if (rc < 0) return tx_end(fs, rc);
    if (in.links > 0) in.links--;
    if (in.links == 0) {
        rc = free_inode_data(fs, &in);
        if (rc < 0) return tx_end(fs, rc);
        sf_inode_t empty;
        memset(&empty, 0, sizeof empty);
        rc = inode_write(fs, ino, &empty);
        if (rc < 0) return tx_end(fs, rc);
        rc = free_inode(fs, ino);
        if (rc < 0) return tx_end(fs, rc);
    } else {
        rc = inode_write(fs, ino, &in);
        if (rc < 0) return tx_end(fs, rc);
    }
    return tx_end(fs, 0);
}

int spiralfs_rename(spiralfs_t *fs, const char *from, const char *to) {
    if (!fs) return -EINVAL;
    uint32_t from_parent, to_parent;
    char from_leaf[SF_NAME_MAX + 1], to_leaf[SF_NAME_MAX + 1];
    int rc = resolve_parent(fs, from, &from_parent, from_leaf, sizeof from_leaf);
    if (rc < 0) return rc;
    rc = resolve_parent(fs, to, &to_parent, to_leaf, sizeof to_leaf);
    if (rc < 0) return rc;

    uint32_t ino;
    uint8_t type;
    rc = dir_find(fs, from_parent, from_leaf, &ino, &type);
    if (rc < 0) return rc;
    if (dir_find(fs, to_parent, to_leaf, NULL, NULL) == 0) return -EEXIST;

    tx_begin(fs);
    rc = dir_add(fs, to_parent, to_leaf, ino, type);
    if (rc < 0) return tx_end(fs, rc);
    rc = dir_remove(fs, from_parent, from_leaf);
    if (rc < 0) return tx_end(fs, rc);
    return tx_end(fs, 0);
}

int spiralfs_list(spiralfs_t *fs, const char *path, spiralfs_dirent_t *out,
                  int max) {
    if (!fs || !out || max <= 0) return -EINVAL;
    uint32_t dir;
    int rc = resolve_path(fs, path, &dir);
    if (rc < 0) return rc;
    sf_inode_t in;
    rc = inode_read(fs, dir, &in);
    if (rc < 0) return rc;
    if (in.mode != SF_DIR) return -ENOTDIR;

    int n = 0;
    uint32_t nblocks = (in.size + SF_BLOCK - 1) / SF_BLOCK;
    for (uint32_t i = 0; i < nblocks && i < SF_DIRECT; i++) {
        if (!in.blocks[i]) continue;
        if (!sf_block_read(fs, in.blocks[i], fs->scratch)) return -EIO;
        for (uint32_t s = 0; s < SF_DIRENTS_PER_BLK; s++) {
            /* Copy the entry out before reading an inode: inode_read() uses
             * the same scratch block. */
            sf_dirent_t de;
            memcpy(&de, fs->scratch + s * SF_DIRENT_SIZE, sizeof de);
            if (!de.inode) continue;
            if (de.namelen == 1 && de.name[0] == '.') continue;
            if (de.namelen == 2 && de.name[0] == '.' && de.name[1] == '.') continue;
            if (n >= max) return n;
            memset(&out[n], 0, sizeof out[n]);
            size_t nl = de.namelen;
            if (nl > sizeof out[n].name - 1) nl = sizeof out[n].name - 1;
            memcpy(out[n].name, de.name, nl);
            out[n].inode = de.inode;
            out[n].type = de.type;
            out[n].size = 0;
            n++;
        }
    }

    /* Sizes are read after every directory block has been scanned: inode_read
     * uses the same scratch block as the scan above. */
    for (int i = 0; i < n; i++) {
        sf_inode_t child;
        if (inode_read(fs, out[i].inode, &child) == 0) out[i].size = child.size;
    }
    return n;
}

int spiralfs_stat(spiralfs_t *fs, const char *path, spiralfs_stat_t *out) {
    if (!fs || !out) return -EINVAL;
    uint32_t ino;
    int rc = resolve_path(fs, path, &ino);
    if (rc < 0) return rc;
    sf_inode_t in;
    rc = inode_read(fs, ino, &in);
    if (rc < 0) return rc;
    out->inode = ino;
    out->type = (uint8_t)in.mode;
    out->links = in.links;
    out->size = in.size;
    out->blocks = inode_data_blocks(&in);
    return 0;
}

int spiralfs_statfs(spiralfs_t *fs, uint64_t *blocks, uint64_t *free_blocks,
                    uint64_t *files, uint64_t *journal_replays) {
    if (!fs) return -EINVAL;
    if (blocks) *blocks = fs->sb.block_count;
    if (free_blocks) *free_blocks = fs->sb.free_blocks;
    if (files) *files = fs->sb.inode_count;
    if (journal_replays) *journal_replays = fs->replays;
    return 0;
}

/* ---------------------------------------------------------- format/mount */

static bool valid_super(const sf_super_t *sb, uint32_t device_blocks) {
    if (sb->magic != SF_MAGIC || sb->version != SF_VERSION) return false;
    if (sb->block_size != SF_BLOCK) return false;
    if (sb->block_count < SF_DATA_START + 2 || sb->block_count > device_blocks)
        return false;
    if (sb->crc != super_crc(sb)) return false;
    if (sb->inode_count < 3 || sb->inode_count > 4096) return false;
    uint32_t table_blocks = (sb->inode_count * SF_INODE_SIZE + SF_BLOCK - 1) / SF_BLOCK;
    if (table_blocks != sb->inode_table_blocks) return false;
    if (sb->inode_table < 1 || sb->inode_table + table_blocks > sb->block_count)
        return false;
    if (sb->inode_bitmap >= sb->block_count || sb->block_bitmap >= sb->block_count)
        return false;
    if (sb->journal_start < 1 || sb->journal_blocks < SF_JOURNAL_RECORDS * SF_RECORD_SECTORS / SF_SECTORS + 1)
        return false;
    if (sb->journal_start + sb->journal_blocks > sb->block_count) return false;
    if (sb->data_start != sb->journal_start + sb->journal_blocks) return false;
    if (sb->data_start >= sb->block_count) return false;
    if (sb->root_inode >= sb->inode_count) return false;
    if (sb->free_blocks > sb->block_count) return false;
    if (sb->free_inodes > sb->inode_count) return false;
    return true;
}

int spiralfs_format(block_dev_t *dev, uint64_t start_lba, uint64_t sectors) {
    if (!dev || !dev->write) return -EINVAL;
    uint32_t blocks = (uint32_t)(sectors / SF_SECTORS);
    if (blocks < SF_DATA_START + 8) return -ENOMEM;

    spiralfs_t *fs = kzalloc(sizeof *fs);
    if (!fs) return -ENOMEM;
    fs->dev = dev;
    fs->start_lba = start_lba;
    fs->block_count = blocks;

    sf_super_t *sb = &fs->sb;
    memset(sb, 0, sizeof *sb);
    sb->magic = SF_MAGIC;
    sb->version = SF_VERSION;
    sb->block_size = SF_BLOCK;
    sb->block_count = blocks;
    sb->inode_count = SF_INODE_COUNT;
    sb->inode_table = SF_INODE_TABLE;
    sb->inode_table_blocks = SF_INODE_BLOCKS;
    sb->inode_bitmap = SF_INODE_BITMAP;
    sb->block_bitmap = SF_BLOCK_BITMAP;
    sb->journal_start = SF_JOURNAL_START;
    sb->journal_blocks = SF_JOURNAL_BLOCKS;
    sb->data_start = SF_DATA_START;
    sb->root_inode = 1;
    sb->free_blocks = blocks - SF_DATA_START - 1;   /* root directory block */
    sb->free_inodes = SF_INODE_COUNT - 2;
    sb->crc = super_crc(sb);

    uint8_t *zero = kzalloc(SF_BLOCK);
    if (!zero) { kfree(fs); return -ENOMEM; }

    int rc = 0;
    if (!dev_write(fs, 0, SF_SECTORS, zero)) rc = -EIO;
    if (!rc) {
        memcpy(zero, sb, sizeof *sb);
        if (!dev_write(fs, 0, SF_SECTORS, zero)) rc = -EIO;
    }
    if (!rc) {
        memset(zero, 0, SF_BLOCK);
        bit_set(zero, 0, true);
        bit_set(zero, 1, true);
        if (!dev_write(fs, (uint64_t)SF_INODE_BITMAP * SF_SECTORS, SF_SECTORS, zero))
            rc = -EIO;
    }
    if (!rc) {
        memset(zero, 0, SF_BLOCK);
        for (uint32_t i = 0; i <= SF_DATA_START; i++) bit_set(zero, i, true);
        if (!dev_write(fs, (uint64_t)SF_BLOCK_BITMAP * SF_SECTORS, SF_SECTORS, zero))
            rc = -EIO;
    }
    if (!rc) {
        memset(zero, 0, SF_BLOCK);
        for (uint32_t i = 0; !rc && i < SF_INODE_BLOCKS; i++)
            if (!dev_write(fs, (uint64_t)(SF_INODE_TABLE + i) * SF_SECTORS, SF_SECTORS, zero))
                rc = -EIO;
    }
    if (!rc) {
        memset(zero, 0, SF_BLOCK);
        /* Inode 0 is reserved; the root directory lives in inode 1. */
        sf_inode_t *root = (sf_inode_t *)(zero + SF_INODE_SIZE);
        root->mode = SF_DIR;
        root->links = 2;
        root->size = SF_BLOCK;
        root->blocks[0] = SF_DATA_START;
        if (!dev_write(fs, (uint64_t)SF_INODE_TABLE * SF_SECTORS, SF_SECTORS, zero))
            rc = -EIO;
    }
    if (!rc) {
        memset(zero, 0, SF_BLOCK);
        sf_dirent_t *dot = (sf_dirent_t *)zero;
        dot->inode = 1;
        dot->namelen = 1;
        dot->type = SF_DIR;
        dot->name[0] = '.';
        sf_dirent_t *dotdot = (sf_dirent_t *)(zero + SF_DIRENT_SIZE);
        dotdot->inode = 1;
        dotdot->namelen = 2;
        dotdot->type = SF_DIR;
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';
        if (!dev_write(fs, (uint64_t)SF_DATA_START * SF_SECTORS, SF_SECTORS, zero))
            rc = -EIO;
    }
    if (!rc) fs->seq = 0;
    if (!rc) rc = journal_write_header(fs, 0, 0);
    if (!rc && dev->flush) dev->flush(dev);

    kfree(zero);
    kfree(fs);
    return rc;
}

spiralfs_t *spiralfs_mount(block_dev_t *dev, uint64_t start_lba, uint64_t sectors) {
    if (!dev || !dev->read) return NULL;
    uint32_t blocks = (uint32_t)(sectors / SF_SECTORS);
    if (blocks < SF_DATA_START + 2) return NULL;

    spiralfs_t *fs = kzalloc(sizeof *fs);
    if (!fs) return NULL;
    fs->dev = dev;
    fs->start_lba = start_lba;
    fs->block_count = blocks;

    if (!sf_raw_block(fs, 0, fs->scratch)) { kfree(fs); return NULL; }
    memcpy(&fs->sb, fs->scratch, sizeof fs->sb);
    if (!valid_super(&fs->sb, blocks)) { kfree(fs); return NULL; }

    if (journal_replay(fs) < 0) { kfree(fs); return NULL; }

    /* Replay may have written a newer superblock. */
    if (!sf_raw_block(fs, 0, fs->scratch)) { kfree(fs); return NULL; }
    memcpy(&fs->sb, fs->scratch, sizeof fs->sb);
    if (!valid_super(&fs->sb, blocks)) { kfree(fs); return NULL; }
    fs->block_count = fs->sb.block_count;
    return fs;
}

void spiralfs_unmount(spiralfs_t *fs) { kfree(fs); }

/* ------------------------------------------------------- import / export */

static int import_walk(spiralfs_t *fs, fs_node *dir, const char *prefix,
                       int depth) {
    if (depth > 16) return -EINVAL;
    for (fs_node *c = dir->children; c; c = c->next) {
        char path[256];
        int n = ksnprintf(path, sizeof path, "%s/%s", prefix, c->name);
        if (n < 0 || (size_t)n >= sizeof path) return -ENAMETOOLONG;
        if (c->type == FS_DIR) {
            int rc = spiralfs_mkdir(fs, path);
            if (rc < 0 && rc != -EEXIST) return rc;
            rc = import_walk(fs, c, path, depth + 1);
            if (rc < 0) return rc;
        } else {
            int rc = spiralfs_create(fs, path, false, NULL);
            if (rc < 0 && rc != -EEXIST) return rc;
            if (c->size) {
                rc = spiralfs_truncate(fs, path, 0);
                if (rc < 0) return rc;
                rc = spiralfs_write(fs, path, 0, c->data, c->size);
                if (rc < 0) return rc;
            }
        }
    }
    return 0;
}

int spiralfs_import_tree(spiralfs_t *fs, fs_node *root) {
    if (!fs || !root) return -EINVAL;
    return import_walk(fs, root, "", 0);
}

static int export_walk(spiralfs_t *fs, const char *src, fs_node *dst, int depth) {
    if (depth > 16) return -EINVAL;
    spiralfs_dirent_t entries[32];
    int n = spiralfs_list(fs, src, entries, (int)ARRAY_LEN(entries));
    if (n < 0) return n;
    for (int i = 0; i < n; i++) {
        char path[256];
        int plen = ksnprintf(path, sizeof path, "%s/%s", src, entries[i].name);
        if (plen < 0 || (size_t)plen >= sizeof path) return -ENAMETOOLONG;
        if (entries[i].type == SF_DIR) {
            int rc = fs_mkdir_at(dst, entries[i].name);
            if (rc < 0) return rc;
            fs_node *child = fs_child(dst, entries[i].name);
            if (!child) return -EIO;
            rc = export_walk(fs, path, child, depth + 1);
            if (rc < 0) return rc;
        } else {
            fs_node *file = NULL;
            int rc = fs_create_at(dst, entries[i].name, &file);
            if (rc < 0) return rc;
            uint32_t ino;
            rc = resolve_path(fs, path, &ino);
            if (rc < 0) return rc;
            sf_inode_t in;
            rc = inode_read(fs, ino, &in);
            if (rc < 0) return rc;
            if (in.size) {
                uint8_t *data = kzalloc(in.size);
                if (!data) return -ENOMEM;
                long got = spiralfs_read(fs, path, 0, data, in.size);
                if (got != (long)in.size) { kfree(data); return -EIO; }
                ssize_t wrote = fs_write(file, 0, data, in.size);
                kfree(data);
                if (wrote != (ssize_t)in.size) return -ENOMEM;
            }
        }
    }
    return 0;
}

int spiralfs_export_tree(spiralfs_t *fs, fs_node *root) {
    if (!fs || !root) return -EINVAL;
    return export_walk(fs, "/", root, 0);
}

/* Remove volume entries that the live tree no longer has, then import what is
 * left.  An installed system writes back through this: the tree in memory is
 * authoritative, so a file deleted there must not reappear after a reboot. */
static int prune_walk(spiralfs_t *fs, const char *path, fs_node *dir, int depth) {
    if (depth > 16) return -EINVAL;
    spiralfs_dirent_t entries[32];
    int n = spiralfs_list(fs, path, entries, (int)ARRAY_LEN(entries));
    if (n < 0) return n;
    for (int i = 0; i < n; i++) {
        char child_path[256];
        int plen = ksnprintf(child_path, sizeof child_path, "%s/%s", path, entries[i].name);
        if (plen < 0 || (size_t)plen >= sizeof child_path) return -ENAMETOOLONG;
        fs_node *child = fs_child(dir, entries[i].name);
        if (!child) {
            int rc = spiralfs_unlink(fs, child_path);
            if (rc < 0 && rc != -ENOENT) return rc;
            continue;
        }
        bool volume_dir = entries[i].type == SF_DIR;
        bool tree_dir = child->type == FS_DIR;
        if (volume_dir != tree_dir) {
            int rc = spiralfs_unlink(fs, child_path);
            if (rc < 0) return rc;      /* a non-empty directory cannot change type */
            continue;
        }
        if (volume_dir) {
            int rc = prune_walk(fs, child_path, child, depth + 1);
            if (rc < 0) return rc;
        }
    }
    return 0;
}

int spiralfs_sync_tree(spiralfs_t *fs, fs_node *root) {
    if (!fs || !root) return -EINVAL;
    int rc = prune_walk(fs, "/", root, 0);
    if (rc < 0) return rc;
    return import_walk(fs, root, "", 0);
}

/* ------------------------------------------------------------------ tests */

#ifdef SPIRAL_SELFTEST

#define FS_TEST_SECTORS 1024u
#define FS_TEST_BYTES   (FS_TEST_SECTORS * 512u)

typedef struct {
    uint8_t *mem;
    uint64_t sectors;
    uint32_t writes;
} fsdisk_t;

static bool fsd_read(block_dev_t *dev, uint64_t lba, uint32_t count, void *buf) {
    fsdisk_t *d = dev->priv;
    if (lba + count > d->sectors) return false;
    memcpy(buf, d->mem + lba * 512, (size_t)count * 512);
    return true;
}

static bool fsd_write(block_dev_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    fsdisk_t *d = dev->priv;
    if (lba + count > d->sectors) return false;
    memcpy(d->mem + lba * 512, buf, (size_t)count * 512);
    d->writes++;
    return true;
}

static bool fsd_flush(block_dev_t *dev) { UNUSED(dev); return true; }

static uint8_t *fs_mem;
static uint8_t *fs_snap;
static uint8_t *fs_snap2;   /* the committed snapshot, kept across later cases */
static block_dev_t fs_dev;
static fsdisk_t fs_disk;
static int fs_hook_point;
static bool fs_hook_armed;

static void fs_test_hook(int point) {
    if (!fs_hook_armed || point != fs_hook_point) return;
    memcpy(fs_snap, fs_mem, FS_TEST_BYTES);
    fs_hook_armed = false;
}

static void fs_device_reset(void) {
    memset(fs_mem, 0, FS_TEST_BYTES);
    memset(&fs_disk, 0, sizeof fs_disk);
    fs_disk.mem = fs_mem;
    fs_disk.sectors = FS_TEST_SECTORS;
    memset(&fs_dev, 0, sizeof fs_dev);
    fs_dev.used = true;
    fs_dev.driver = "mem";
    fs_dev.name[0] = 'f';
    fs_dev.name[1] = 'd';
    fs_dev.sectors = FS_TEST_SECTORS;
    fs_dev.sector_size = 512;
    fs_dev.priv = &fs_disk;
    fs_dev.read = fsd_read;
    fs_dev.write = fsd_write;
    fs_dev.flush = fsd_flush;
    fs_hook_armed = false;
}

static spiralfs_t *fs_new(void) {
    fs_device_reset();
    if (spiralfs_format(&fs_dev, 0, FS_TEST_SECTORS) < 0) return NULL;
    return spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
}

static bool fs_basic(void) {
    spiralfs_t *fs = fs_new();
    if (!fs) { kprintf("  fs basic: format/mount\n"); return false; }
    bool ok = true;
    int step = 0;
#define FSTEP(x) do { \
        step++; \
        if (!(x)) { kprintf("  fs basic: step %d failed\n", step); ok = false; } \
    } while (0)

    uint64_t blocks = 0, freeb = 0, files = 0, replays = 0;
    FSTEP(spiralfs_statfs(fs, &blocks, &freeb, &files, &replays) == 0);
    FSTEP(blocks == 128 && freeb == 96 && files == 128);

    FSTEP(spiralfs_mkdir(fs, "/etc") == 0);
    FSTEP(spiralfs_mkdir(fs, "/home") == 0);
    FSTEP(spiralfs_mkdir(fs, "/etc") == -EEXIST);
    FSTEP(spiralfs_create(fs, "/etc/motd", false, NULL) == 0);
    FSTEP(spiralfs_write(fs, "/etc/motd", 0, "hello journal", 13) == 13);

    char buf[32];
    memset(buf, 0, sizeof buf);
    FSTEP(spiralfs_read(fs, "/etc/motd", 0, buf, 13) == 13);
    FSTEP(!memcmp(buf, "hello journal", 13));

    spiralfs_stat_t st;
    FSTEP(spiralfs_stat(fs, "/etc/motd", &st) == 0);
    FSTEP(st.size == 13 && st.type == SF_FILE && st.blocks == 1);

    spiralfs_dirent_t de[8];
    int n = spiralfs_list(fs, "/etc", de, 8);
    FSTEP(n == 1);
    FSTEP(n == 1 && !strcmp(de[0].name, "motd") && de[0].size == 13);

    FSTEP(spiralfs_rename(fs, "/etc/motd", "/etc/msg") == 0);
    FSTEP(spiralfs_stat(fs, "/etc/motd", &st) < 0);
    FSTEP(spiralfs_read(fs, "/etc/msg", 0, buf, 13) == 13);

    FSTEP(spiralfs_truncate(fs, "/etc/msg", 5) == 0);
    FSTEP(spiralfs_stat(fs, "/etc/msg", &st) == 0 && st.size == 5);
    memset(buf, 0, sizeof buf);
    FSTEP(spiralfs_read(fs, "/etc/msg", 0, buf, sizeof buf) == 5);
    FSTEP(!memcmp(buf, "hello", 5));

    FSTEP(spiralfs_unlink(fs, "/etc/msg") == 0);
    FSTEP(spiralfs_stat(fs, "/etc/msg", &st) < 0);
    /* /etc is empty after the unlink, so it can go too. */
    FSTEP(spiralfs_unlink(fs, "/etc") == 0);

#undef FSTEP
    spiralfs_unmount(fs);
    return ok;
}

static bool fs_large(void) {
    spiralfs_t *fs = fs_new();
    if (!fs) return false;
    uint8_t *pat = kzalloc(20480);
    uint8_t *got = kzalloc(20480);
    bool ok = pat && got;
    if (ok) {
        for (size_t i = 0; i < 20480; i++) pat[i] = (uint8_t)(i * 7 + 3);
        ok = spiralfs_mkdir(fs, "/data") == 0;
        ok = ok && spiralfs_create(fs, "/data/big", false, NULL) == 0;
        ok = ok && spiralfs_write(fs, "/data/big", 0, pat, 20480) == 20480;
        memset(got, 0, 20480);
        ok = ok && spiralfs_read(fs, "/data/big", 0, got, 20480) == 20480;
        ok = ok && !memcmp(pat, got, 20480);
        spiralfs_stat_t st;
        ok = ok && spiralfs_stat(fs, "/data/big", &st) == 0 && st.size == 20480 && st.blocks == 5;
        ok = ok && spiralfs_truncate(fs, "/data/big", 8192) == 0;
        ok = ok && spiralfs_stat(fs, "/data/big", &st) == 0 && st.size == 8192 && st.blocks == 2;
        memset(got, 0xFF, 20480);
        ok = ok && spiralfs_read(fs, "/data/big", 0, got, 20480) == 8192;
        ok = ok && !memcmp(pat, got, 8192);
        ok = ok && spiralfs_truncate(fs, "/data/big", SF_MAX_FILE + 1) == -EFBIG;
        ok = ok && spiralfs_write(fs, "/data/big", SF_MAX_FILE, "x", 1) == -EFBIG;
    }
    kfree(pat);
    kfree(got);
    spiralfs_unmount(fs);
    return ok;
}

static bool fs_enospc(void) {
    spiralfs_t *fs = fs_new();
    if (!fs) return false;
    bool ok = spiralfs_create(fs, "/keep", false, NULL) == 0 &&
              spiralfs_write(fs, "/keep", 0, "keeper", 6) == 6;

    uint64_t blocks = 0, free_before = 0, files = 0, replays = 0;
    ok = ok && spiralfs_statfs(fs, &blocks, &free_before, &files, &replays) == 0;

    /* A file is limited to 24 direct blocks, so the disk is filled by a
     * sequence of files rather than one unbounded write. */
    uint8_t buf[4096];
    memset(buf, 0xA5, sizeof buf);
    int rc = 0;
    int nfill = 0;
    for (int f = 0; f < 16; f++) {
        char path[32];
        ksnprintf(path, sizeof path, "/fill%d", f);
        rc = spiralfs_create(fs, path, false, NULL);
        if (rc < 0) break;
        nfill++;
        for (int b = 0; b < (int)SF_DIRECT; b++) {
            rc = spiralfs_write(fs, path, (uint64_t)b * SF_BLOCK, buf, SF_BLOCK);
            if (rc < 0) break;
        }
        if (rc == -ENOMEM) break;
        if (rc < 0 && rc != -EFBIG) break;
        rc = -EFBIG;      /* this file is full; start another one */
    }
    if (rc != -ENOMEM) kprintf("  fs enospc: rc=%d files=%d\n", rc, nfill);
    ok = ok && rc == -ENOMEM;

    uint64_t free_full = 0;
    ok = ok && spiralfs_statfs(fs, &blocks, &free_full, &files, &replays) == 0;
    ok = ok && free_full == 0;

    char keeper[8];
    memset(keeper, 0, sizeof keeper);
    ok = ok && spiralfs_read(fs, "/keep", 0, keeper, 6) == 6;
    ok = ok && !memcmp(keeper, "keeper", 6);

    for (int f = 0; f < nfill; f++) {
        char path[32];
        ksnprintf(path, sizeof path, "/fill%d", f);
        ok = ok && spiralfs_unlink(fs, path) == 0;
    }
    uint64_t free_after = 0;
    ok = ok && spiralfs_statfs(fs, &blocks, &free_after, &files, &replays) == 0;
    ok = ok && free_after == free_before;
    ok = ok && spiralfs_read(fs, "/keep", 0, keeper, 6) == 6;

    spiralfs_unmount(fs);
    return ok;
}

static bool fs_read_text(spiralfs_t *fs, const char *path, char *buf, size_t cap,
                         long *got) {
    memset(buf, 0, cap);
    *got = spiralfs_read(fs, path, 0, buf, cap - 1);
    return *got >= 0 && buf[cap - 1] == 0;
}

static bool fs_crash(void) {
    bool ok = true;
    spiralfs_t *fs = fs_new();
    if (!fs) return false;

    ok = ok && spiralfs_create(fs, "/durable", false, NULL) == 0;
    ok = ok && spiralfs_write(fs, "/durable", 0, "old", 3) == 3;
    ok = ok && spiralfs_create(fs, "/torn", false, NULL) == 0;
    ok = ok && spiralfs_write(fs, "/torn", 0, "old", 3) == 3;

    /* Snapshot immediately after the commit sector, before any metadata is
     * applied: the next mount must replay this transaction. */
    fs_hook_point = SPIRALFS_HOOK_COMMIT;
    fs_hook_armed = true;
    ok = ok && spiralfs_write(fs, "/durable", 0, "committed", 9) == 9;
    memcpy(fs_snap2, fs_snap, FS_TEST_BYTES);   /* keep this one for corruption */
    spiralfs_unmount(fs);

    memcpy(fs_mem, fs_snap, FS_TEST_BYTES);
    fs_hook_armed = false;
    fs = spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
    if (!fs) { kprintf("  fs crash: committed mount failed\n"); return false; }
    char text[32];
    long got = 0;
    ok = ok && fs_read_text(fs, "/durable", text, sizeof text, &got);
    if (got != 9 || memcmp(text, "committed", 9))
        kprintf("  fs crash: committed got=%ld text=%s\n", got, text);
    ok = ok && got == 9 && !memcmp(text, "committed", 9);
    uint64_t blocks, freeb, files, replays;
    ok = ok && spiralfs_statfs(fs, &blocks, &freeb, &files, &replays) == 0;
    ok = ok && replays >= 1;
    ok = ok && fs_read_text(fs, "/torn", text, sizeof text, &got);
    ok = ok && got == 3 && !memcmp(text, "old", 3);
    spiralfs_unmount(fs);

    /* Torn transaction: the records are on disk but the commit sector never
     * arrived.  The mount must discard it and expose the previous state. */
    fs = fs_new();
    if (!fs) return false;
    ok = ok && spiralfs_create(fs, "/durable", false, NULL) == 0;
    ok = ok && spiralfs_write(fs, "/durable", 0, "old", 3) == 3;
    ok = ok && spiralfs_create(fs, "/torn", false, NULL) == 0;
    ok = ok && spiralfs_write(fs, "/torn", 0, "old", 3) == 3;
    fs_hook_point = SPIRALFS_HOOK_RECORDS;
    fs_hook_armed = true;
    ok = ok && spiralfs_write(fs, "/torn", 0, "new", 3) == 3;
    spiralfs_unmount(fs);

    memcpy(fs_mem, fs_snap, FS_TEST_BYTES);
    fs_hook_armed = false;
    fs = spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
    if (!fs) { kprintf("  fs crash: torn mount failed\n"); return false; }
    ok = ok && fs_read_text(fs, "/torn", text, sizeof text, &got);
    if (got != 3 || memcmp(text, "old", 3))
        kprintf("  fs crash: torn got=%ld text=%s\n", got, text);
    ok = ok && got == 3 && !memcmp(text, "old", 3);
    spiralfs_unmount(fs);

    /* Corrupt one byte of a committed record's data: the replay must refuse
     * to apply it rather than mount a half-checked transaction. */
    memcpy(fs_mem, fs_snap2, FS_TEST_BYTES);
    fs_mem[(SF_JOURNAL_START * SF_BLOCK) + 1024 + 10] ^= 0x40;
    fs = spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
    if (fs) { kprintf("  fs crash: corrupt record accepted\n"); spiralfs_unmount(fs); ok = false; }

    /* A header with a broken CRC is not silently ignored either. */
    memcpy(fs_mem, fs_snap2, FS_TEST_BYTES);
    fs_mem[(SF_JOURNAL_START * SF_BLOCK) + 20] ^= 0x80;
    fs = spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
    if (fs) { kprintf("  fs crash: corrupt header accepted\n"); spiralfs_unmount(fs); ok = false; }

    /* And the unmodified snapshot still mounts. */
    memcpy(fs_mem, fs_snap2, FS_TEST_BYTES);
    fs = spiralfs_mount(&fs_dev, 0, FS_TEST_SECTORS);
    if (!fs) return false;
    ok = ok && fs_read_text(fs, "/durable", text, sizeof text, &got);
    ok = ok && got == 9 && !memcmp(text, "committed", 9);
    spiralfs_unmount(fs);

    return ok;
}

static bool fs_import_export(void) {
    fs_node *src = fs_alloc_root();
    fs_node *dst = fs_alloc_root();
    if (!src || !dst) return false;
    bool ok = true;

    fs_node *a = NULL;
    ok = ok && fs_create_at(src, "a.txt", &a) == 0 &&
         fs_write(a, 0, "alpha", 5) == 5;
    ok = ok && fs_mkdir_at(src, "dir") == 0;
    fs_node *d = fs_child(src, "dir");
    ok = ok && d != NULL;
    fs_node *b = NULL;
    uint8_t *pattern = kzalloc(3000);
    ok = ok && pattern != NULL;
    if (pattern)
        for (size_t i = 0; i < 3000; i++) pattern[i] = (uint8_t)(i ^ 0x5A);
    ok = ok && d && pattern && fs_create_at(d, "b.bin", &b) == 0 &&
         fs_write(b, 0, pattern, 3000) == 3000;

    spiralfs_t *fs = fs_new();
    ok = ok && fs != NULL;
    if (fs) {
        ok = ok && spiralfs_import_tree(fs, src) == 0;
        char buf[16];
        memset(buf, 0, sizeof buf);
        ok = ok && spiralfs_read(fs, "/a.txt", 0, buf, 5) == 5 && !memcmp(buf, "alpha", 5);
        uint8_t *out = kzalloc(3000);
        ok = ok && out && spiralfs_read(fs, "/dir/b.bin", 0, out, 3000) == 3000;
        ok = ok && out && !memcmp(out, pattern, 3000);
        kfree(out);

        ok = ok && spiralfs_export_tree(fs, dst) == 0;
        fs_node *ea = fs_child(dst, "a.txt");
        fs_node *ed = fs_child(dst, "dir");
        fs_node *eb = ed ? fs_child(ed, "b.bin") : NULL;
        ok = ok && ea && ea->size == 5 && !memcmp(ea->data, "alpha", 5);
        ok = ok && eb && eb->size == 3000 &&
                   !memcmp(eb->data, pattern, 3000);
        spiralfs_unmount(fs);
    }

    kfree(pattern);
    fs_free_tree(src);
    fs_free_tree(dst);
    return ok;
}

bool spiralfs_selftest(void) {
    fs_mem = kzalloc(FS_TEST_BYTES);
    fs_snap = kzalloc(FS_TEST_BYTES);
    fs_snap2 = kzalloc(FS_TEST_BYTES);
    if (!fs_mem || !fs_snap || !fs_snap2) {
        kfree(fs_mem);
        kfree(fs_snap);
        kfree(fs_snap2);
        fs_mem = fs_snap = fs_snap2 = NULL;
        return false;
    }
    spiralfs_test_hook = fs_test_hook;

    bool ok = true;
    if (!fs_basic()) { kprintf("  fs: basic\n"); ok = false; }
    if (ok && !fs_large()) { kprintf("  fs: large\n"); ok = false; }
    if (ok && !fs_enospc()) { kprintf("  fs: enospc\n"); ok = false; }
    if (ok && !fs_crash()) { kprintf("  fs: crash\n"); ok = false; }
    if (ok && !fs_import_export()) { kprintf("  fs: import/export\n"); ok = false; }

    spiralfs_test_hook = NULL;
    kfree(fs_mem);
    kfree(fs_snap);
    kfree(fs_snap2);
    fs_mem = fs_snap = fs_snap2 = NULL;
    return ok;
}

#else

bool spiralfs_selftest(void) { return true; }

#endif /* SPIRAL_SELFTEST */
