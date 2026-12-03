/* Spiral - Multiboot 1 / Multiboot 2 information parsing
 *
 * The physical addresses handed over by the loader are read directly: both
 * loaders put their information structure in memory below 4 GiB, and the
 * kernel's bootstrap page tables identity-map the low 2 MiB and the kernel
 * window.  QEMU and GRUB both keep the structure in low memory; a loader that
 * does not cannot be supported without a dynamic mapping, so the parser checks
 * the bounds first and reports "not supplied" instead of faulting.
 */
#include "bootinfo.h"

#define LOW_LIMIT 0x00200000ULL   /* the bootstrap identity map covers 0..2 MiB */

static bootinfo_t bi;

static inline uint8_t  rd8(uint64_t p)  { return *(const volatile uint8_t *)(uintptr_t)p; }
static inline uint16_t rd16(uint64_t p) { return *(const volatile uint16_t *)(uintptr_t)p; }
static inline uint32_t rd32(uint64_t p) { return *(const volatile uint32_t *)(uintptr_t)p; }
static inline uint64_t rd64(uint64_t p) { return *(const volatile uint64_t *)(uintptr_t)p; }

static bool low_ok(uint64_t p, size_t n) {
    return p < LOW_LIMIT && n <= LOW_LIMIT && p + n <= LOW_LIMIT;
}

static const char *safe_string(uint64_t p) {
    if (!p || !low_ok(p, 1)) return NULL;
    /* Bound the scan so a bogus pointer cannot walk past low memory. */
    for (size_t i = 0; i < 4096; i++) {
        if (p + i >= LOW_LIMIT) return NULL;
        if (rd8(p + i) == 0) return (const char *)(uintptr_t)p;
    }
    return NULL;
}

/* ------------------------------------------------------------- Multiboot 1 */

static void parse_mb1(uint32_t addr) {
    if (!addr || !low_ok(addr, 112)) return;

    uint32_t flags = rd32(addr);
    bi.mem_lower_kb = rd32(addr + 4);
    bi.mem_upper_kb = rd32(addr + 8);
    bi.mem_lower_valid = (flags & (1u << 0)) != 0;
    bi.mem_upper_valid = (flags & (1u << 1)) != 0;
    if (bi.mem_lower_valid && bi.mem_upper_valid)
        bi.mem_total_bytes = (bi.mem_lower_kb + bi.mem_upper_kb) * 1024ULL;

    if (flags & (1u << 2)) {
        const char *cmd = safe_string(rd32(addr + 16));
        if (cmd) bi.cmdline = cmd;
    }
    if (flags & (1u << 9)) {
        const char *name = safe_string(rd32(addr + 64));
        if (name) bi.loader = name;
    }

    if (flags & (1u << 6)) {
        uint32_t len = rd32(addr + 44);
        uint32_t p = rd32(addr + 48);
        bi.mmap_present = (p && low_ok(p, len)) && len >= 20;
        if (bi.mmap_present) {
            uint64_t total = 0;
            uint32_t off = 0;
            while (off + 20 <= len) {
                uint32_t esize = rd32(p + off);
                uint32_t type = rd32(p + off + 20);
                uint64_t base = (uint64_t)rd32(p + off + 4) |
                                ((uint64_t)rd32(p + off + 8) << 32);
                (void)base;
                uint64_t length = (uint64_t)rd32(p + off + 12) |
                                  ((uint64_t)rd32(p + off + 16) << 32);
                if (esize < 20) break;
                if (type == 1) total += length;
                off += esize + 4;
            }
            if (total) bi.mem_total_bytes = total;
        }
    }

    if ((flags & (1u << 12)) && rd8(addr + 109) == 1) {
        bi.fb_addr = rd64(addr + 88);
        bi.fb_pitch = rd32(addr + 96);
        bi.fb_width = rd32(addr + 100);
        bi.fb_height = rd32(addr + 104);
        bi.fb_bpp = rd8(addr + 108);
        bi.fb_type = rd8(addr + 109);
        bi.fb_present = bi.fb_addr != 0 && bi.fb_pitch != 0 &&
                        bi.fb_width >= 640 && bi.fb_height >= 480 &&
                        (bi.fb_bpp == 24 || bi.fb_bpp == 32);
    }
}

