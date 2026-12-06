/* Spiral - disk installer
 *
 * Two layouts are supported:
 *
 *   whole disk  a fresh GPT with a boot partition and a spiralfs root; the
 *               previous contents are gone by design ("install N yes").
 *   dual boot   the existing table is kept byte for byte and two partitions
 *               are appended in free space.  The MBR that was there before
 *               is saved in the boot partition and the boot menu offers it as
 *               the second entry, so the other operating system keeps its own
 *               boot path.
 *
 * In both cases the same boot chain is written (see bootdisk.h): stage 1 in
 * LBA 0, the menu and a long-mode shim in the boot partition, and the running
 * 64-bit kernel image next to them.  Nothing on the disk needs GRUB or a
 * firmware-provided loader, which is what makes the result bootable.
 */
#include "installer.h"
#include "part.h"
#include "bootdisk.h"
#include "fs.h"
#include "store.h"
#include "block.h"

/* Built by the Makefile and linked into the kernel. */
extern const uint8_t _binary_bootmbr_bin_start[];
extern const uint8_t _binary_bootmbr_bin_end[];
extern const uint8_t _binary_bootmenu_bin_start[];
extern const uint8_t _binary_bootmenu_bin_end[];
extern const uint8_t _binary_bootshim_bin_start[];
extern const uint8_t _binary_bootshim_bin_end[];
/* Linker symbols: the live kernel image at its link address, and the last
 * byte of its file image (the start of .bss is not on the disk). */
extern const uint8_t _kernel64_start[];
extern const uint8_t _kernel_file_end[];

#define BOOT_PART_SECTORS  8192u                  /* 4 MiB */
#define ROOT_PART_MIN      4096u                  /* 2 MiB */
#define ROOT_PART_MAX      (512u * 1024u)         /* 256 MiB */
#define WRITE_CHUNK        32u                    /* sectors per write */
#define INSTALL_HEADER     "spiral-install\nversion=2\n"

typedef struct {
    uint64_t boot_lba, boot_sectors;
    uint64_t root_lba, root_sectors;
    bool     dual;
    uint32_t other_lba;       /* first foreign partition, 0 when none */
} install_plan_t;

static uint32_t boot_sum(uint32_t sum, const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 4 <= n; i += 4) {
        uint32_t v;
        memcpy(&v, p + i, 4);
        sum += v;
    }
    return sum;
}

static bool write_sector(block_dev_t *dev, uint64_t lba, const void *buf) {
    if (!dev || !dev->write || lba >= dev->sectors) return false;
    return dev->write(dev, lba, 1, buf);
}

/* Write `sectors` sectors from `src`, zero-padding the tail, and accumulate
 * the boot checksum over exactly what reaches the disk. */
static bool write_padded(block_dev_t *dev, uint64_t lba, const uint8_t *src,
                         uint32_t bytes, uint32_t sectors, uint32_t *sum_out) {
    uint32_t chunk = WRITE_CHUNK * BLOCK_SECTOR;
    uint8_t *buf = kzalloc(chunk);
    if (!buf) return false;
    uint32_t sum = 0;
    for (uint32_t s = 0; s < sectors; s += WRITE_CHUNK) {
        uint32_t n = sectors - s < WRITE_CHUNK ? sectors - s : WRITE_CHUNK;
        uint32_t off = s * BLOCK_SECTOR;
        memset(buf, 0, chunk);
        if (src && off < bytes) {
            uint32_t take = bytes - off;
            if (take > n * BLOCK_SECTOR) take = n * BLOCK_SECTOR;
            memcpy(buf, src + off, take);
        }
        sum = boot_sum(sum, buf, (size_t)n * BLOCK_SECTOR);
        if (!dev->write(dev, lba + s, n, buf)) {
            kfree(buf);
            return false;
        }
    }
    kfree(buf);
    if (sum_out) *sum_out = sum;
    return true;
}

/* ------------------------------------------------------------- planning */

static int plan_whole(block_dev_t *dev, install_plan_t *p) {
    uint64_t first = 2048;                       /* 1 MiB alignment */
    uint64_t last_usable = dev->sectors - 1 - 32 - 1;   /* backup GPT */
    if (first + BOOT_PART_SECTORS + ROOT_PART_MIN > last_usable) return -ENOMEM;
    uint64_t root = last_usable - (first + BOOT_PART_SECTORS) + 1;
    if (root > ROOT_PART_MAX) root = ROOT_PART_MAX;
    memset(p, 0, sizeof *p);
    p->boot_lba = first;
    p->boot_sectors = BOOT_PART_SECTORS;
    p->root_lba = first + BOOT_PART_SECTORS;
    p->root_sectors = root;
    return 0;
}

/* Dual boot only ever adds space at the end of the used area, so no existing
 * partition can move.  The disk's own metadata at the front and back is left
 * where it is. */
static int plan_dual(block_dev_t *dev, install_plan_t *p, const part_entry_t *existing,
                     int n, bool gpt) {
    uint64_t end = 0;
    for (int i = 0; i < n; i++) {
        uint64_t e = existing[i].start_lba + existing[i].sectors;
        if (e > end) end = e;
    }
    uint64_t start = ALIGN_UP(end ? end : 2048, 2048);
    uint64_t usable_end = gpt ? dev->sectors - 34 : dev->sectors;
    if (start + BOOT_PART_SECTORS + ROOT_PART_MIN > usable_end) return -ENOSPC;
    uint64_t root = usable_end - (start + BOOT_PART_SECTORS);
    if (root > ROOT_PART_MAX) root = ROOT_PART_MAX;
    memset(p, 0, sizeof *p);
    p->boot_lba = start;
    p->boot_sectors = BOOT_PART_SECTORS;
    p->root_lba = start + BOOT_PART_SECTORS;
    p->root_sectors = root;
    p->dual = true;
    for (int i = 0; i < n; i++) {
        if (existing[i].type != 0xEE) {         /* not the protective entry */
            p->other_lba = (uint32_t)existing[i].start_lba;
            break;
        }
    }
    return 0;
}

/* --------------------------------------------------------------- pieces */

