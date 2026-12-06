/* Spiral - MBR and GPT partition tables
 *
 * A partition table is the smallest piece of persistent metadata on a disk:
 * one sector at LBA 0 for the MBR, and a primary/backup header plus entry
 * arrays for GPT.  Everything here is checksummed and bounds-checked before
 * an entry is handed to the rest of the kernel, because a corrupt table must
 * never turn into a write to the wrong part of the disk.
 *
 * GPT is read from the primary header; when that header or its entry array
 * fails validation the backup header at the last LBA is used instead.  A
 * table is rejected if any entry lies outside the usable area or overlaps
 * another entry, so two partitions can never claim the same sectors.
 */
#include "part.h"

#define SECTOR 512u

#define MBR_SIG_OFF   510
#define MBR_PART_OFF  446
#define MBR_PART_SIZE 16
#define MBR_TYPE_EMPTY 0x00
#define MBR_TYPE_GPT   0xEE
#define MBR_TYPE_LINUX 0x83

#define GPT_HEADER_SIZE 92
#define GPT_ENTRY_SIZE  128
#define GPT_ENTRY_COUNT 128
#define GPT_ARRAY_SECTORS ((GPT_ENTRY_COUNT * GPT_ENTRY_SIZE) / SECTOR)
#define GPT_FIRST_USABLE  (2u + GPT_ARRAY_SECTORS)
#define GPT_SIGNATURE "EFI PART"

/* Linux filesystem data: 0FC63DAF-8483-4772-8E79-3D69D8477DE4.
 * GPT stores the first three fields little-endian. */
static const uint8_t guid_linux[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};
/* EFI system partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
static const uint8_t guid_efi[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
/* Linux swap: 0657FD6D-A4AB-43C4-84E5-0933C84B4F4F */
static const uint8_t guid_swap[16] = {
    0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
    0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
};

/* ---------------------------------------------------------------- crc32 */

uint32_t part_crc32(const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return ~crc;
}

/* ---------------------------------------------------------------- helpers */

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static bool sector_read(block_dev_t *dev, uint64_t lba, void *buf) {
    if (!dev || !dev->read) return false;
    if (lba >= dev->sectors) return false;
    return dev->read(dev, lba, 1, buf);
}

static bool sector_write(block_dev_t *dev, uint64_t lba, const void *buf) {
    if (!dev || !dev->write) return false;
    if (lba >= dev->sectors) return false;
    return dev->write(dev, lba, 1, buf);
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return false;
    return true;
}

/* ------------------------------------------------------------- GPT on disk */

typedef struct {
    uint64_t current_lba;
    uint64_t backup_lba;
    uint64_t first_usable;
    uint64_t last_usable;
    uint64_t entries_lba;
    uint32_t entry_count;
    uint32_t entry_size;
    uint32_t entries_crc;
} gpt_header_t;

static void gpt_header_pack(uint8_t *h, uint64_t current, uint64_t backup,
                            uint64_t first_usable, uint64_t last_usable,
                            uint64_t entries_lba, uint32_t entries_crc,
                            const uint8_t disk_guid[16]) {
    memset(h, 0, SECTOR);
    memcpy(h, GPT_SIGNATURE, 8);
    wr32(h + 8, 0x00010000u);              /* revision 1.0 */
    wr32(h + 12, GPT_HEADER_SIZE);
    /* crc at 16 is filled in last */
    wr64(h + 24, current);
    wr64(h + 32, backup);
    wr64(h + 40, first_usable);
    wr64(h + 48, last_usable);
    memcpy(h + 56, disk_guid, 16);
    wr64(h + 72, entries_lba);
    wr32(h + 80, GPT_ENTRY_COUNT);
    wr32(h + 84, GPT_ENTRY_SIZE);
    wr32(h + 88, entries_crc);
    wr32(h + 16, part_crc32(h, GPT_HEADER_SIZE));
}

static bool gpt_header_unpack(const uint8_t *h, gpt_header_t *out) {
    if (memcmp(h, GPT_SIGNATURE, 8)) return false;
    uint32_t size = rd32(h + 12);
    if (size < GPT_HEADER_SIZE || size > SECTOR) return false;
    /* CRC covers exactly header_size bytes with the CRC field zeroed. */
    uint8_t tmp[SECTOR];
    memcpy(tmp, h, SECTOR);
    uint32_t want = rd32(tmp + 16);
    wr32(tmp + 16, 0);
    if (part_crc32(tmp, size) != want) return false;

    out->current_lba = rd64(h + 24);
    out->backup_lba = rd64(h + 32);
    out->first_usable = rd64(h + 40);
    out->last_usable = rd64(h + 48);
    out->entries_lba = rd64(h + 72);
    out->entry_count = rd32(h + 80);
    out->entry_size = rd32(h + 84);
    out->entries_crc = rd32(h + 88);

    if (out->entry_size < GPT_ENTRY_SIZE || out->entry_size > SECTOR ||
        (out->entry_size % 8) != 0)
        return false;
    if (out->entry_count == 0 || out->entry_count > 256) return false;
    return true;
}

