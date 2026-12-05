/* Spiral - disk installer */
#include "installer.h"
#include "part.h"
#include "fs.h"
#include "store.h"

typedef struct {
    uint8_t *data;
    uint64_t sectors;
} ramdisk_t;

static bool ram_read(block_dev_t *d, uint64_t lba, uint32_t count, void *buf) {
    ramdisk_t *r = d->priv;
    if (lba + count > r->sectors) return false;
    memcpy(buf, r->data + lba * BLOCK_SECTOR, (size_t)count * BLOCK_SECTOR);
    return true;
}

static bool ram_write(block_dev_t *d, uint64_t lba, uint32_t count,
                      const void *buf) {
    ramdisk_t *r = d->priv;
    if (lba + count > r->sectors) return false;
    memcpy(r->data + lba * BLOCK_SECTOR, buf, (size_t)count * BLOCK_SECTOR);
    return true;
}

static bool ram_flush(block_dev_t *d) {
    (void)d;
    return true;
}

int installer_install(block_dev_t *dev, fs_node *src, stream_t *out) {
    if (!dev || !src || !dev->read || !dev->write) return -EINVAL;
    if (dev->sectors < 8192) return -ENOMEM;
    /* The live store keeps two snapshots on this device; overwriting its
     * partition table would corrupt them and the next sync would overwrite
     * the new filesystem. */
    if (dev->used && store_device() >= 0 && dev->index == store_device())
        return -EBUSY;

    int rc = part_format_single(dev, "SPIRAL");
    if (rc < 0) return rc;
    part_entry_t parts[PART_MAX];
    bool gpt = false;
    int n = part_scan(dev, parts, PART_MAX, &gpt);
    if (n != 1) return n < 0 ? n : -1;
    if (!parts[0].sectors || parts[0].start_lba < 2048) return -1;
    if (out)
        stream_printf(out, "install: %s: GPT, partition at LBA %llu, %llu sectors\n",
                      dev->name, (unsigned long long)parts[0].start_lba,
                      (unsigned long long)parts[0].sectors);

    rc = spiralfs_format(dev, parts[0].start_lba, parts[0].sectors);
    if (rc < 0) return rc;
    spiralfs_t *fs = spiralfs_mount(dev, parts[0].start_lba, parts[0].sectors);
    if (!fs) return -1;

    rc = spiralfs_import_tree(fs, src);
    if (rc == 0) {
        static const char marker[] = "spiral-install\nversion=1\n";
        rc = spiralfs_create(fs, "/etc/install.conf", false, NULL);
        if (rc == -EEXIST) rc = 0;
        if (rc == 0) rc = spiralfs_write(fs, "/etc/install.conf", 0,
                                         marker, sizeof marker - 1);
    }
    spiralfs_unmount(fs);
    if (dev->flush) dev->flush(dev);
    if (rc < 0) return rc;

    /* Verify from a clean mount, not from the writer's cached state. */
    fs = spiralfs_mount(dev, parts[0].start_lba, parts[0].sectors);
    if (!fs) return -1;
    char buf[32] = { 0 };
    long got = spiralfs_read(fs, "/etc/install.conf", 0, buf, sizeof buf - 1);
    uint64_t blocks = 0, free_blocks = 0, files = 0, replays = 0;
    rc = spiralfs_statfs(fs, &blocks, &free_blocks, &files, &replays);
    spiralfs_unmount(fs);
    if (dev->flush) dev->flush(dev);
    if (got != (long)(sizeof("spiral-install\nversion=1\n") - 1) ||
        memcmp(buf, "spiral-install\nversion=1\n", (size_t)got) != 0)
        return -1;
    if (rc < 0 || files == 0) return -1;
    if (out)
        stream_printf(out, "install: spiralfs verified: %llu files, %llu/%llu blocks free\n",
                      (unsigned long long)files, (unsigned long long)free_blocks,
                      (unsigned long long)blocks);
    return 0;
}

bool installer_selftest(void) {
    enum { SECTORS = 16384 };             /* 8 MiB RAM disk */
    ramdisk_t ram = { NULL, SECTORS };
    ram.data = kzalloc((size_t)SECTORS * BLOCK_SECTOR);
    if (!ram.data) return false;
    block_dev_t dev;
    memset(&dev, 0, sizeof dev);
    dev.sector_size = BLOCK_SECTOR;
    dev.sectors = SECTORS;
    dev.index = -1;                 /* not a registered/attached disk */
    dev.priv = &ram;
    dev.read = ram_read;
    dev.write = ram_write;
    dev.flush = ram_flush;
    strncpy(dev.name, "ram0", sizeof dev.name - 1);

    fs_node *src = fs_alloc_root();
    fs_node *f = NULL;
    bool ok = src != NULL;
    ok = ok && fs_mkdir_at(src, "etc") == 0;
    ok = ok && fs_mkdir_at(src, "home/user") == 0;
    ok = ok && fs_create_at(src, "etc/motd", &f) == 0 && f;
    if (ok) {
        static const char motd[] = "welcome to spiral\n";
        ok = fs_write(f, 0, motd, sizeof motd - 1) == (ssize_t)(sizeof motd - 1);
    }
    uint8_t *big = kzalloc(5000);
    ok = ok && big && fs_create_at(src, "home/user/big.bin", &f) == 0 && f;
    if (ok && big) {
        for (int i = 0; i < 5000; i++) big[i] = (uint8_t)(i * 7 + 3);
        ok = fs_write(f, 0, big, 5000) == 5000;
    }
    kfree(big);

    ok = ok && installer_install(&dev, src, NULL) == 0;

    part_entry_t parts[PART_MAX];
    bool gpt = false;
    int n = part_scan(&dev, parts, PART_MAX, &gpt);
    ok = ok && n == 1 && gpt && parts[0].sectors > 0;

    spiralfs_t *fs = n == 1 ? spiralfs_mount(&dev, parts[0].start_lba, parts[0].sectors) : NULL;
    ok = ok && fs;
    if (fs) {
        char motd[32] = { 0 };
        long got = spiralfs_read(fs, "/etc/motd", 0, motd, sizeof motd - 1);
        ok = ok && got == (long)(sizeof("welcome to spiral\n") - 1) &&
                   !memcmp(motd, "welcome to spiral\n", (size_t)got);
        uint8_t *out = kzalloc(5000);
        ok = ok && out && spiralfs_read(fs, "/home/user/big.bin", 0, out, 5000) == 5000;
        if (ok) for (int i = 0; i < 5000; i++)
            if (out[i] != (uint8_t)(i * 7 + 3)) { ok = false; break; }
        kfree(out);
        spiralfs_unmount(fs);
    }

    fs_free_tree(src);
    kfree(ram.data);
    return ok;
}