static int write_boot_payload(block_dev_t *dev, const install_plan_t *p,
                              const uint8_t *orig_mbr, stream_t *out) {
    uint32_t menu_bytes = (uint32_t)(_binary_bootmenu_bin_end - _binary_bootmenu_bin_start);
    uint32_t shim_bytes = (uint32_t)(_binary_bootshim_bin_end - _binary_bootshim_bin_start);
    uint32_t kernel_bytes = (uint32_t)(_kernel_file_end - _kernel64_start);
    if (menu_bytes > SPIRAL_BOOT_STAGE2_SECTORS * BLOCK_SECTOR) return -ENOSPC;
    if (shim_bytes > SPIRAL_BOOT_SHIM_SECTORS * BLOCK_SECTOR) return -ENOSPC;
    uint32_t kernel_sectors = (kernel_bytes + BLOCK_SECTOR - 1) / BLOCK_SECTOR;
    if (SPIRAL_BOOT_KERNEL_LBA + kernel_sectors > p->boot_sectors) return -ENOSPC;

    if (!write_padded(dev, p->boot_lba + 1, _binary_bootmenu_bin_start,
                      menu_bytes, SPIRAL_BOOT_STAGE2_SECTORS, NULL))
        return -EIO;

    uint8_t zero[BLOCK_SECTOR];
    memset(zero, 0, sizeof zero);
    if (!write_sector(dev, p->boot_lba + SPIRAL_BOOT_SAVED_MBR_LBA,
                      orig_mbr ? orig_mbr : zero))
        return -EIO;

    uint32_t shim_sum = 0, kernel_sum = 0;
    if (!write_padded(dev, p->boot_lba + SPIRAL_BOOT_SHIM_LBA,
                      _binary_bootshim_bin_start, shim_bytes,
                      SPIRAL_BOOT_SHIM_SECTORS, &shim_sum))
        return -EIO;
    if (!write_padded(dev, p->boot_lba + SPIRAL_BOOT_KERNEL_LBA,
                      _kernel64_start, kernel_bytes, kernel_sectors, &kernel_sum))
        return -EIO;

    spiral_boot_hdr_t h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, SPIRAL_BOOT_MAGIC, 8);
    h.version = SPIRAL_BOOT_VERSION;
    h.flags = p->dual ? SPIRAL_BOOT_FLAG_PREVIOUS : 0;
    h.boot_lba = (uint32_t)p->boot_lba;
    h.stage2_lba = (uint32_t)p->boot_lba + 1;
    h.stage2_sectors = SPIRAL_BOOT_STAGE2_SECTORS;
    h.orig_mbr_lba = p->dual ? (uint32_t)p->boot_lba + SPIRAL_BOOT_SAVED_MBR_LBA : 0;
    h.other_lba = p->other_lba;
    h.menu_ticks = 91;                            /* five seconds at 18.2 Hz */
    h.segments = SPIRAL_BOOT_SEGMENTS;
    h.seg[0].lba = (uint32_t)p->boot_lba + SPIRAL_BOOT_SHIM_LBA;
    h.seg[0].sectors = SPIRAL_BOOT_SHIM_SECTORS;
    h.seg[0].load = 0x00100000;
    h.seg[0].bytes = SPIRAL_BOOT_SHIM_SECTORS * BLOCK_SECTOR;
    h.seg[0].sum = shim_sum;
    h.seg[1].lba = (uint32_t)p->boot_lba + SPIRAL_BOOT_KERNEL_LBA;
    h.seg[1].sectors = kernel_sectors;
    h.seg[1].load = 0x01000000;
    h.seg[1].bytes = kernel_sectors * BLOCK_SECTOR;
    h.seg[1].sum = kernel_sum;
    ksnprintf(h.title, sizeof h.title, "Spiral OS %s", SPIRAL_VERSION);
    h.crc = part_crc32(&h, offsetof(spiral_boot_hdr_t, crc));

    uint8_t sector[BLOCK_SECTOR];
    memset(sector, 0, sizeof sector);
    memcpy(sector, &h, sizeof h);
    if (!write_sector(dev, p->boot_lba, sector)) return -EIO;
    if (dev->flush) dev->flush(dev);
    if (out)
        stream_printf(out,
                      "install: boot chain: menu %u B, shim %u B, kernel %u B "
                      "(%u sectors) at LBA %llu\n",
                      menu_bytes, shim_bytes, kernel_bytes, kernel_sectors,
                      (unsigned long long)(p->boot_lba + SPIRAL_BOOT_KERNEL_LBA));
    return 0;
}

static int write_boot_mbr(block_dev_t *dev, const install_plan_t *p) {
    uint8_t mbr[BLOCK_SECTOR];
    if (!dev->read || !dev->read(dev, 0, 1, mbr)) return -EIO;
    uint32_t code = (uint32_t)(_binary_bootmbr_bin_end - _binary_bootmbr_bin_start);
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return -EINVAL;
    if (code > 446 || code <= SPIRAL_MBR_MAGIC_OFFSET + 4) return -EINVAL;
    memcpy(mbr, _binary_bootmbr_bin_start, code);
    memset(mbr + code, 0, 446 - code);
    uint32_t lba = (uint32_t)p->boot_lba;
    memcpy(mbr + SPIRAL_MBR_PATCH_OFFSET, &lba, sizeof lba);
    if (memcmp(mbr + SPIRAL_MBR_MAGIC_OFFSET, SPIRAL_MBR_MAGIC, 4)) return -EINVAL;
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    if (!write_sector(dev, 0, mbr)) return -EIO;
    if (dev->flush) dev->flush(dev);
    return 0;
}