static uint8_t gpt_type_to_mbr(const uint8_t guid[16]) {
    if (!memcmp(guid, guid_efi, 16)) return 0xEF;
    if (!memcmp(guid, guid_swap, 16)) return 0x82;
    if (!memcmp(guid, guid_linux, 16)) return MBR_TYPE_LINUX;
    return MBR_TYPE_LINUX;   /* unknown payloads are still data partitions */
}

static const uint8_t *mbr_type_to_gpt(uint8_t type) {
    if (type == 0xEF) return guid_efi;
    if (type == 0x82) return guid_swap;
    return guid_linux;
}

static void gpt_name_pack(uint8_t *dst, const char *name) {
    memset(dst, 0, 72);
    if (!name) return;
    for (int i = 0; i < 36 && name[i]; i++) {
        dst[i * 2] = (uint8_t)name[i];
        dst[i * 2 + 1] = 0;
    }
}

static void gpt_name_unpack(const uint8_t *src, char *dst, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i + 1 < 72 && src[i]; i += 2) {
        if (n + 1 >= cap) break;
        dst[n++] = (char)src[i];
    }
    if (cap) dst[n < cap ? n : cap - 1] = 0;
}

/* Parse one GPT header (at header_lba) and its entry array.  Returns the
 * number of usable entries or a negative errno. */
static int gpt_parse(block_dev_t *dev, uint64_t header_lba, part_entry_t *out,
                     int max, uint32_t *seq_out, uint32_t *used_out) {
    uint8_t header[SECTOR];
    if (!sector_read(dev, header_lba, header)) return -EIO;

    gpt_header_t h;
    if (!gpt_header_unpack(header, &h)) return -EINVAL;
    if (h.current_lba != header_lba) return -EINVAL;
    if (h.backup_lba >= dev->sectors || h.backup_lba == header_lba) return -EINVAL;
    if (h.entry_count == 0 || h.entry_count > 256) return -EINVAL;

    uint64_t entry_bytes = (uint64_t)h.entry_count * h.entry_size;
    uint32_t entry_sectors = (uint32_t)((entry_bytes + SECTOR - 1) / SECTOR);
    if (h.entries_lba < 2 || h.entries_lba + entry_sectors > dev->sectors)
        return -EINVAL;
    if (h.first_usable < 3 || h.last_usable < h.first_usable ||
        h.last_usable >= dev->sectors)
        return -EINVAL;
    /* The entry array sits before the usable data (primary) or after it
     * (backup); anywhere else would overlap the partitions themselves. */
    bool before = h.entries_lba + entry_sectors <= h.first_usable;
    bool after = h.entries_lba > h.last_usable;
    if (!before && !after) return -EINVAL;

    uint8_t *array = kzalloc((size_t)entry_sectors * SECTOR);
    if (!array) return -ENOMEM;
    for (uint32_t i = 0; i < entry_sectors; i++) {
        if (!sector_read(dev, h.entries_lba + i, array + (size_t)i * SECTOR)) {
            kfree(array);
            return -EIO;
        }
    }
    if (part_crc32(array, (size_t)entry_sectors * SECTOR) != h.entries_crc) {
        kfree(array);
        return -EINVAL;
    }

    int n = 0;
    uint32_t used = 0;
    for (uint32_t i = 0; i < h.entry_count; i++) {
        const uint8_t *e = array + (size_t)i * h.entry_size;
        if (all_zero(e, 16)) continue;                  /* unused slot */
        uint64_t first = rd64(e + 32);
        uint64_t last = rd64(e + 40);
        if (last < first) { kfree(array); return -EINVAL; }
        if (first < h.first_usable || last > h.last_usable) {
            kfree(array);
            return -EINVAL;
        }
        used++;
        /* The caller's buffer can be smaller than the table; `used` still
         * counts every entry so a planner can refuse instead of guessing
         * that it has seen the whole table. */
        if (n >= max) continue;
        out[n].start_lba = first;
        out[n].sectors = last - first + 1;
        out[n].type = gpt_type_to_mbr(e);
        out[n].bootable = false;
        out[n].gpt = true;
        out[n].slot = (uint8_t)i;
        gpt_name_unpack(e + 56, out[n].name, sizeof out[n].name);
        n++;
    }
    kfree(array);
    if (used_out) *used_out = used;

    /* Reject overlapping partitions. */
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            uint64_t a0 = out[i].start_lba, a1 = a0 + out[i].sectors;
            uint64_t b0 = out[j].start_lba, b1 = b0 + out[j].sectors;
            if (a0 < b1 && b0 < a1) return -EINVAL;
        }
    }
    if (seq_out) *seq_out = 0;
    return n;
}

