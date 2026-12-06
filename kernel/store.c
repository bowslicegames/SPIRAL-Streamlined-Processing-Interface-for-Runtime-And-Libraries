/* Spiral - crash-safe persistent file store on an ATA disk */
#include "store.h"
#include "block.h"

#define STORE_MAGIC    "SPIRALFS"
#define STORE_VERSION  1u
#define STORE_SLOTS    2u
#define STORE_RESERVED 16u          /* sectors 0..1 headers, 2..7 unused */
#define REC_MAGIC      0x52454352u  /* 'RECR' */
#define END_MAGIC      0x454E4421u  /* 'END!' */
#define PATH_MAX_STORE 400u         /* the on-disk pathlen field is a uint16, so this is not the format limit */
#define FILE_MAX_STORE (4u * 1024u * 1024u)
#define HDR_SIZE       512u

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t generation;
    uint32_t payload_bytes;
    uint32_t records;
    uint32_t crc;               /* header checksum (this field zeroed) */
    uint32_t payload_crc;
    uint32_t data_start;
    uint32_t capacity_sectors;
    uint8_t  pad[HDR_SIZE - 40];
} __attribute__((packed)) hdr_t;

typedef char hdr_size_check[(sizeof(hdr_t) == HDR_SIZE) ? 1 : -1];

static store_info_t st;
static int store_dev = -1;
static uint32_t synced_changes;
static uint64_t last_auto_sync_cycle;
static bool restore_failed;   /* do not publish a partial live tree */

/* ---------------------------------------------------------------- crc32 */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return ~crc;
}

static uint32_t hdr_crc(const hdr_t *h) {
    hdr_t tmp = *h;
    tmp.crc = 0;
    return crc32_update(0, (const uint8_t *)&tmp, sizeof tmp);
}

/* ---------------------------------------------------------------- output */

typedef struct {
    uint32_t lba;               /* sector the next flush lands on */
    uint32_t bytes;             /* payload bytes emitted */
    uint32_t limit;             /* never write past this slot's capacity */
    uint32_t crc;
    uint8_t  buf[BLOCK_SECTOR];
    uint32_t used;
    bool     ok;
    bool     lossy;      /* at least one node cannot be represented */
    char     lossy_path[96];    /* first such node, for the error message */
} writer_t;

static void wr_mark_lossy(writer_t *w, const char *path) {
    if (w->lossy) return;
    w->lossy = true;
    strncpy(w->lossy_path, path, sizeof w->lossy_path - 1);
}

static void wr_flush(writer_t *w) {
    if (!w->ok || !w->used) return;
    if (w->used < BLOCK_SECTOR)
        memset(w->buf + w->used, 0, BLOCK_SECTOR - w->used);
    if (!block_write(store_dev, w->lba, 1, w->buf)) { w->ok = false; return; }
    w->lba++;
    w->used = 0;
    memset(w->buf, 0, sizeof w->buf);
}

static void wr_put(writer_t *w, const void *src, size_t n) {
    const uint8_t *p = src;
    if (w->limit && w->bytes + n > w->limit) { w->ok = false; return; }
    while (n && w->ok) {
        size_t room = BLOCK_SECTOR - w->used;
        size_t take = n < room ? n : room;
        memcpy(w->buf + w->used, p, take);
        w->used += (uint32_t)take;
        p += take;
        n -= take;
        w->bytes += (uint32_t)take;
        w->crc = crc32_update(w->crc, (const uint8_t *)p - take, take);
        if (w->used == BLOCK_SECTOR) wr_flush(w);
    }
}

static void wr_u32(writer_t *w, uint32_t v) { wr_put(w, &v, sizeof v); }
static void wr_u16(writer_t *w, uint16_t v) { wr_put(w, &v, sizeof v); }
static void wr_u8(writer_t *w, uint8_t v) { wr_put(w, &v, 1); }

static void wr_record(writer_t *w, uint8_t type, const char *path, fs_node *file) {
    uint32_t tag = REC_MAGIC;
    uint16_t plen = (uint16_t)strlen(path);
    uint32_t size = file && type == 1 ? (uint32_t)file->size : 0;
    wr_u32(w, tag);
    wr_u8(w, type);
    wr_u8(w, 0);
    wr_u16(w, plen);
    wr_u32(w, size);
    wr_put(w, path, plen);
    if (type != 1 || !file) return;

    uint8_t chunk[BLOCK_SECTOR];
    size_t off = 0;
    while (off < file->size && w->ok) {
        size_t n = file->size - off;
        if (n > sizeof chunk) n = sizeof chunk;
        if (fs_read(file, off, chunk, n) != (ssize_t)n) { w->ok = false; return; }
        wr_put(w, chunk, n);
        off += n;
    }
}