static int install_root(block_dev_t *dev, const install_plan_t *p, fs_node *src,
                        stream_t *out) {
    int rc = spiralfs_format(dev, p->root_lba, p->root_sectors);
    if (rc < 0) return rc;
    spiralfs_t *fs = spiralfs_mount(dev, p->root_lba, p->root_sectors);
    if (!fs) return -EIO;
    rc = spiralfs_import_tree(fs, src);
    if (rc == 0) {
        char conf[192];
        int n = ksnprintf(conf, sizeof conf,
                          "%smode=%s\nroot=%llu\nboot=%llu\nversion=%s\n",
                          INSTALL_HEADER, p->dual ? "dual" : "whole",
                          (unsigned long long)p->root_lba,
                          (unsigned long long)p->boot_lba, SPIRAL_VERSION);
        if (n <= 0 || (size_t)n >= sizeof conf) rc = -ENAMETOOLONG;
        if (rc == 0) {
            rc = spiralfs_create(fs, "/etc/install.conf", false, NULL);
            if (rc == -EEXIST) rc = 0;
        }
        if (rc == 0) rc = spiralfs_write(fs, "/etc/install.conf", 0, conf, (size_t)n);
    }
    spiralfs_unmount(fs);
    if (dev->flush) dev->flush(dev);
    if (rc < 0) return rc;

    /* Verify from a clean mount, not from the writer's cached state. */
    fs = spiralfs_mount(dev, p->root_lba, p->root_sectors);
    if (!fs) return -EIO;
    uint64_t blocks = 0, free_blocks = 0, files = 0, replays = 0;
    rc = spiralfs_statfs(fs, &blocks, &free_blocks, &files, &replays);
    char conf[64] = { 0 };
    long got = spiralfs_read(fs, "/etc/install.conf", 0, conf, sizeof conf - 1);
    spiralfs_unmount(fs);
    if (rc < 0 || files == 0) return -EIO;
    if (got <= 0 || memcmp(conf, INSTALL_HEADER, sizeof INSTALL_HEADER - 1)) return -EIO;
    if (out)
        stream_printf(out, "install: spiralfs verified: %llu files, %llu/%llu blocks free\n",
                      (unsigned long long)files, (unsigned long long)free_blocks,
                      (unsigned long long)blocks);
    return 0;
}

/* Read the boot payload back and prove it is what stage 2 will load. */
static int verify_boot(block_dev_t *dev, const install_plan_t *p,
                       const uint8_t *orig_mbr, stream_t *out) {
    uint8_t sector[BLOCK_SECTOR];
    if (!dev->read(dev, p->boot_lba, 1, sector)) return -EIO;
    spiral_boot_hdr_t h;
    memcpy(&h, sector, sizeof h);
    if (memcmp(h.magic, SPIRAL_BOOT_MAGIC, 8)) return -EINVAL;
    if (h.version != SPIRAL_BOOT_VERSION) return -EINVAL;
    if (h.crc != part_crc32(&h, offsetof(spiral_boot_hdr_t, crc))) return -EINVAL;
    if (h.segments != SPIRAL_BOOT_SEGMENTS) return -EINVAL;
    if (h.boot_lba != p->boot_lba) return -EINVAL;
    if (h.stage2_lba != p->boot_lba + 1) return -EINVAL;
    for (uint32_t i = 0; i < h.segments; i++) {
        uint32_t sum = 0;
        uint8_t *buf = kzalloc(WRITE_CHUNK * BLOCK_SECTOR);
        if (!buf) return -ENOMEM;
        for (uint32_t s = 0; s < h.seg[i].sectors; s += WRITE_CHUNK) {
            uint32_t n = h.seg[i].sectors - s < WRITE_CHUNK
                       ? h.seg[i].sectors - s : WRITE_CHUNK;
            if (!dev->read(dev, h.seg[i].lba + s, n, buf)) {
                kfree(buf);
                return -EIO;
            }
            sum = boot_sum(sum, buf, (size_t)n * BLOCK_SECTOR);
        }
        kfree(buf);
        if (sum != h.seg[i].sum) return -EINVAL;
    }
    /* Stage 2 is the component that draws the menu, so a short write there
     * would brick the disk with every other check passing.  Read it back and
     * compare it with the blob, padding included. */
    uint32_t menu_bytes = (uint32_t)(_binary_bootmenu_bin_end - _binary_bootmenu_bin_start);
    uint32_t menu_total = SPIRAL_BOOT_STAGE2_SECTORS * BLOCK_SECTOR;
    if (menu_bytes > menu_total) return -EINVAL;
    uint8_t *menu = kzalloc(menu_total);
    if (!menu) return -ENOMEM;
    if (!dev->read(dev, p->boot_lba + 1, SPIRAL_BOOT_STAGE2_SECTORS, menu)) {
        kfree(menu);
        return -EIO;
    }
    bool menu_ok = !memcmp(menu, _binary_bootmenu_bin_start, menu_bytes);
    for (uint32_t i = menu_bytes; menu_ok && i < menu_total; i++)
        if (menu[i]) menu_ok = false;
    kfree(menu);
    if (!menu_ok) return -EINVAL;

    /* The old MBR is what entry 2 runs, so it must be there byte for byte. */
    if (h.flags & SPIRAL_BOOT_FLAG_PREVIOUS) {
        uint8_t saved[BLOCK_SECTOR];
        if (!h.orig_mbr_lba) return -EINVAL;
        if (!dev->read(dev, h.orig_mbr_lba, 1, saved)) return -EIO;
        if (!orig_mbr || memcmp(saved, orig_mbr, BLOCK_SECTOR)) return -EINVAL;
    }

    uint8_t mbr[BLOCK_SECTOR];
    if (!dev->read(dev, 0, 1, mbr)) return -EIO;
    uint32_t code = (uint32_t)(_binary_bootmbr_bin_end - _binary_bootmbr_bin_start);
    if (code > 446) return -EINVAL;
    /* The patch field in the middle is written by the installer, so compare
     * the code around it rather than the whole blob. */
    if (memcmp(mbr, _binary_bootmbr_bin_start, SPIRAL_MBR_PATCH_OFFSET)) return -EINVAL;
    if (memcmp(mbr + SPIRAL_MBR_MAGIC_OFFSET,
               _binary_bootmbr_bin_start + SPIRAL_MBR_MAGIC_OFFSET,
               446 - SPIRAL_MBR_MAGIC_OFFSET)) return -EINVAL;
    uint32_t patched = 0;
    memcpy(&patched, mbr + SPIRAL_MBR_PATCH_OFFSET, sizeof patched);
    if (patched != p->boot_lba) return -EINVAL;
    if (out)
        stream_printf(out,
                      "install: verified: boot header, %u segments, menu %u B, "
                      "MBR stage 1%s\n",
                      h.segments, menu_bytes,
                      (h.flags & SPIRAL_BOOT_FLAG_PREVIOUS) ? ", saved previous MBR" : "");
    return 0;
}