static int mbr_parse(const uint8_t *mbr, uint64_t total, part_entry_t *out, int max) {
    if (mbr[MBR_SIG_OFF] != 0x55 || mbr[MBR_SIG_OFF + 1] != 0xAA) return -EINVAL;

    int n = 0;
    for (int i = 0; i < 4 && n < max; i++) {
        const uint8_t *e = mbr + MBR_PART_OFF + i * MBR_PART_SIZE;
        uint8_t type = e[4];
        if (type == MBR_TYPE_EMPTY) {
            if (rd32(e + 8) != 0 || rd32(e + 12) != 0) return -EINVAL;
            continue;
        }
        uint64_t start = rd32(e + 8);
        uint64_t count = rd32(e + 12);
        if (count == 0) return -EINVAL;
        if (start == 0 || start + count > total) return -EINVAL;
        out[n].start_lba = start;
        out[n].sectors = count;
        out[n].type = type;
        out[n].bootable = (e[0] & 0x80) != 0;
        out[n].gpt = false;
        out[n].slot = (uint8_t)i;
        out[n].name[0] = 0;
        n++;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            uint64_t a0 = out[i].start_lba, a1 = a0 + out[i].sectors;
            uint64_t b0 = out[j].start_lba, b1 = b0 + out[j].sectors;
            if (a0 < b1 && b0 < a1) return -EINVAL;
        }
    }
    return n;
}

/* --------------------------------------------------------------- public */

int part_scan_full(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt,
                   uint32_t *used_total) {
    if (!dev || !out || max <= 0) return -EINVAL;
    if (table_gpt) *table_gpt = false;
    if (used_total) *used_total = 0;

    uint8_t mbr[SECTOR];
    if (!sector_read(dev, 0, mbr)) return -EIO;
    if (mbr[MBR_SIG_OFF] != 0x55 || mbr[MBR_SIG_OFF + 1] != 0xAA) return -EINVAL;

    bool protective = false;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + MBR_PART_OFF + i * MBR_PART_SIZE;
        if (e[4] == MBR_TYPE_GPT) protective = true;
    }

    if (protective) {
        int n = gpt_parse(dev, 1, out, max, NULL, used_total);
        if (n < 0) {
            /* The primary header is unusable: use the backup copy. */
            n = gpt_parse(dev, dev->sectors - 1, out, max, NULL, used_total);
        }
        if (n < 0) return n;
        if (table_gpt) *table_gpt = true;
        return n;
    }

    int n = mbr_parse(mbr, dev->sectors, out, max);
    if (n >= 0 && used_total) *used_total = (uint32_t)n;
    return n;
}

int part_scan(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt) {
    return part_scan_full(dev, out, max, table_gpt, NULL);
}