static void serialize_dir(writer_t *w, fs_node *dir, uint32_t *records) {
    if (!w->ok) return;
    for (fs_node *c = dir->children; c && w->ok; c = c->next) {
        char path[PATH_MAX_STORE];
        if (fs_path(c, path, sizeof path) < 0 ||
            strlen(path) >= PATH_MAX_STORE - 1) {
            wr_mark_lossy(w, path);
            continue;
        }
        if (c->type == FS_DIR) {
            wr_record(w, 2, path, NULL);
            (*records)++;
            serialize_dir(w, c, records);
        } else if (c->type == FS_FILE) {
            if (c->size > FILE_MAX_STORE) {
                wr_mark_lossy(w, path);
                continue;
            }
            wr_record(w, 1, path, c);
            (*records)++;
        }
    }
}

/* ----------------------------------------------------------------- input */

typedef struct {
    uint32_t lba;
    uint32_t remaining;         /* payload bytes left in this slot */
    uint32_t crc;
    uint8_t  buf[BLOCK_SECTOR];
    uint32_t pos, have;
    bool     ok;
} reader_t;

static void rd_init(reader_t *r, uint32_t data_start, uint32_t payload_bytes) {
    memset(r, 0, sizeof *r);
    r->lba = data_start;
    r->remaining = payload_bytes;
    r->ok = true;
}

static bool rd_fill(reader_t *r) {
    if (!r->remaining) return false;
    if (!block_read(store_dev, r->lba, 1, r->buf)) { r->ok = false; return false; }
    r->lba++;
    r->have = BLOCK_SECTOR;
    r->pos = 0;
    return true;
}

static void rd_get(reader_t *r, void *dst, size_t n) {
    uint8_t *out = dst;
    while (n && r->ok) {
        if (r->pos == r->have && !rd_fill(r)) { r->ok = false; return; }
        size_t take = r->have - r->pos;
        if (take > n) take = n;
        if (take > r->remaining) take = r->remaining;
        memcpy(out, r->buf + r->pos, take);
        r->crc = crc32_update(r->crc, r->buf + r->pos, take);
        r->pos += (uint32_t)take;
        r->remaining -= (uint32_t)take;
        out += take;
        n -= take;
    }
}

/* --------------------------------------------------------------- helpers */

static bool read_header(uint32_t sector, hdr_t *h) {
    if (!block_read(store_dev, sector, 1, h)) return false;
    return !memcmp(h->magic, STORE_MAGIC, 8) && h->version == STORE_VERSION;
}

static bool payload_shape_ok(const hdr_t *h) {
    reader_t r;
    rd_init(&r, h->data_start, h->payload_bytes);
    uint32_t count = 0;
    bool ended = false;
    while (r.ok && r.remaining >= 4) {
        uint32_t tag = 0;
        rd_get(&r, &tag, sizeof tag);
        if (!r.ok) break;
        if (tag == END_MAGIC) { ended = true; break; }
        if (tag != REC_MAGIC || r.remaining < 8) return false;
        uint8_t type = 0, pad = 0;
        uint16_t plen = 0;
        uint32_t size = 0;
        rd_get(&r, &type, 1);
        rd_get(&r, &pad, 1);
        rd_get(&r, &plen, sizeof plen);
        rd_get(&r, &size, sizeof size);
        if (!r.ok || (type != 1 && type != 2) || plen == 0 ||
            plen >= PATH_MAX_STORE || size > FILE_MAX_STORE) return false;
        if (type == 2 && size) return false;
        uint32_t left = (uint32_t)plen + size;
        uint8_t scratch[256];
        while (left && r.ok) {
            uint32_t take = left > sizeof scratch ? (uint32_t)sizeof scratch : left;
            rd_get(&r, scratch, take);
            left -= take;
        }
        if (!r.ok) return false;
        count++;
    }
    return ended && r.ok && r.remaining == 0 && count == h->records;
}

static bool validate_payload(const hdr_t *h) {
    if (h->payload_bytes > st.capacity_bytes) return false;
    if (h->data_start < STORE_RESERVED || h->data_start >= st.sectors) return false;
    if ((uint64_t)h->data_start + (h->payload_bytes + 511) / 512 > st.sectors) return false;
    reader_t r;
    rd_init(&r, h->data_start, h->payload_bytes);
    uint8_t scratch[BLOCK_SECTOR];
    uint32_t left = h->payload_bytes;
    while (left && r.ok) {
        uint32_t n = left > sizeof scratch ? (uint32_t)sizeof scratch : left;
        rd_get(&r, scratch, n);
        left -= n;
    }
    return r.ok && r.crc == h->payload_crc && payload_shape_ok(h);
}