/* ---------------------------------------------------------------- public */

int installer_install(block_dev_t *dev, installer_mode_t mode, fs_node *src,
                      stream_t *out) {
    if (!dev || !src || !dev->read || !dev->write) return -EINVAL;
    if (dev->sectors < 8192) {
        if (out)
            stream_printf(out,
                          "install: %s is %llu KiB and a bootable install needs "
                          "at least 4 MiB; nothing was written.\n",
                          dev->name,
                          (unsigned long long)(dev->sectors / 2));
        return -ENOSPC;
    }
    /* The live store owns this disk; formatting it would corrupt the snapshot
     * the running system still writes to. */
    if (dev->used && store_device() >= 0 && dev->index == store_device())
        return -EBUSY;

    part_entry_t existing[PART_MAX];
    bool gpt = false;
    uint32_t used_total = 0;
    int have = part_scan_full(dev, existing, PART_MAX, &gpt, &used_total);

    install_plan_t plan;
    uint8_t orig_mbr[BLOCK_SECTOR];
    memset(orig_mbr, 0, sizeof orig_mbr);
    int rc;

    if (mode == INSTALLER_DUAL) {
        if (have <= 0) {
            if (out)
                stream_printf(out, have == 0
                              ? "install: %s has no partitions to keep; dual boot needs "
                                "an existing table. 'install %d yes' installs on the "
                                "whole disk.\n"
                              : "install: %s has no readable partition table; dual boot "
                                "needs one. 'install %d yes' installs on the whole "
                                "disk.\n",
                              dev->name, dev->index);
            return have < 0 ? have : -EINVAL;
        }
        /* Where the table ends decides where Spiral's partitions go, and the
         * boot scan has to be able to map the result: dual boot adds two
         * entries.  If it could not, the install would "succeed" and then
         * boot from the ramfs because its root sits past the map. */
        if (used_total + 2 > (uint32_t)PART_MAX) {
            if (out)
                stream_printf(out,
                              "install: the disk's table has %u used entries and dual "
                              "boot adds 2; this kernel maps %d, so the installed root "
                              "would not be found at boot. Nothing was written.\n"
                              "install: erase the disk with 'install N yes', or free "
                              "entries first.\n",
                              (unsigned)used_total, PART_MAX);
            return -ENOSPC;
        }
        if (!dev->read(dev, 0, 1, orig_mbr)) return -EIO;
        rc = plan_dual(dev, &plan, existing, have, gpt);
        if (rc == -ENOSPC) {
            if (out)
                stream_printf(out,
                              "install: no room: the disk has %llu MiB and Spiral "
                              "needs %llu MiB at the end; nothing was written.\n",
                              (unsigned long long)(dev->sectors / 2048),
                              (unsigned long long)((BOOT_PART_SECTORS +
                                                    ROOT_PART_MIN + 2048) / 2048));
            return rc;
        }
        if (rc < 0) return rc;
        part_entry_t add[2];
        memset(add, 0, sizeof add);
        add[0].start_lba = plan.boot_lba;
        add[0].sectors = plan.boot_sectors;
        add[0].type = 0x83;
        strncpy(add[0].name, "SPIRALBOOT", sizeof add[0].name - 1);
        add[1].start_lba = plan.root_lba;
        add[1].sectors = plan.root_sectors;
        add[1].type = 0x83;
        strncpy(add[1].name, "SPIRAL", sizeof add[1].name - 1);
        rc = part_insert(dev, add, 2);
        if (rc == -ENOSPC && !gpt) {
            /* A four-slot MBR with three or four partitions in use has no
             * room for two more; say so instead of only an errno. */
            uint8_t mbr[BLOCK_SECTOR];
            int free_slots = 0;
            if (dev->read(dev, 0, 1, mbr))
                for (int i = 0; i < 4; i++)
                    if (!mbr[446 + i * 16 + 4]) free_slots++;
            if (out)
                stream_printf(out,
                              "install: %s uses a four-slot MBR and %d slot(s) are "
                              "free; dual boot needs 2. Nothing was written.\n"
                              "install: 'install %d yes' uses the whole disk instead.\n",
                              dev->name, free_slots, dev->index);
            return rc;
        }
        if (rc < 0) return rc;
        if (out)
            stream_printf(out,
                          "install: %s: dual boot, %d existing partition(s) kept, "
                          "boot at LBA %llu, root at LBA %llu\n",
                          dev->name, have,
                          (unsigned long long)plan.boot_lba,
                          (unsigned long long)plan.root_lba);
    } else {
        rc = plan_whole(dev, &plan);
        if (rc < 0) return rc;
        part_entry_t parts[5];
        memset(parts, 0, sizeof parts);
        parts[0].start_lba = plan.boot_lba;
        parts[0].sectors = plan.boot_sectors;
        parts[0].type = 0x83;
        strncpy(parts[0].name, "SPIRALBOOT", sizeof parts[0].name - 1);
        parts[1].start_lba = plan.root_lba;
        parts[1].sectors = plan.root_sectors;
        parts[1].type = 0x83;
        strncpy(parts[1].name, "SPIRAL", sizeof parts[1].name - 1);
        /* Five slots force a GPT; the unused ones are skipped. */
        rc = part_write(dev, parts, 5);
        if (rc < 0) return rc;
        if (out)
            stream_printf(out,
                          "install: %s: whole disk, GPT, boot at LBA %llu, "
                          "root at LBA %llu (%llu MiB)\n",
                          dev->name, (unsigned long long)plan.boot_lba,
                          (unsigned long long)plan.root_lba,
                          (unsigned long long)(plan.root_sectors / 2048));
    }

    rc = write_boot_payload(dev, &plan, plan.dual ? orig_mbr : NULL, out);
    if (rc < 0) { kprintf("  install: boot payload: %d\n", rc); return rc; }
    rc = install_root(dev, &plan, src, out);
    if (rc < 0) { kprintf("  install: root volume: %d\n", rc); return rc; }
    rc = write_boot_mbr(dev, &plan);
    if (rc < 0) { kprintf("  install: MBR stage 1: %d\n", rc); return rc; }
    rc = verify_boot(dev, &plan, plan.dual ? orig_mbr : NULL, out);
    if (rc < 0) { kprintf("  install: verification: %d\n", rc); return rc; }

    if (out) {
        if (plan.dual) {
            stream_printf(out,
                          "install: dual boot ready: entry 1 boots Spiral, entry 2 "
                          "runs the previous bootloader (partition at LBA %u)\n",
                          plan.other_lba);
            stream_printf(out, "install: reboot and remove the install media\n");
        } else {
            stream_printf(out, "install: bootable: reboot and remove the install media\n");
        }
    }
    return 0;
}

