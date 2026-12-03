/* Spiral - QEMU fw_cfg host inbox
 *
 * The fw_cfg device is a small firmware-provided key/value store exposed on
 * two I/O ports.  QEMU creates an entry for every `-fw_cfg name=...,file=...`
 * option.  We look for the tar archive published as opt/spiral/apps and copy
 * it into the writable filesystem; boot installs its executable files and
 * `app import` can rescan the inbox later.  There
 * is no dependency on a host filesystem driver and no network.
 */
#include "fwcfg.h"
#include "fs.h"
#include "apps.h"

#ifdef SPIRAL_FWCFG

#define FW_CFG_SELECTOR 0x510
#define FW_CFG_DATA     0x511
#define FW_CFG_FILE_DIR 0x19
#define FWCFG_MAX_FILE  (2u * 1024u * 1024u)
#define FWCFG_MAX_DIR   512

static uint16_t rd_be16(void) {
    uint16_t v = inb(FW_CFG_DATA);
    v = (uint16_t)((v << 8) | inb(FW_CFG_DATA));
    return v;
}

static uint32_t rd_be32(void) {
    uint32_t v = inb(FW_CFG_DATA);
    v = (v << 8) | inb(FW_CFG_DATA);
    v = (v << 8) | inb(FW_CFG_DATA);
    v = (v << 8) | inb(FW_CFG_DATA);
    return v;
}

/* Look up an entry in the fw_cfg file directory.  Returns false when the
 * device or the named blob is absent. */
static bool fwcfg_find(const char *want, uint16_t *selector, uint32_t *size) {
    outw(FW_CFG_SELECTOR, FW_CFG_FILE_DIR);
    uint32_t count = rd_be32();
    if (count == 0xFFFFFFFFu || count > FWCFG_MAX_DIR) return false;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry_size = rd_be32();
        uint16_t entry_select = rd_be16();
        (void)rd_be16();                    /* reserved */
        char name[57];
        for (int j = 0; j < 56; j++) name[j] = (char)inb(FW_CFG_DATA);
        name[56] = 0;
        if (strcmp(name, want)) continue;
        if (entry_size == 0 || entry_size > FWCFG_MAX_FILE) return false;
        *selector = entry_select;
        *size = entry_size;
        return true;
    }
    return false;
}

int fwcfg_import(void) {
    uint16_t selector = 0;
    uint32_t size = 0;
    static const char *const names[] = { "opt/spiral/apps", "opt/spiral/inbox" };

    for (size_t n = 0; n < ARRAY_LEN(names); n++) {
        if (!fwcfg_find(names[n], &selector, &size)) continue;

        uint8_t *data = kmalloc(size);
        if (!data) {
            kprintf("\033[1;33m[warn]\033[0m host inbox: %lu bytes, out of memory\n",
                    (unsigned long)size);
            return 0;
        }
        outw(FW_CFG_SELECTOR, selector);
        for (uint32_t i = 0; i < size; i++) data[i] = inb(FW_CFG_DATA);

        if (fs_mkdir_p("/home/user/import") < 0) {
            kfree(data);
            return 0;
        }
        fs_node *dir = fs_lookup("/home/user/import");
        if (!dir) {
            kfree(data);
            return 0;
        }

        bool tar = size >= 512 && !memcmp(data + 257, "ustar", 5);
        int files;
        if (tar) {
            files = tar_unpack(dir, data, size);
        } else {
            fs_node *f = NULL;
            files = 0;
            if (fs_create("/home/user/import/host.bin", &f) == 0 && f) {
                fs_truncate(f);
                if (fs_write(f, 0, data, size) == (ssize_t)size) files = 1;
            }
        }
        kfree(data);

        int installed = 0;
        if (files > 0) {
            for (fs_node *c = dir->children; c; c = c->next) {
                if (c->type != FS_FILE) continue;
                char path[160];
                ksnprintf(path, sizeof path, "/home/user/import/%s", c->name);
                if (apps_install(path, stream_null(), stream_null()) == 0) installed++;
            }
            kprintf("\033[32m[ ok ]\033[0m host inbox: %d file%s -> /home/user/import, "
                    "%d package%s installed\n", files, files == 1 ? "" : "s",
                    installed, installed == 1 ? "" : "s");
        }
        return files;
    }
    return 0;
}

#else

/* A normal image contains no fw_cfg code and never programs ports 0x510/0x511. */
int fwcfg_import(void) { return 0; }

#endif /* SPIRAL_FWCFG */