/* The snapshot is authoritative.  Remove anything the initrd supplied that
 * the snapshot does not contain, one leaf at a time so no traversal ever
 * holds a pointer to a node it is about to free. */
static fs_node *find_unseen_leaf(fs_node *dir) {
    for (fs_node *c = dir->children; c; c = c->next) {
        if (c->store_seen) {
            if (c->type == FS_DIR) {
                fs_node *r = find_unseen_leaf(c);
                if (r) return r;
            }
        } else {
            if (c->type == FS_DIR && c->children) {
                fs_node *r = find_unseen_leaf(c);
                if (r) return r;
            }
            return c;
        }
    }
    return NULL;
}

static void prune_unseen(fs_node *root) {
    for (int guard = 0; guard < 1024; guard++) {
        fs_node *n = find_unseen_leaf(root);
        if (!n) break;
        char path[512];
        if (fs_path(n, path, sizeof path) < 0) break;
        if (fs_unlink(path) < 0) break;
    }
}

static void clear_seen(fs_node *dir) {
    dir->store_seen = false;
    for (fs_node *c = dir->children; c; c = c->next) {
        c->store_seen = false;
        if (c->type == FS_DIR) clear_seen(c);
    }
}

/* Rebuild the tree from one slot.  Directories are created before their
 * children because the writer emits them in that order. */
static bool apply_payload(const hdr_t *h, uint32_t *applied) {
    reader_t r;
    rd_init(&r, h->data_start, h->payload_bytes);
    uint32_t count = 0;
    bool ended = false;
    fs_node *root = fs_root();
    if (root) { clear_seen(root); root->store_seen = true; }

    while (r.ok && r.remaining >= 4) {
        uint32_t tag = 0;
        rd_get(&r, &tag, sizeof tag);
        if (!r.ok) break;
        if (tag == END_MAGIC) { ended = true; break; }
        if (tag != REC_MAGIC || r.remaining < 8) return false;
        uint8_t type = 0, pad = 0;
        uint16_t plen = 0;
        uint32_t size = 0;
        rd_get(&r, &type, 1);
        rd_get(&r, &pad, 1);
        rd_get(&r, &plen, sizeof plen);
        rd_get(&r, &size, sizeof size);
        if (!r.ok || plen == 0 || plen >= PATH_MAX_STORE) return false;
        char path[PATH_MAX_STORE];
        rd_get(&r, path, plen);
        path[plen] = 0;
        if (!r.ok) return false;

        if (type == 2) {
            if (fs_mkdir_p(path) < 0) return false;
            fs_node *n = fs_lookup(path);
            if (n) n->store_seen = true;
            count++;
        } else if (type == 1) {
            if (size > FILE_MAX_STORE) return false;
            fs_node *n = NULL;
            int rc = fs_create(path, &n);
            if (rc < 0 || !n) return false;
            n->store_seen = true;
            fs_truncate(n);
            uint32_t left = size;
            uint8_t chunk[BLOCK_SECTOR];
            uint32_t off = 0;
            while (left && r.ok) {
                uint32_t take = left > sizeof chunk ? (uint32_t)sizeof chunk : left;
                rd_get(&r, chunk, take);
                if (!r.ok) break;
                if (fs_write(n, off, chunk, take) != (ssize_t)take) return false;
                off += take;
                left -= take;
            }
            count++;
        } else {
            return false;
        }
    }
    if (!ended || r.remaining != 0 || count != h->records) return false;
    if (applied) *applied = count;
    return r.ok;
}

/* Apply a snapshot into a detached tree and swap only after every record is
 * in place.  The initrd tree is untouched on any allocation or filesystem
 * failure, so boot can never leave a half-restored live tree.  Later storage
 * restarts use the in-place path to preserve open node identities. */
static bool restore_detached(const hdr_t *h, uint32_t *applied) {
    fs_node *shadow = fs_alloc_root();
    if (!shadow) return false;
    fs_node *old = fs_root();
    fs_set_root(shadow);
    if (!apply_payload(h, applied)) {
        fs_set_root(old);
        fs_free_tree(shadow);
        return false;
    }
    fs_set_root(shadow);
    fs_free_tree(old);
    return true;
}