/* ------------------------------------------------------------- Multiboot 2 */

#define MB2_TAG_CMDLINE   1
#define MB2_TAG_LOADER    2
#define MB2_TAG_MEMMAP    6
#define MB2_TAG_FB        8
#define MB2_TAG_ACPI_OLD 14
#define MB2_TAG_ACPI_NEW 15

static void parse_mb2(uint32_t addr) {
    if (!addr || !low_ok(addr, 8)) return;
    uint32_t total = rd32(addr);
    if (total < 16 || total > 65536 || !low_ok(addr, total)) return;

    uint32_t p = addr + 8;
    uint32_t end = addr + total;
    while (p + 8 <= end) {
        uint32_t type = rd32(p);
        uint32_t size = rd32(p + 4);
        if (size < 8 || p + size > end) break;
        if (type == 0) break;

        if (type == MB2_TAG_CMDLINE && size > 8)
            bi.cmdline = safe_string(p + 8);
        else if (type == MB2_TAG_LOADER && size > 8)
            bi.loader = safe_string(p + 8);
        else if (type == MB2_TAG_MEMMAP && size >= 16) {
            uint32_t entry_size = rd32(p + 8);
            if (entry_size < 24) goto next_tag;
            uint64_t usable = 0;
            for (uint32_t e = p + 16; e + entry_size <= p + size; e += entry_size) {
                uint64_t base = rd64(e);
                uint64_t len = rd64(e + 8);
                uint32_t mtype = rd32(e + 16);
                (void)base;
                if (mtype == 1) usable += len;
            }
            bi.mmap_present = true;
            if (usable) bi.mem_total_bytes = usable;
        } else if (type == MB2_TAG_FB && size >= 24) {
            bi.fb_addr = rd64(p + 8);
            bi.fb_pitch = rd32(p + 16);
            bi.fb_width = rd32(p + 20);
            bi.fb_height = rd32(p + 24);
            bi.fb_bpp = rd8(p + 28);
            bi.fb_type = rd8(p + 29);
            bi.fb_present = bi.fb_addr != 0 && bi.fb_pitch != 0 &&
                            bi.fb_width >= 640 && bi.fb_height >= 480 &&
                            (bi.fb_bpp == 24 || bi.fb_bpp == 32);
        } else if (type == MB2_TAG_ACPI_OLD && size >= 28) {
            /* Tag 14 embeds the 20-byte RSDP; it is not a pointer. */
            if (!bi.acpi_rsdp_valid) {
                memcpy(bi.acpi_rsdp, (const void *)(uintptr_t)(p + 8), 20);
                bi.acpi_rsdp_len = 20;
                bi.acpi_rsdp_valid = true;
            }
        } else if (type == MB2_TAG_ACPI_NEW && size >= 44) {
            /* Tag 15 embeds the 36-byte RSDP and wins over tag 14. */
            memcpy(bi.acpi_rsdp, (const void *)(uintptr_t)(p + 8), 36);
            bi.acpi_rsdp_len = 36;
            bi.acpi_rsdp_valid = true;
        }
next_tag:
        p += (size + 7) & ~7u;
    }
}

/* ------------------------------------------------------------------ entry */

void bootinfo_init(uint32_t magic, uint32_t addr) {
    memset(&bi, 0, sizeof bi);
    bi.magic = magic;
    bi.addr = addr;
    bi.loader = "unknown loader";

    if (magic == MB2_BOOT_MAGIC) {
        bi.valid = true;
        bi.multiboot2 = true;
        parse_mb2(addr);
    } else if (magic == MB1_BOOT_MAGIC) {
        bi.valid = true;
        parse_mb1(addr);
    }
}

const bootinfo_t *bootinfo(void) { return &bi; }
bool bootinfo_multiboot2(void) { return bi.multiboot2; }
const char *bootinfo_name(void) {
    return bi.multiboot2 ? "multiboot2" : bi.valid ? "multiboot1" : "none";
}