int part_write(block_dev_t *dev, const part_entry_t *parts, int n) {
    if (!dev || !dev->write || n < 0 || n > PART_MAX) return -EINVAL;
    if (n > 0 && !parts) return -EINVAL;

    uint8_t mbr[SECTOR];
    memset(mbr, 0, sizeof mbr);
    mbr[MBR_SIG_OFF] = 0x55;
    mbr[MBR_SIG_OFF + 1] = 0xAA;

    if (n <= 4) {
        for (int i = 0; i < n; i++) {
            uint8_t *e = mbr + MBR_PART_OFF + i * MBR_PART_SIZE;
            if (parts[i].sectors == 0 ||
                parts[i].start_lba == 0 ||
                parts[i].start_lba + parts[i].sectors > dev->sectors)
                return -EINVAL;
            if (parts[i].start_lba > 0xFFFFFFFFull ||
                parts[i].sectors > 0xFFFFFFFFull)
                return -EINVAL;
            e[0] = parts[i].bootable ? 0x80 : 0x00;
            /* CHS is legacy; 0xFFFFFF means "use LBA". */
            e[1] = e[2] = e[3] = 0xFF;
            e[4] = parts[i].type ? parts[i].type : MBR_TYPE_LINUX;
            e[5] = e[6] = e[7] = 0xFF;
            wr32(e + 8, (uint32_t)parts[i].start_lba);
            wr32(e + 12, (uint32_t)parts[i].sectors);
        }
        if (n > 0 && !sector_write(dev, 0, mbr)) return -EIO;
        if (n == 0 && !sector_write(dev, 0, mbr)) return -EIO;
        /* Drop a stale GPT header so a later scan cannot pick it up. */
        uint8_t zero[SECTOR];
        memset(zero, 0, sizeof zero);
        if (dev->sectors > 1) sector_write(dev, 1, zero);
        if (dev->flush) dev->flush(dev);
        return 0;
    }

    /* GPT: protective MBR, 128 entries, primary and backup copies. */
    if (dev->sectors < GPT_FIRST_USABLE + GPT_ARRAY_SECTORS + 4) return -ENOMEM;
    uint32_t array_bytes = GPT_ENTRY_COUNT * GPT_ENTRY_SIZE;
    uint8_t *array = kzalloc(array_bytes);
    if (!array) return -ENOMEM;

    uint64_t disk_guid_mix = 0x53504952414C0000ull ^ dev->sectors;
    uint8_t disk_guid[16];
    for (int i = 0; i < 16; i++) disk_guid[i] = (uint8_t)(disk_guid_mix >> ((i % 8) * 8));

    for (int i = 0; i < n; i++) {
        /* An entry with no start and no length is an unused slot, not a
         * partition: part_format_single pads its list this way. */
        if (parts[i].start_lba == 0 && parts[i].sectors == 0) continue;
        if (parts[i].sectors == 0 || parts[i].start_lba == 0) { kfree(array); return -EINVAL; }
        uint64_t first = parts[i].start_lba;
        uint64_t last = first + parts[i].sectors - 1;
        if (first < GPT_FIRST_USABLE || last < first ||
            last > dev->sectors - 1 - GPT_ARRAY_SECTORS - 1) {
            kfree(array);
            return -EINVAL;
        }
        uint8_t *e = array + (size_t)i * GPT_ENTRY_SIZE;
        memcpy(e, mbr_type_to_gpt(parts[i].type), 16);
        /* unique GUID: a stable function of the partition index and offset */
        uint64_t u = first * 6364136223846793005ull + (uint64_t)i + 1;
        for (int k = 0; k < 16; k++) e[16 + k] = (uint8_t)(u >> ((k % 8) * 8));
        wr64(e + 32, first);
        wr64(e + 40, last);
        wr64(e + 48, 0);
        gpt_name_pack(e + 56, parts[i].name);
    }
    uint32_t entries_crc = part_crc32(array, array_bytes);
    uint64_t last_lba = dev->sectors - 1;
    uint64_t primary_entries = 2;
    uint64_t backup_entries = last_lba - GPT_ARRAY_SECTORS;
    uint64_t first_usable = primary_entries + GPT_ARRAY_SECTORS;
    uint64_t last_usable = backup_entries - 1;

    /* protective MBR: one 0xEE entry covering the disk (capped at 32 bits) */
    uint8_t *e = mbr + MBR_PART_OFF;
    e[0] = 0;
    e[1] = e[2] = e[3] = 0xFF;
    e[4] = MBR_TYPE_GPT;
    e[5] = e[6] = e[7] = 0xFF;
    wr32(e + 8, 1);
    uint64_t pmbr_count = dev->sectors - 1;
    wr32(e + 12, pmbr_count > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)pmbr_count);

    uint8_t header[SECTOR];
    int rc = 0;
    if (!sector_write(dev, 0, mbr)) rc = -EIO;
    if (!rc) {
        gpt_header_pack(header, 1, last_lba, first_usable, last_usable,
                        primary_entries, entries_crc, disk_guid);
        if (!sector_write(dev, 1, header)) rc = -EIO;
    }
    for (uint32_t i = 0; !rc && i < GPT_ARRAY_SECTORS; i++)
        if (!sector_write(dev, primary_entries + i, array + (size_t)i * SECTOR))
            rc = -EIO;
    for (uint32_t i = 0; !rc && i < GPT_ARRAY_SECTORS; i++)
        if (!sector_write(dev, backup_entries + i, array + (size_t)i * SECTOR))
            rc = -EIO;
    if (!rc) {
        gpt_header_pack(header, last_lba, 1, first_usable, last_usable,
                        backup_entries, entries_crc, disk_guid);
        if (!sector_write(dev, last_lba, header)) rc = -EIO;
    }
    kfree(array);
    if (!rc && dev->flush) dev->flush(dev);
    return rc;
}