/* -------------------------------------------------------------------- api */

bool store_ready(void) { return st.ready; }
int store_device(void) {
    return st.ready ? store_dev : -1;
}


const store_info_t *store_info(void) { return &st; }

uint64_t store_free_bytes(void) {
    if (!st.ready) return 0;
    return st.capacity_bytes > st.bytes ? st.capacity_bytes - st.bytes : 0;
}

static void set_error(const char *msg) {
    strncpy(st.last_error, msg, sizeof st.last_error - 1);
    st.last_error[sizeof st.last_error - 1] = 0;
}

void store_detach(void) {
    if (!st.ready) return;
    st.ready = false;
    store_dev = -1;
    set_error("detached for installation");
}

static bool boot_restore_attempted;

bool store_init(void) {
    memset(&st, 0, sizeof st);
    restore_failed = false;
    st.last_ok = true;
    if (block_count() == 0) block_init();
    const block_dev_t *bd = block_primary();
    if (!bd) {
        set_error("no disk");
        return false;
    }
    store_dev = bd->index;
    /* Snapshots live at raw sectors 0 and 16.  Refuse a partitioned disk
     * instead of overwriting its MBR/GPT the first time a sync runs; an
     * installed spiralfs volume is a data disk, not the live store. */
    {
        uint8_t sec[BLOCK_SECTOR];
        bool partitioned = false;
        if (block_read(store_dev, 0, 1, sec) &&
            sec[510] == 0x55 && sec[511] == 0xAA) {
            for (int i = 0; i < 4; i++)
                if (sec[446 + i * 16 + 4]) partitioned = true;
        }
        if (!partitioned && block_read(store_dev, 1, 1, sec) &&
            !memcmp(sec, "EFI PART", 8))
            partitioned = true;
        if (partitioned) {
            set_error("partitioned disk");
            return false;
        }
    }
    uint64_t disk_sectors = bd->sectors;
    if (disk_sectors > 0xFFFFFFFFu) disk_sectors = 0xFFFFFFFFu;
    st.sectors = (uint32_t)disk_sectors;
    if (st.sectors < STORE_RESERVED + 8) {
        set_error("disk too small");
        return false;
    }
    uint32_t region = (st.sectors - STORE_RESERVED) / STORE_SLOTS;
    /* store_info stores the capacity in bytes; keep both slots inside uint32. */
    if (region > 0x7FFFFFu) region = 0x7FFFFFu;
    st.capacity_bytes = region * BLOCK_SECTOR;
    st.ready = true;
    st.slot = STORE_SLOTS - 1;      /* first sync writes slot 0 */
    st.generation = 0;
    bool first_restore = !boot_restore_attempted;
    boot_restore_attempted = true;

    hdr_t h[2];
    bool valid[2] = { false, false };
    for (uint32_t i = 0; i < 2; i++) {
        memset(&h[i], 0, sizeof h[i]);
        if (!read_header(i, &h[i])) continue;
        if (h[i].crc != hdr_crc(&h[i])) continue;
        if (h[i].capacity_sectors != region) continue;
        valid[i] = validate_payload(&h[i]);
    }

    int pick = -1;
    for (int i = 0; i < 2; i++) {
        if (!valid[i]) continue;
        if (pick < 0 || h[i].generation > h[pick].generation) pick = i;
    }
    if (pick >= 0) {
        st.slot = (uint32_t)pick;   /* never overwrite the slot we failed to load */
        bool restored = first_restore
            ? restore_detached(&h[pick], &st.records)
            : apply_payload(&h[pick], &st.records);
        if (!restored) {
            restore_failed = true;
            st.last_ok = false;
            set_error("snapshot apply failed; disk left unchanged");
            st.records = 0;
            st.bytes = 0;
            fs_changes_reset();
            synced_changes = 0;
            return true;            /* disk is usable, just not loaded */
        }
        st.generation = h[pick].generation;
        st.bytes = h[pick].payload_bytes;
        if (!first_restore) prune_unseen(fs_root());
        fs_changes_reset();
    }
    synced_changes = fs_changes();
    return true;
}