/* ------------------------------------------------------- installed volume */

static struct {
    bool        ready;
    int         dev;
    uint64_t    lba, sectors;
    uint64_t    synced;
    uint64_t    last_tick;
    spiralfs_t *fs;
    char        path[24];
} vol;

bool installer_volume_ready(void) { return vol.ready; }
int installer_volume_device(void) { return vol.ready ? vol.dev : -1; }
uint64_t installer_volume_bytes(void) { return vol.ready ? vol.sectors * BLOCK_SECTOR : 0; }
const char *installer_volume_path(void) { return vol.ready ? vol.path : "none"; }

/* The installed root is the partition whose first sector is a spiralfs
 * superblock and whose /etc/install.conf carries the install marker. */
bool installer_find_volume(block_dev_t *dev, uint64_t *lba, uint64_t *sectors,
                          int *part_no) {
    if (!dev) return false;
    part_entry_t parts[PART_MAX];
    bool gpt = false;
    uint32_t used = 0;
    int n = part_scan_full(dev, parts, PART_MAX, &gpt, &used);
    if (n <= 0) return false;
    if (used > (uint32_t)PART_MAX) {
        /* The root may well be in the part of the table this kernel cannot
         * map, so say why the boot stays on the ramfs instead of leaving a
         * generic 'no disk' message. */
        kprintf("\033[1;33m[warn]\033[0m installed volume: %s has %u used table "
                "entries and this kernel maps %d, so the root was not found\n",
                dev->name, (unsigned)used, PART_MAX);
        return false;
    }
    for (int i = 0; i < n; i++) {
        spiralfs_t *fs = spiralfs_mount(dev, parts[i].start_lba, parts[i].sectors);
        if (!fs) continue;
        char conf[64] = { 0 };
        long got = spiralfs_read(fs, "/etc/install.conf", 0, conf, sizeof conf - 1);
        spiralfs_unmount(fs);
        if (got > 0 && !memcmp(conf, INSTALL_HEADER, sizeof INSTALL_HEADER - 1)) {
            if (lba) *lba = parts[i].start_lba;
            if (sectors) *sectors = parts[i].sectors;
            if (part_no) *part_no = (int)parts[i].slot + 1;
            return true;
        }
    }
    return false;
}

bool installer_boot_volume(block_dev_t *dev) {
    if (!dev || vol.ready) return false;
    uint64_t lba, sectors;
    int part_no = 1;
    if (!installer_find_volume(dev, &lba, &sectors, &part_no)) return false;

    spiralfs_t *fs = spiralfs_mount(dev, lba, sectors);
    if (!fs) return false;
    fs_node *shadow = fs_alloc_root();
    if (!shadow) { spiralfs_unmount(fs); return false; }
    fs_node *old = fs_root();
    fs_set_root(shadow);
    if (spiralfs_export_tree(fs, shadow) < 0) {
        fs_set_root(old);
        fs_free_tree(shadow);
        spiralfs_unmount(fs);
        return false;
    }
    fs_set_root(shadow);
    fs_free_tree(old);

    vol.ready = true;
    vol.dev = dev->index;
    vol.lba = lba;
    vol.sectors = sectors;
    vol.fs = fs;
    vol.synced = fs_changes();
    vol.last_tick = arch_ticks_ms();
    ksnprintf(vol.path, sizeof vol.path, "%s%d", dev->name, part_no);
    return true;
}

void installer_volume_close(void) {
    if (!vol.ready) return;
    if (vol.fs) spiralfs_unmount(vol.fs);
    vol.fs = NULL;
    vol.ready = false;
    vol.path[0] = 0;
}

bool installer_sync_volume(bool force) {
    if (!vol.ready) return false;
    if (!force && fs_changes() == vol.synced) return true;
    const block_dev_t *dev = block_at(vol.dev);
    if (!dev) return false;
    int rc = spiralfs_sync_tree(vol.fs, fs_root());
    if (dev->flush) dev->flush((block_dev_t *)dev);
    if (rc == 0) vol.synced = fs_changes();
    return rc == 0;
}

void installer_volume_tick(void) {
    if (!vol.ready || fs_changes() == vol.synced) return;
    uint64_t now = arch_ticks_ms();
    if (now - vol.last_tick < 4000) return;
    vol.last_tick = now;
    installer_sync_volume(false);
}

/* ---------------------------------------------------------------- tests */

#ifdef SPIRAL_SELFTEST

#define INSTALL_TEST_SECTORS 24576u          /* 12 MiB RAM disk */
#define INSTALL_FOREIGN_LBA  2048u
#define INSTALL_FOREIGN_LEN  2048u

static bool ram_read(block_dev_t *d, uint64_t lba, uint32_t count, void *buf) {
    uint8_t *mem = d->priv;
    if (lba + count > INSTALL_TEST_SECTORS) return false;
    memcpy(buf, mem + lba * BLOCK_SECTOR, (size_t)count * BLOCK_SECTOR);
    return true;
}

static bool ram_write(block_dev_t *d, uint64_t lba, uint32_t count, const void *buf) {
    uint8_t *mem = d->priv;
    if (lba + count > INSTALL_TEST_SECTORS) return false;
    memcpy(mem + lba * BLOCK_SECTOR, buf, (size_t)count * BLOCK_SECTOR);
    return true;
}