int part_format_single(block_dev_t *dev, const char *name) {
    if (!dev) return -EINVAL;
    if (dev->sectors < GPT_FIRST_USABLE + GPT_ARRAY_SECTORS + 2100) return -ENOMEM;

    uint64_t last_usable = dev->sectors - 1 - GPT_ARRAY_SECTORS - 1;
    uint64_t start = 2048;                    /* 1 MiB alignment */
    if (last_usable <= start) return -ENOMEM;

    /* A one-entry GPT still gets the backup header and a partition name.
     * part_write only chooses GPT above four entries, so pad the list with
     * unused slots and let the writer skip them. */
    part_entry_t padded[5];
    memset(padded, 0, sizeof padded);
    padded[0].start_lba = start;
    padded[0].sectors = last_usable - start + 1;
    padded[0].type = MBR_TYPE_LINUX;
    if (name) strncpy(padded[0].name, name, sizeof padded[0].name - 1);
    return part_write(dev, padded, 5);
}

/* Append entries to a valid table.  The entries that are already there are
 * copied through untouched: their GUIDs, names, attributes and boot flags are
 * what another operating system's boot manager may refer to. */
int part_insert(block_dev_t *dev, const part_entry_t *add, int n) {
    if (!dev || !dev->write || !add || n <= 0) return -EINVAL;

    part_entry_t existing[PART_MAX];
    bool gpt = false;
    int have = part_scan(dev, existing, PART_MAX, &gpt);
    if (have < 0) return have;

    for (int i = 0; i < n; i++) {
        if (add[i].start_lba == 0 || add[i].sectors == 0) return -EINVAL;
        uint64_t a0 = add[i].start_lba, a1 = a0 + add[i].sectors;
        if (a1 > dev->sectors) return -EINVAL;
        for (int j = 0; j < have; j++) {
            uint64_t b0 = existing[j].start_lba, b1 = b0 + existing[j].sectors;
            if (a0 < b1 && b0 < a1) return -EINVAL;
        }
        for (int j = i + 1; j < n; j++) {
            uint64_t b0 = add[j].start_lba, b1 = b0 + add[j].sectors;
            if (a0 < b1 && b0 < a1) return -EINVAL;
        }
    }

    if (gpt) {
        uint8_t header[SECTOR];
        if (!sector_read(dev, 1, header)) return -EIO;
        gpt_header_t h;
        if (!gpt_header_unpack(header, &h)) return -EINVAL;
        if (h.entry_size < GPT_ENTRY_SIZE) return -EINVAL;
        uint64_t entry_bytes = (uint64_t)h.entry_count * h.entry_size;
        uint32_t entry_sectors = (uint32_t)((entry_bytes + SECTOR - 1) / SECTOR);
        if (entry_sectors == 0 || entry_sectors > GPT_ARRAY_SECTORS * 4u) return -EINVAL;
        uint8_t *array = kzalloc((size_t)entry_sectors * SECTOR);
        if (!array) return -ENOMEM;
        for (uint32_t i = 0; i < entry_sectors; i++)
            if (!sector_read(dev, h.entries_lba + i, array + (size_t)i * SECTOR)) {
                kfree(array);
                return -EIO;
            }

        int added = 0;
        for (uint32_t i = 0; i < h.entry_count && added < n; i++) {
            uint8_t *e = array + (size_t)i * h.entry_size;
            if (!all_zero(e, 16)) continue;                 /* used slot */
            const part_entry_t *a = &add[added];
            uint64_t last = a->start_lba + a->sectors - 1;
            if (a->start_lba < h.first_usable || last > h.last_usable) {
                kfree(array);
                return -EINVAL;
            }
            memcpy(e, mbr_type_to_gpt(a->type), 16);
            uint64_t u = a->start_lba * 6364136223846793005ull + (uint64_t)i + 1;
            for (int k = 0; k < 16; k++) e[16 + k] = (uint8_t)(u >> ((k % 8) * 8));
            wr64(e + 32, a->start_lba);
            wr64(e + 40, last);
            wr64(e + 48, 0);
            gpt_name_pack(e + 56, a->name);
            added++;
        }
        if (added < n) {
            kfree(array);
            return -ENOSPC;
        }

        uint32_t crc = part_crc32(array, (size_t)entry_sectors * SECTOR);
        uint8_t disk_guid[16];
        memcpy(disk_guid, header + 56, 16);
        uint8_t backup[SECTOR];
        bool have_backup = sector_read(dev, h.backup_lba, backup) &&
                           !memcmp(backup, GPT_SIGNATURE, 8);
        int rc = 0;
        gpt_header_pack(header, h.current_lba, h.backup_lba, h.first_usable,
                        h.last_usable, h.entries_lba, crc, disk_guid);
        if (!sector_write(dev, h.current_lba, header)) rc = -EIO;
        for (uint32_t i = 0; !rc && i < entry_sectors; i++)
            if (!sector_write(dev, h.entries_lba + i, array + (size_t)i * SECTOR))
                rc = -EIO;
        if (!rc && have_backup) {
            gpt_header_t b;
            if (gpt_header_unpack(backup, &b)) {
                gpt_header_pack(backup, b.current_lba, b.backup_lba, b.first_usable,
                                b.last_usable, b.entries_lba, crc, disk_guid);
                if (!sector_write(dev, h.backup_lba, backup)) rc = -EIO;
                for (uint32_t i = 0; !rc && i < entry_sectors; i++)
                    if (!sector_write(dev, b.entries_lba + i, array + (size_t)i * SECTOR))
                        rc = -EIO;
            }
        }
        kfree(array);
        if (!rc && dev->flush) dev->flush(dev);
        return rc;
    }

    /* MBR: four slots, and the boot code stays exactly as it was. */
    uint8_t mbr[SECTOR];
    if (!sector_read(dev, 0, mbr)) return -EIO;
    int slots[4], free_slots = 0;
    for (int i = 0; i < 4; i++)
        if (mbr[MBR_PART_OFF + i * MBR_PART_SIZE + 4] == MBR_TYPE_EMPTY)
            slots[free_slots++] = i;
    if (free_slots < n) return -ENOSPC;
    for (int i = 0; i < n; i++) {
        if (add[i].start_lba > 0xFFFFFFFFull || add[i].sectors > 0xFFFFFFFFull)
            return -EINVAL;
        uint8_t *e = mbr + MBR_PART_OFF + slots[i] * MBR_PART_SIZE;
        e[0] = add[i].bootable ? 0x80 : 0x00;
        e[1] = e[2] = e[3] = 0xFF;
        e[4] = add[i].type ? add[i].type : MBR_TYPE_LINUX;
        e[5] = e[6] = e[7] = 0xFF;
        wr32(e + 8, (uint32_t)add[i].start_lba);
        wr32(e + 12, (uint32_t)add[i].sectors);
    }
    mbr[MBR_SIG_OFF] = 0x55;
    mbr[MBR_SIG_OFF + 1] = 0xAA;
    if (!sector_write(dev, 0, mbr)) return -EIO;
    if (dev->flush) dev->flush(dev);
    return 0;
}