bool store_sync(bool force) {
    if (!st.ready) { set_error("no disk"); return false; }
    if (!force && fs_changes() == synced_changes) { st.last_ok = true; return true; }
    uint64_t t0 = arch_ticks_ms();

    uint32_t slot = (st.slot + 1) % STORE_SLOTS;
    uint32_t data_start = STORE_RESERVED + slot * (st.capacity_bytes / BLOCK_SECTOR);
    writer_t w;
    memset(&w, 0, sizeof w);
    w.lba = data_start;
    w.limit = st.capacity_bytes;
    w.ok = true;

    uint32_t records = 0;
    serialize_dir(&w, fs_root(), &records);
    uint32_t end = END_MAGIC;
    wr_u32(&w, end);
    wr_flush(&w);

    if (w.lossy) {
        st.last_ok = false;
        /* last_error is 80 bytes, so keep the message short and inlined. */
        const char *p = w.lossy_path[0] ? w.lossy_path : "a file";
        char msg[80];
        size_t n = 0;
        const char *pre = "cannot snapshot ";
        while (*pre && n + 1 < sizeof msg) msg[n++] = *pre++;
        while (*p && n + 1 < sizeof msg) msg[n++] = *p++;
        msg[n] = 0;
        set_error(msg);
        return false;
    }
    if (!w.ok || w.bytes > st.capacity_bytes) {
        st.last_ok = false;
        set_error(w.ok ? "snapshot larger than disk" : "disk write failed");
        return false;
    }

    if (!block_flush(store_dev)) {
        st.last_ok = false;
        set_error("flush failed");
        return false;
    }

    hdr_t h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, STORE_MAGIC, 8);
    h.version = STORE_VERSION;
    h.generation = st.generation + 1;
    h.payload_bytes = w.bytes;
    h.records = records;
    h.data_start = data_start;
    h.capacity_sectors = st.capacity_bytes / BLOCK_SECTOR;
    h.payload_crc = w.crc;
    h.crc = hdr_crc(&h);
    if (!block_write(store_dev, slot, 1, &h) || !block_flush(store_dev)) {
        st.last_ok = false;
        set_error("header write failed");
        return false;
    }

    /* Verify what actually reached the platter before trusting it. */
    hdr_t back;
    if (!read_header(slot, &back)) {
        st.last_ok = false;
        set_error("header read-back failed");
        return false;
    }
    if (memcmp(&back, &h, sizeof h)) {
        st.last_ok = false;
        set_error("header read-back mismatch");
        return false;
    }
    if (!validate_payload(&back)) {
        st.last_ok = false;
        set_error("payload read-back mismatch");
        return false;
    }

    st.slot = slot;
    st.generation = h.generation;
    st.bytes = w.bytes;
    st.records = records;
    st.writes++;
    st.last_ok = true;
    st.sync_ms = arch_ticks_ms() - t0;
    st.last_error[0] = 0;
    synced_changes = fs_changes();
    return true;
}

void store_tick(void) {
    if (!st.ready) return;
    uint64_t now = arch_ticks_ms();
    if (fs_changes() == synced_changes) return;
    if (now - last_auto_sync_cycle < 2500) return;
    last_auto_sync_cycle = now;
    store_sync(false);
}

int store_selftest(stream_t *out) {
    int fails = 0;
    if (!st.ready) {
        stream_printf(out, "store: no ATA disk (ramfs only)\n");
        return 0;
    }
    stream_printf(out, "store: %s, %lu KiB, %lu sectors\n", block_at(store_dev)->model,
                  (unsigned long)(block_capacity_bytes(store_dev) / 1024),
                  (unsigned long)st.sectors);
    bool sync_ok = store_sync(true);
    stream_printf(out, "  sync                       %s (%lu bytes, gen %lu, %lu ms)\n",
                  sync_ok ? "ok" : "FAIL", (unsigned long)st.bytes,
                  (unsigned long)st.generation, (unsigned long)st.sync_ms);
    if (!sync_ok) fails++;

    hdr_t h;
    bool hdr_ok = read_header(st.slot, &h) && h.generation == st.generation &&
                  h.crc == hdr_crc(&h) && h.payload_bytes == st.bytes;
    stream_printf(out, "  header read-back           %s\n", hdr_ok ? "ok" : "FAIL");
    if (!hdr_ok) fails++;

    bool payload_ok = hdr_ok && validate_payload(&h);
    stream_printf(out, "  payload crc                %s\n", payload_ok ? "ok" : "FAIL");
    if (!payload_ok) fails++;

    fs_node *probe = NULL;
    bool probe_ok = false;
    if (fs_create("/.store-probe", &probe) == 0 && probe) {
        const char *msg = "persistent";
        fs_truncate(probe);
        probe_ok = fs_write(probe, 0, msg, 10) == 10;
        fs_unlink("/.store-probe");
    }
    stream_printf(out, "  file write in ramfs        %s\n", probe_ok ? "ok" : "FAIL");
    if (!probe_ok) fails++;
    return fails;
}