static bool ram_flush(block_dev_t *d) { (void)d; return true; }

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool tree_ok(spiralfs_t *fs) {
    static const char want[] = "welcome to spiral\n";
    char motd[32] = { 0 };
    long got = spiralfs_read(fs, "/etc/motd", 0, motd, sizeof motd - 1);
    if (got != (long)(sizeof want - 1) || memcmp(motd, want, sizeof want - 1))
        return false;
    uint8_t *big = kzalloc(5200);
    if (!big) return false;
    long n = spiralfs_read(fs, "/home/user/big.bin", 0, big, 5200);
    bool ok = n == 5200;
    for (int i = 0; ok && i < 5200; i++)
        if (big[i] != (uint8_t)(i * 7 + 3)) ok = false;
    kfree(big);
    return ok;
}

/* Every step records a name, so a failure in CI says which part of the
 * install is wrong instead of just "false". */
static bool install_case(installer_mode_t mode, bool seed_gpt, const char **why) {
    const char *step = "allocate the RAM disk";
    uint8_t *mem = kzalloc((size_t)INSTALL_TEST_SECTORS * BLOCK_SECTOR);
    fs_node *src = NULL;
    bool ok = false;
    if (!mem) goto done;
    block_dev_t dev;
    memset(&dev, 0, sizeof dev);
    dev.sector_size = BLOCK_SECTOR;
    dev.sectors = INSTALL_TEST_SECTORS;
    dev.index = -1;
    dev.priv = mem;
    dev.read = ram_read;
    dev.write = ram_write;
    dev.flush = ram_flush;
    strncpy(dev.name, "ram0", sizeof dev.name - 1);

    uint8_t foreign[BLOCK_SECTOR];
    memset(foreign, 0, sizeof foreign);
    for (int i = 0; i < 446; i++) foreign[i] = (uint8_t)(0x40 + (i % 13));
    foreign[446 + 0] = 0x80;                 /* bootable */
    foreign[446 + 4] = 0x83;
    put32(foreign + 446 + 8, INSTALL_FOREIGN_LBA);
    put32(foreign + 446 + 12, INSTALL_FOREIGN_LEN);
    foreign[510] = 0x55;
    foreign[511] = 0xAA;
    uint8_t sentinel[BLOCK_SECTOR];
    for (int i = 0; i < BLOCK_SECTOR; i++) sentinel[i] = (uint8_t)(0xA5 ^ i);
    if (mode == INSTALLER_DUAL) {
        step = "seed a foreign partition table";
        if (seed_gpt) {
            part_entry_t seed[5];
            memset(seed, 0, sizeof seed);
            seed[0].start_lba = INSTALL_FOREIGN_LBA;
            seed[0].sectors = INSTALL_FOREIGN_LEN;
            seed[0].type = 0x83;
            strncpy(seed[0].name, "FOREIGN", sizeof seed[0].name - 1);
            if (part_write(&dev, seed, 5) != 0) goto done;
        } else if (!ram_write(&dev, 0, 1, foreign)) {
            goto done;
        }
        if (!ram_write(&dev, INSTALL_FOREIGN_LBA, 1, sentinel)) goto done;
    }
    /* Whatever stage 1 replaces, byte for byte, is what dual boot must keep. */
    uint8_t before_mbr[BLOCK_SECTOR];
    memset(before_mbr, 0, sizeof before_mbr);
    if (mode == INSTALLER_DUAL && !ram_read(&dev, 0, 1, before_mbr)) goto done;

    step = "build the source tree";
    src = fs_alloc_root();
    fs_node *f = NULL;
    if (!src) goto done;
    if (fs_mkdir_at(src, "etc") != 0) goto done;
    if (fs_mkdir_at(src, "home/user") != 0) goto done;
    if (fs_create_at(src, "etc/motd", &f) != 0 || !f) goto done;
    {
        static const char motd[] = "welcome to spiral\n";
        if (fs_write(f, 0, motd, sizeof motd - 1) != (ssize_t)(sizeof motd - 1)) goto done;
    }
    uint8_t *big = kzalloc(5200);
    if (!big) goto done;
    if (fs_create_at(src, "home/user/big.bin", &f) != 0 || !f) { kfree(big); goto done; }
    for (int i = 0; i < 5200; i++) big[i] = (uint8_t)(i * 7 + 3);
    bool wrote = fs_write(f, 0, big, 5200) == 5200;
    kfree(big);
    if (!wrote) goto done;

    step = "installer_install";
    {   int irc = installer_install(&dev, mode, src, NULL);
        if (irc != 0) {
            kprintf("  install: %s install returned %d\n",
                    mode == INSTALLER_DUAL ? "dual" : "whole", irc);
            goto done;
        }
    }

    step = "partition table";
    part_entry_t parts[PART_MAX];
    bool gpt = false;
    int n = part_scan(&dev, parts, PART_MAX, &gpt);
    if (n != (mode == INSTALLER_DUAL ? 3 : 2)) goto done;
    if (mode == INSTALLER_WHOLE && !gpt) goto done;
    uint64_t boot_lba, root_lba, root_len;
    if (mode == INSTALLER_DUAL) {
        step = "the foreign entry is untouched";
        if (parts[0].start_lba != INSTALL_FOREIGN_LBA ||
            parts[0].sectors != INSTALL_FOREIGN_LEN ||
            parts[0].type != 0x83) goto done;
        if (seed_gpt ? strcmp(parts[0].name, "FOREIGN") != 0
                     : !parts[0].bootable) goto done;
        step = "Spiral is appended after the foreign partition";
        if (parts[1].start_lba != 4096) goto done;
        step = "the foreign first sector is untouched";
        uint8_t back[BLOCK_SECTOR];
        if (!ram_read(&dev, INSTALL_FOREIGN_LBA, 1, back)) goto done;
        if (memcmp(back, sentinel, BLOCK_SECTOR)) goto done;
        boot_lba = parts[1].start_lba;
        root_lba = parts[2].start_lba;
        root_len = parts[2].sectors;
    } else {
        boot_lba = parts[0].start_lba;
        root_lba = parts[1].start_lba;
        root_len = parts[1].sectors;
    }

    /* The boot header and both segments are on the disk and checksummed. */
    step = "boot header";
    uint8_t sec[BLOCK_SECTOR];
    spiral_boot_hdr_t h;
    memset(&h, 0, sizeof h);
    if (!ram_read(&dev, boot_lba, 1, sec)) goto done;
    memcpy(&h, sec, sizeof h);
    if (memcmp(h.magic, SPIRAL_BOOT_MAGIC, 8)) goto done;
    if (h.version != SPIRAL_BOOT_VERSION) goto done;
    step = "boot header checksum";
    if (h.crc != part_crc32(&h, offsetof(spiral_boot_hdr_t, crc))) goto done;
    step = "boot segments";
    if (h.segments != SPIRAL_BOOT_SEGMENTS) goto done;
    if (h.boot_lba != boot_lba) goto done;
    if (h.seg[0].load != 0x00100000 || h.seg[1].load != 0x01000000) goto done;
    if (h.seg[1].sectors == 0) goto done;
    if (mode == INSTALLER_DUAL) {
        step = "dual-boot menu entry";
        if (!(h.flags & SPIRAL_BOOT_FLAG_PREVIOUS)) goto done;
        if (h.orig_mbr_lba != boot_lba + SPIRAL_BOOT_SAVED_MBR_LBA) goto done;
        step = "the previous MBR is saved verbatim";
        if (!ram_read(&dev, h.orig_mbr_lba, 1, sec)) goto done;
        if (memcmp(sec, before_mbr, BLOCK_SECTOR)) goto done;
    } else {
        step = "whole-disk header has no previous entry";
        if (h.flags & SPIRAL_BOOT_FLAG_PREVIOUS) goto done;
        if (h.orig_mbr_lba != 0) goto done;
    }

    /* Stage 1: the code we wrote, with this install's boot LBA patched in. */
    step = "stage 1 in LBA 0";
    if (!ram_read(&dev, 0, 1, sec)) goto done;
    if (memcmp(sec, _binary_bootmbr_bin_start, 16)) goto done;
    step = "stage 1 boot LBA patch";
    if (get32(sec + SPIRAL_MBR_PATCH_OFFSET) != boot_lba) goto done;

    /* The root volume is a clean spiralfs with the source tree. */
    step = "root volume mount";
    spiralfs_t *fs = spiralfs_mount(&dev, root_lba, root_len);
    if (!fs) goto done;
    step = "root volume contents";
    bool tree = tree_ok(fs);
    spiralfs_unmount(fs);
    if (!tree) goto done;

    /* The volume is findable the way the boot path finds it. */
    step = "installed-volume discovery";
    uint64_t found_lba = 0, found_len = 0;
    int found_no = 0;
    if (!installer_find_volume(&dev, &found_lba, &found_len, &found_no)) goto done;
    if (found_lba != root_lba || found_len != root_len) goto done;
    step = "installed-volume partition number";
    if (found_no != (mode == INSTALLER_DUAL ? 3 : 2)) {
        kprintf("  install: root reported as hda%d\n", found_no);
        goto done;
    }

    step = "ok";
    ok = true;
done:
    *why = step;
    if (src) fs_free_tree(src);
    kfree(mem);
    return ok;
}