/* ---------------------------------------------------------------- tests */

#ifdef SPIRAL_SELFTEST

#define PART_TEST_SECTORS 4096u

typedef struct {
    uint8_t *mem;
    uint64_t sectors;
    uint32_t writes;
} memdisk_t;

static bool md_read(block_dev_t *dev, uint64_t lba, uint32_t count, void *buf) {
    memdisk_t *m = dev->priv;
    if (lba + count > m->sectors) return false;
    memcpy(buf, m->mem + lba * SECTOR, (size_t)count * SECTOR);
    return true;
}

static bool md_write(block_dev_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    memdisk_t *m = dev->priv;
    if (lba + count > m->sectors) return false;
    memcpy(m->mem + lba * SECTOR, buf, (size_t)count * SECTOR);
    m->writes++;
    return true;
}

static bool md_flush(block_dev_t *dev) { UNUSED(dev); return true; }

/* Allocated in part_selftest(): the image is embedded in a 2 MiB stage-1
 * loader, so a multi-megabyte .bss array would not fit. */
static uint8_t *part_disk;

static void md_setup(block_dev_t *dev, memdisk_t *m) {
    memset(part_disk, 0, PART_TEST_SECTORS * SECTOR);
    memset(m, 0, sizeof *m);
    m->mem = part_disk;
    m->sectors = PART_TEST_SECTORS;
    memset(dev, 0, sizeof *dev);
    dev->used = true;
    dev->driver = "mem";
    dev->name[0] = 'm';
    dev->name[1] = 'd';
    dev->name[2] = 0;
    dev->sectors = PART_TEST_SECTORS;
    dev->sector_size = SECTOR;
    dev->priv = m;
    dev->read = md_read;
    dev->write = md_write;
    dev->flush = md_flush;
}