/* A table with more used entries than the scan buffer holds: the installer
 * cannot see where the table ends, so it must refuse and leave the disk
 * exactly as it was.  Guessing is what put Spiral's partitions inside a
 * partition it never read. */
static bool table_limit_case(uint32_t used_entries, const char **why) {
    const char *step = "allocate the RAM disk";
    uint8_t *mem = kzalloc((size_t)INSTALL_TEST_SECTORS * BLOCK_SECTOR);
    uint8_t *array = NULL;
    fs_node *src = NULL;
    bool ok = false;
    if (!mem) goto done;
    block_dev_t dev;
    memset(&dev, 0, sizeof dev);
    dev.sector_size = BLOCK_SECTOR;
    dev.sectors = INSTALL_TEST_SECTORS;
    dev.index = -1;
    dev.priv = mem;
    dev.read = ram_read;
    dev.write = ram_write;
    dev.flush = ram_flush;
    strncpy(dev.name, "ram0", sizeof dev.name - 1);

    step = "seed the existing partitions";
    part_entry_t seed[PART_MAX];
    memset(seed, 0, sizeof seed);
    int seeded = used_entries < PART_MAX ? (int)used_entries : PART_MAX;
    for (int i = 0; i < seeded; i++) {
        seed[i].start_lba = INSTALL_FOREIGN_LBA + (uint64_t)i * 128;
        seed[i].sectors = 128;
        seed[i].type = 0x83;
        ksnprintf(seed[i].name, sizeof seed[i].name, "P%d", i + 1);
    }
    if (part_write(&dev, seed, seeded) != 0) goto done;

    /* Fill half of the 128 slots so the on-disk table really is larger than
     * PART_MAX, with a valid array CRC. */
    step = "extend the table past what the installer maps";
    uint8_t hdr[BLOCK_SECTOR];
    if (!ram_read(&dev, 1, 1, hdr)) goto done;
    uint64_t entries_lba = 0;
    for (int i = 0; i < 8; i++) entries_lba |= (uint64_t)hdr[72 + i] << (i * 8);
    uint32_t entry_size = get32(hdr + 84);
    uint32_t entry_count = get32(hdr + 80);
    uint32_t array_sectors = (entry_count * entry_size + BLOCK_SECTOR - 1) / BLOCK_SECTOR;
    if (entries_lba == 0 || array_sectors == 0 || array_sectors > 64) goto done;
    array = kzalloc((size_t)array_sectors * BLOCK_SECTOR);
    if (!array) goto done;
    for (uint32_t i = 0; i < array_sectors; i++)
        if (!ram_read(&dev, entries_lba + i, 1, array + (size_t)i * BLOCK_SECTOR))
            goto done;
    for (uint32_t i = PART_MAX; i < used_entries; i++) {
        uint8_t *e = array + (size_t)i * entry_size;
        memset(e, 0, entry_size);
        e[0] = 0x83;                       /* not a GUID, but nonzero */
        uint64_t first = INSTALL_FOREIGN_LBA + (uint64_t)i * 128, last = first + 127;
        for (int k = 0; k < 8; k++) {
            e[32 + k] = (uint8_t)(first >> (k * 8));
            e[40 + k] = (uint8_t)(last >> (k * 8));
        }
    }
    uint32_t crc = part_crc32(array, (size_t)array_sectors * BLOCK_SECTOR);
    for (uint32_t i = 0; i < array_sectors; i++)
        if (!ram_write(&dev, entries_lba + i, 1, array + (size_t)i * BLOCK_SECTOR))
            goto done;
    for (int i = 0; i < 4; i++) hdr[88 + i] = (uint8_t)(crc >> (i * 8));
    for (int i = 0; i < 4; i++) hdr[16 + i] = 0;
    uint32_t hcrc = part_crc32(hdr, 92);
    for (int i = 0; i < 4; i++) hdr[16 + i] = (uint8_t)(hcrc >> (i * 8));
    if (!ram_write(&dev, 1, 1, hdr)) goto done;

    step = "the table really is larger than PART_MAX";
    part_entry_t got[PART_MAX];
    bool gpt = false;
    uint32_t used = 0;
    int n = part_scan_full(&dev, got, PART_MAX, &gpt, &used);
    int want_n = used_entries < PART_MAX ? (int)used_entries : PART_MAX;
    if (n != want_n || used != used_entries) {
        kprintf("  install: table limit: scan %d used %u (wanted %u)\n", n,
                (unsigned)used, (unsigned)used_entries);
        goto done;
    }

    uint8_t before[BLOCK_SECTOR], after[BLOCK_SECTOR];
    if (!ram_read(&dev, 0, 1, before)) goto done;

    step = "allocate a source tree";
    src = fs_alloc_root();
    if (!src) goto done;

    step = "installer refuses the table";
    int rc = installer_install(&dev, INSTALLER_DUAL, src, NULL);
    if (rc != -ENOSPC) {
        kprintf("  install: table limit: install returned %d\n", rc);
        goto done;
    }
    step = "nothing was written";
    if (!ram_read(&dev, 0, 1, after)) goto done;
    if (memcmp(before, after, BLOCK_SECTOR)) goto done;
    if (!ram_read(&dev, 1, 1, after)) goto done;
    if (memcmp(hdr, after, 92)) goto done;
    if (!ram_read(&dev, entries_lba, 1, after)) goto done;
    if (memcmp(array, after, BLOCK_SECTOR)) goto done;

    step = "ok";
    ok = true;
done:
    *why = step;
    if (src) fs_free_tree(src);
    kfree(array);
    kfree(mem);
    return ok;
}