static bool mbr_roundtrip(void) {
    block_dev_t dev;
    memdisk_t m;
    md_setup(&dev, &m);

    part_entry_t in[2];
    memset(in, 0, sizeof in);
    in[0].start_lba = 64;
    in[0].sectors = 512;
    in[0].type = MBR_TYPE_LINUX;
    in[0].bootable = true;
    in[1].start_lba = 1024;
    in[1].sectors = 512;
    in[1].type = 0x82;

    if (part_write(&dev, in, 2) != 0) return false;
    if (part_disk[510] != 0x55 || part_disk[511] != 0xAA) return false;

    part_entry_t out[PART_MAX];
    bool gpt = true;
    int n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 2 || gpt) return false;
    if (out[0].start_lba != 64 || out[0].sectors != 512 ||
        out[0].type != MBR_TYPE_LINUX || !out[0].bootable) return false;
    if (out[1].start_lba != 1024 || out[1].sectors != 512 ||
        out[1].type != 0x82 || out[1].bootable) return false;

    /* an entry that claims sectors past the end is not a table */
    uint8_t mbr[SECTOR];
    memset(mbr, 0, sizeof mbr);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    mbr[446 + 4] = MBR_TYPE_LINUX;
    wr32(mbr + 446 + 8, 2048);
    wr32(mbr + 446 + 12, 0xFFFFFF);
    if (!dev.write(&dev, 0, 1, mbr)) return false;
    if (part_scan(&dev, out, PART_MAX, NULL) >= 0) return false;

    /* two overlapping partitions are rejected too */
    md_setup(&dev, &m);
    memset(mbr, 0, sizeof mbr);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    for (int i = 0; i < 2; i++) {
        uint8_t *e = mbr + 446 + i * 16;
        e[4] = MBR_TYPE_LINUX;
        wr32(e + 8, 64 + (uint32_t)i * 64);
        wr32(e + 12, 512);
    }
    if (!dev.write(&dev, 0, 1, mbr)) return false;
    if (part_scan(&dev, out, PART_MAX, NULL) >= 0) return false;
    return true;
}

static bool gpt_roundtrip(void) {
    block_dev_t dev;
    memdisk_t m;
    md_setup(&dev, &m);

    part_entry_t in[6];
    memset(in, 0, sizeof in);
    for (int i = 0; i < 6; i++) {
        in[i].start_lba = 2048 + (uint64_t)i * 256;
        in[i].sectors = 256;
        in[i].type = MBR_TYPE_LINUX;
        ksnprintf(in[i].name, sizeof in[i].name, "spiral%d", i);
    }
    in[3].type = 0xEF;
    in[4].type = 0x82;

    if (part_write(&dev, in, 6) != 0) return false;
    if (memcmp(part_disk + SECTOR, GPT_SIGNATURE, 8)) return false;

    part_entry_t out[PART_MAX];
    bool gpt = false;
    int n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 6 || !gpt) return false;
    for (int i = 0; i < 6; i++) {
        if (out[i].start_lba != in[i].start_lba || out[i].sectors != in[i].sectors)
            return false;
        if (!out[i].gpt || strcmp(out[i].name, in[i].name)) return false;
    }
    if (out[3].type != 0xEF || out[4].type != 0x82) return false;

    /* the backup header must be the last sector, pointing back at LBA 1 */
    const uint8_t *backup = part_disk + (PART_TEST_SECTORS - 1) * SECTOR;
    if (memcmp(backup, GPT_SIGNATURE, 8)) return false;
    if (rd64(backup + 24) != PART_TEST_SECTORS - 1) return false;
    if (rd64(backup + 32) != 1) return false;

    return true;
}

static bool write_gpt6(block_dev_t *dev, part_entry_t *in) {
    memset(in, 0, sizeof(part_entry_t) * 6);
    for (int i = 0; i < 6; i++) {
        in[i].start_lba = 2048 + (uint64_t)i * 256;
        in[i].sectors = 256;
        in[i].type = MBR_TYPE_LINUX;
        ksnprintf(in[i].name, sizeof in[i].name, "part%d", i);
    }
    return part_write(dev, in, 6) == 0;
}