/* A four-slot MBR that already uses three: dual boot needs two free slots, so
 * the installer must say why it stopped instead of returning a bare errno. */
static bool mbr_slots_case(const char **why) {
    const char *step = "allocate the RAM disk";
    uint8_t *mem = kzalloc((size_t)INSTALL_TEST_SECTORS * BLOCK_SECTOR);
    fs_node *src = NULL;
    bool ok = false;
    if (!mem) goto done;
    block_dev_t dev;
    memset(&dev, 0, sizeof dev);
    dev.sector_size = BLOCK_SECTOR;
    dev.sectors = INSTALL_TEST_SECTORS;
    dev.index = -1;
    dev.priv = mem;
    dev.read = ram_read;
    dev.write = ram_write;
    dev.flush = ram_flush;
    strncpy(dev.name, "ram0", sizeof dev.name - 1);

    step = "seed a three-partition MBR";
    uint8_t mbr[BLOCK_SECTOR];
    memset(mbr, 0, sizeof mbr);
    for (int i = 0; i < 3; i++) {
        uint8_t *e = mbr + 446 + i * 16;
        e[4] = 0x83;
        put32(e + 8, INSTALL_FOREIGN_LBA + (uint32_t)i * 2048);
        put32(e + 12, 2048);
    }
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    if (!ram_write(&dev, 0, 1, mbr)) goto done;

    step = "allocate a source tree";
    src = fs_alloc_root();
    if (!src) goto done;

    step = "dual install is refused, not truncated";
    int rc = installer_install(&dev, INSTALLER_DUAL, src, NULL);
    if (rc != -ENOSPC) {
        kprintf("  install: mbr slots: install returned %d\n", rc);
        goto done;
    }
    step = "the MBR is unchanged";
    uint8_t back[BLOCK_SECTOR];
    if (!ram_read(&dev, 0, 1, back)) goto done;
    if (memcmp(back, mbr, BLOCK_SECTOR)) goto done;

    step = "ok";
    ok = true;
done:
    *why = step;
    if (src) fs_free_tree(src);
    kfree(mem);
    return ok;
}

bool installer_selftest(void) {
    const char *why = NULL;
    if (!install_case(INSTALLER_WHOLE, false, &why)) {
        kprintf("  install: whole disk: %s\n", why ? why : "?");
        return false;
    }
    if (!install_case(INSTALLER_DUAL, false, &why)) {
        kprintf("  install: dual boot on MBR: %s\n", why ? why : "?");
        return false;
    }
    if (!install_case(INSTALLER_DUAL, true, &why)) {
        kprintf("  install: dual boot on GPT: %s\n", why ? why : "?");
        return false;
    }
    /* Dual boot adds two entries to what the boot scan must map, so 15 and
     * 16 used entries must be refused as well as a table past PART_MAX. */
    static const uint32_t limits[] = { PART_MAX - 1, PART_MAX, PART_MAX + 16 };
    for (unsigned i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        if (!table_limit_case(limits[i], &why)) {
            kprintf("  install: table with %u used entries: %s\n",
                    (unsigned)limits[i], why ? why : "?");
            return false;
        }
    }
    if (!mbr_slots_case(&why)) {
        kprintf("  install: full MBR: %s\n", why ? why : "?");
        return false;
    }
    return true;
}

#else


bool installer_selftest(void) { return true; }

#endif /* SPIRAL_SELFTEST */