static bool gpt_corruption_and_backup(void) {
    block_dev_t dev;
    memdisk_t m;
    md_setup(&dev, &m);

    part_entry_t in[6];
    part_entry_t out[PART_MAX];
    bool gpt = false;

    if (!write_gpt6(&dev, in)) return false;

    /* primary header CRC broken: the backup header must still be accepted */
    part_disk[SECTOR + 16] ^= 0x5A;
    int n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 6 || !gpt) return false;

    /* both headers broken: the table is rejected, not guessed */
    if (!write_gpt6(&dev, in)) return false;
    part_disk[SECTOR + 16] ^= 0x5A;
    part_disk[(PART_TEST_SECTORS - 1) * SECTOR + 16] ^= 0x5A;
    if (part_scan(&dev, out, PART_MAX, NULL) >= 0) return false;

    /* primary entry array CRC broken: backup array is used */
    if (!write_gpt6(&dev, in)) return false;
    part_disk[2 * SECTOR + 100] ^= 0xFF;
    n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 6 || !gpt) return false;
    if (out[0].start_lba != in[0].start_lba) return false;

    /* both arrays broken: rejected */
    if (!write_gpt6(&dev, in)) return false;
    part_disk[2 * SECTOR + 100] ^= 0xFF;
    part_disk[(PART_TEST_SECTORS - GPT_ARRAY_SECTORS) * SECTOR + 100] ^= 0xFF;
    if (part_scan(&dev, out, PART_MAX, NULL) >= 0) return false;

    /* primary header wiped: fall back to the backup */
    if (!write_gpt6(&dev, in)) return false;
    memset(part_disk + SECTOR, 0, SECTOR);
    n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 6 || !gpt || out[5].start_lba != in[5].start_lba) return false;

    /* an entry outside the usable area is rejected even with good CRCs */
    if (!write_gpt6(&dev, in)) return false;
    {
        uint8_t header[SECTOR];
        memcpy(header, part_disk + SECTOR, SECTOR);
        gpt_header_t h;
        if (!gpt_header_unpack(header, &h)) return false;
        uint8_t *array = kzalloc((size_t)GPT_ARRAY_SECTORS * SECTOR);
        if (!array) return false;
        for (uint32_t i = 0; i < GPT_ARRAY_SECTORS; i++)
            memcpy(array + (size_t)i * SECTOR, part_disk + (2 + i) * SECTOR, SECTOR);
        wr64(array + 40, PART_TEST_SECTORS + 100);
        uint32_t crc = part_crc32(array, (size_t)GPT_ARRAY_SECTORS * SECTOR);
        uint8_t disk_guid[16];
        memcpy(disk_guid, header + 56, 16);
        gpt_header_pack(header, 1, PART_TEST_SECTORS - 1, h.first_usable,
                        h.last_usable, h.entries_lba, crc, disk_guid);
        memcpy(part_disk + SECTOR, header, SECTOR);
        for (uint32_t i = 0; i < GPT_ARRAY_SECTORS; i++)
            memcpy(part_disk + (2 + i) * SECTOR, array + (size_t)i * SECTOR, SECTOR);
        /* and the backup copy, so the fallback cannot hide the bad entry */
        gpt_header_pack(header, PART_TEST_SECTORS - 1, 1, h.first_usable,
                        h.last_usable, PART_TEST_SECTORS - 1 - GPT_ARRAY_SECTORS,
                        crc, disk_guid);
        memcpy(part_disk + (PART_TEST_SECTORS - 1) * SECTOR, header, SECTOR);
        for (uint32_t i = 0; i < GPT_ARRAY_SECTORS; i++)
            memcpy(part_disk + (PART_TEST_SECTORS - 1 - GPT_ARRAY_SECTORS + i) * SECTOR,
                   array + (size_t)i * SECTOR, SECTOR);
        kfree(array);
    }
    if (part_scan(&dev, out, PART_MAX, NULL) >= 0) return false;

    return true;
}

static bool single_partition(void) {
    block_dev_t dev;
    memdisk_t m;
    md_setup(&dev, &m);

    if (part_format_single(&dev, "Spiral Root") != 0) return false;
    part_entry_t out[PART_MAX];
    bool gpt = false;
    int n = part_scan(&dev, out, PART_MAX, &gpt);
    if (n != 1 || !gpt) return false;
    if (out[0].start_lba != 2048) return false;
    if (strcmp(out[0].name, "Spiral Root")) return false;
    if (out[0].start_lba + out[0].sectors > PART_TEST_SECTORS - GPT_ARRAY_SECTORS - 1)
        return false;
    return true;
}

bool part_selftest(void) {
    part_disk = kzalloc(PART_TEST_SECTORS * SECTOR);
    if (!part_disk) { kprintf("  part: no test disk\n"); return false; }
    bool ok = true;
    if (!mbr_roundtrip()) { kprintf("  part: mbr roundtrip\n"); ok = false; }
    if (ok && !gpt_roundtrip()) { kprintf("  part: gpt roundtrip\n"); ok = false; }
    if (ok && !gpt_corruption_and_backup()) { kprintf("  part: gpt corrupt\n"); ok = false; }
    if (ok && !single_partition()) { kprintf("  part: single\n"); ok = false; }
    kfree(part_disk);
    part_disk = NULL;
    return ok;
}

#else

bool part_selftest(void) { return true; }

#endif /* SPIRAL_SELFTEST */
