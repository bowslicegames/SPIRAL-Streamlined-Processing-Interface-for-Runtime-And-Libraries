/* Spiral - linear framebuffer graphics
 *
 * Two backends, tried in order:
 *
 *   bochs-vbe   QEMU's stdvga / Bochs / VirtualBox VBE clone.  The mode is
 *               programmed through the DISPI I/O ports, so no real-mode VBE
 *               call, no VM86 and no BIOS trampoline are needed.  This is the
 *               path `make gui` uses.
 *   multiboot   Whatever mode the boot loader (GRUB) already set, taken from
 *               the Multiboot framebuffer tag in the information structure.
 *
 * The framebuffer lives above the 1 GiB identity map, so it is reached through
 * a private 2 MiB-page window in the higher half
 * (GFX_KERNEL_WINDOW); drawing never touches the identity map that the rest of
 * the kernel relies on.
 */
#include "gfx.h"

/* ------------------------------------------------------------- Bochs VBE */

#define VBE_DISPI_IOPORT_INDEX 0x01CE
#define VBE_DISPI_IOPORT_DATA  0x01CF

#define VBE_DISPI_INDEX_ID           0x0
#define VBE_DISPI_INDEX_XRES         0x1
#define VBE_DISPI_INDEX_YRES         0x2
#define VBE_DISPI_INDEX_BPP          0x3
#define VBE_DISPI_INDEX_ENABLE       0x4
#define VBE_DISPI_INDEX_BANK         0x5
#define VBE_DISPI_INDEX_VIRT_WIDTH   0x6
#define VBE_DISPI_INDEX_VIRT_HEIGHT  0x7
#define VBE_DISPI_INDEX_X_OFFSET     0x8
#define VBE_DISPI_INDEX_Y_OFFSET     0x9

#define VBE_DISPI_DISABLED     0x00
#define VBE_DISPI_ENABLED      0x01
#define VBE_DISPI_LFB_ENABLED  0x40
#define VBE_DISPI_NOCLEARMEM   0x80

#define BOCHS_PCI_VENDOR 0x1234
#define BOCHS_PCI_DEVICE 0x1111

static void vbe_write(uint16_t index, uint16_t value) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}

static uint16_t vbe_read(uint16_t index) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg) {
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
                ((uint32_t)fn << 8) | (reg & 0xFC));
    return inl(0xCFC);
}

static bool bochs_lfb_phys(uint64_t *out) {
    for (uint8_t bus = 0; bus < 8; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t fn = 0; fn < 8; fn++) {
                uint32_t id = pci_read32(bus, dev, fn, 0);
                if ((id & 0xFFFF) == 0xFFFF) continue;
                if ((id & 0xFFFF) != BOCHS_PCI_VENDOR || (id >> 16) != BOCHS_PCI_DEVICE)
                    continue;
                uint32_t bar0 = pci_read32(bus, dev, fn, 0x10) & 0xFFFFFFF0u;
                if (!bar0) continue;   /* MMIO disabled until the mode is enabled */
                *out = bar0;
                return true;
            }
        }
    }
    return false;
}

/* --------------------------------------------------------------- paging */

static uint64_t *win_pdpt;
static uint64_t *win_pd;

static void flush_tlb(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

/* Allocate a fresh PML4 slot leading to one page directory. */
static uint64_t *new_window(uint64_t virt) {
    uint64_t *pml4 = (uint64_t *)(arch_read_cr3() & 0x000FFFFFFFFFF000ULL);
    int i4 = (int)((virt >> 39) & 0x1FF);
    uint64_t *pdpt = page_alloc();
    uint64_t *pd = page_alloc();
    if (!pdpt || !pd) {
        if (pdpt) page_free(pdpt);
        if (pd) page_free(pd);
        return NULL;
    }
    pml4[i4] = (uint64_t)pdpt | 0x03;       /* present, writable (supervisor) */
    pdpt[0] = (uint64_t)pd | 0x03;
    flush_tlb();
    return pd;
}

/* Map [phys, phys+bytes) at virt using 2 MiB pages.  Both addresses must be
 * 2 MiB aligned; callers align first and keep the offset themselves. */
static bool map_2m(uint64_t virt, uint64_t phys, size_t bytes, uint64_t flags) {
    if ((virt & 0x1FFFFF) || (phys & 0x1FFFFF)) return false;
    uint64_t *pd;
    if (virt == GFX_KERNEL_WINDOW) {
        if (!win_pd) {
            pd = new_window(virt);
            if (!pd) return false;
            win_pd = pd;
            win_pdpt = (uint64_t *)(((uint64_t *)(arch_read_cr3() & 0x000FFFFFFFFFF000ULL))[(virt >> 39) & 0x1FF] & 0x000FFFFFFFFFF000ULL);
        }
        pd = win_pd;
    } else {
        uint64_t *pml4 = (uint64_t *)(arch_read_cr3() & 0x000FFFFFFFFFF000ULL);
        int i4 = (int)((virt >> 39) & 0x1FF);
        if (!(pml4[i4] & 1)) {
            pd = new_window(virt);
            if (!pd) return false;
        } else {
            uint64_t *pdpt = (uint64_t *)(pml4[i4] & 0x000FFFFFFFFFF000ULL);
            int i3 = (int)((virt >> 30) & 0x1FF);
            if (!(pdpt[i3] & 1)) {
                uint64_t *npd = page_alloc();
                if (!npd) return false;
                pdpt[i3] = (uint64_t)npd | 0x07;
            }
            pd = (uint64_t *)(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
        }
    }
    size_t pages = (bytes + 0x1FFFFF) / 0x200000;
    for (size_t i = 0; i < pages; i++) {
        uint64_t idx = ((virt + i * 0x200000) >> 21) & 0x1FF;
        pd[idx] = (phys + i * 0x200000) | flags | 0x80;  /* 0x80 = PS (2 MiB) */
    }
    flush_tlb();
    return true;
}

/* ---------------------------------------------------------------- state */

static gfx_info_t info;
static int clip_x0, clip_y0, clip_x1 = 1 << 30, clip_y1 = 1 << 30;

bool gfx_ready(void) { return info.ready; }
const gfx_info_t *gfx_info(void) { return &info; }
void gfx_flush(void) { info.frames++; }

static void set_mode(uint32_t w, uint32_t h, uint32_t bpp, uint64_t phys, const char *source) {
    memset(&info, 0, sizeof info);
    info.ready = true;
    info.source = source;
    info.width = w;
    info.height = h;
    info.bpp = bpp;
    info.pitch = w;                    /* pixel pitch; bytes = pitch * bpp/8 */
    info.bytes = w * h * (bpp / 8);
    info.fb_phys = phys;
    uint64_t base = ALIGN_DOWN(phys, 0x200000);
    uint64_t delta = phys - base;
    size_t span = (size_t)delta + info.bytes;
    if (!map_2m(GFX_KERNEL_WINDOW, base, span, 0x03)) {
        info.ready = false;
        info.source = "none";
        info.fb = NULL;
        return;
    }
    info.fb = (volatile uint8_t *)(GFX_KERNEL_WINDOW + delta);
    clip_x0 = clip_y0 = 0;
    clip_x1 = (int)w;
    clip_y1 = (int)h;
}

/* --------------------------------------------------------------- probing */

static bool try_bochs(void) {
    uint16_t id = vbe_read(VBE_DISPI_INDEX_ID);
    if ((id & 0xFF00) != 0xB000 && (id & 0xFF00) != 0x0B00) {
        /* Bochs exposes 0xB0Cx; anything else means no DISPI device. */
        if ((id & 0xF000) != 0xB000) return false;
    }

    uint64_t phys = 0;
    if (!bochs_lfb_phys(&phys)) return false;

    static const uint32_t modes[][2] = {
        { 1024, 768 }, { 800, 600 }, { 640, 480 },
    };

    for (size_t i = 0; i < ARRAY_LEN(modes); i++) {
        uint32_t w = modes[i][0], h = modes[i][1];
        vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        vbe_write(VBE_DISPI_INDEX_XRES, (uint16_t)w);
        vbe_write(VBE_DISPI_INDEX_YRES, (uint16_t)h);
        vbe_write(VBE_DISPI_INDEX_BPP, 32);
        vbe_write(VBE_DISPI_INDEX_VIRT_WIDTH, (uint16_t)w);
        vbe_write(VBE_DISPI_INDEX_VIRT_HEIGHT, (uint16_t)h);
        vbe_write(VBE_DISPI_INDEX_X_OFFSET, 0);
        vbe_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
        vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
        if (vbe_read(VBE_DISPI_INDEX_XRES) == w &&
            vbe_read(VBE_DISPI_INDEX_YRES) == h &&
            vbe_read(VBE_DISPI_INDEX_BPP) == 32) {
            set_mode(w, h, 32, phys, "bochs-vbe");
            return info.ready;
        }
    }
    vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    return false;
}

typedef struct {
    uint32_t flags;
    uint32_t mem_lower, mem_upper;
    uint32_t boot_device, cmdline;
    uint32_t mods_count, mods_addr;
    uint32_t syms[4];
    uint32_t mmap_length, mmap_addr;
    uint32_t drives_length, drives_addr;
    uint32_t config_table, boot_loader_name;
    uint32_t apm_table;
    uint32_t vbe_control_info, vbe_mode_info;
    uint16_t vbe_mode, vbe_interface_seg, vbe_interface_off, vbe_interface_len;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch, framebuffer_width, framebuffer_height;
    uint8_t  framebuffer_bpp, framebuffer_type;
} __attribute__((packed)) mb_info_t;

#define MB_INFO_FRAMEBUFFER 0x00001000

static bool try_multiboot(uint32_t mbi_addr) {
    if (!mbi_addr) return false;
    const mb_info_t *mbi = (const mb_info_t *)(uintptr_t)mbi_addr;
    if (!(mbi->flags & MB_INFO_FRAMEBUFFER)) return false;
    if (mbi->framebuffer_type != 1) return false;           /* 1 = RGB */
    if (mbi->framebuffer_bpp != 24 && mbi->framebuffer_bpp != 32) return false;
    if (mbi->framebuffer_width < 640 || mbi->framebuffer_height < 480) return false;
    if (mbi->framebuffer_width > GFX_MAX_WIDTH || mbi->framebuffer_height > GFX_MAX_HEIGHT)
        return false;
    if (mbi->framebuffer_addr + (uint64_t)mbi->framebuffer_pitch * mbi->framebuffer_height >
        0x1000000000ULL) return false;

    set_mode(mbi->framebuffer_width, mbi->framebuffer_height, mbi->framebuffer_bpp,
             mbi->framebuffer_addr, "multiboot");
    if (!info.ready) return false;
    info.pitch = mbi->framebuffer_pitch / (mbi->framebuffer_bpp / 8);
    return true;
}

bool gfx_probe(void) {
    bool had_mode = info.ready;
    uint32_t w = info.width, h = info.height;
    uint64_t phys = info.fb_phys;
    uint32_t bpp = info.bpp;
    (void)had_mode;

    if (try_bochs()) return true;
    if (had_mode) {
        /* Keep drawing on the mode that worked before. */
        set_mode(w, h, bpp, phys, info.source);
        return info.ready;
    }
    return false;
}

bool gfx_init(uint32_t multiboot_info) {
    memset(&info, 0, sizeof info);
    info.source = "none";
    if (try_bochs()) return true;
    if (try_multiboot(multiboot_info)) return true;
    return false;
}

/* ------------------------------------------------------------- clipping */

void gfx_set_clip(int x0, int y0, int x1, int y1) {
    clip_x0 = x0 < 0 ? 0 : x0;
    clip_y0 = y0 < 0 ? 0 : y0;
    clip_x1 = x1 > (int)info.width ? (int)info.width : x1;
    clip_y1 = y1 > (int)info.height ? (int)info.height : y1;
    if (clip_x1 < clip_x0) clip_x1 = clip_x0;
    if (clip_y1 < clip_y0) clip_y1 = clip_y0;
}

void gfx_clear_clip(void) {
    clip_x0 = clip_y0 = 0;
    clip_x1 = (int)info.width;
    clip_y1 = (int)info.height;
}

static inline void put_raw(int x, int y, uint32_t color) {
    volatile uint8_t *p = info.fb + (size_t)y * info.pitch * (info.bpp / 8) +
                          (size_t)x * (info.bpp / 8);
    if (info.bpp == 32) {
        *(volatile uint32_t *)p = color;
    } else {
        p[0] = (uint8_t)(color);
        p[1] = (uint8_t)(color >> 8);
        p[2] = (uint8_t)(color >> 16);
    }
}

void gfx_put(int x, int y, uint32_t color) {
    if (!info.ready) return;
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1) return;
    put_raw(x, y, color);
    info.pixels++;
}

void gfx_hline(int x, int y, int w, uint32_t color) {
    if (!info.ready || !w) return;
    if (y < clip_y0 || y >= clip_y1) return;
    int x1 = x + w;
    if (x < clip_x0) x = clip_x0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (x1 <= x) return;
    if (!x1) return;
    if (info.bpp == 32) {
        volatile uint32_t *row = (volatile uint32_t *)(info.fb +
            (size_t)y * info.pitch * 4);
        for (int i = x; i < x1; i++) row[i] = color;
    } else {
        for (int i = x; i < x1; i++) put_raw(i, y, color);
    }
    info.pixels += (uint64_t)(x1 - x);
}

void gfx_vline(int x, int y, int h, uint32_t color) {
    if (!info.ready || !h) return;
    if (x < clip_x0 || x >= clip_x1) return;
    int y1 = y + h;
    if (y < clip_y0) y = clip_y0;
    if (y1 > clip_y1) y1 = clip_y1;
    if (y1 <= y) return;
    for (int j = y; j < y1; j++) put_raw(x, j, color);
    info.pixels += (uint64_t)(y1 - y);
}

void gfx_fill(int x, int y, int w, int h, uint32_t color) {
    if (!info.ready || w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) gfx_hline(x, j, w, color);
}

void gfx_rect(int x, int y, int w, int h, uint32_t color) {
    gfx_fill(x, y, w, 1, color);
    gfx_fill(x, y + h - 1, w, 1, color);
    gfx_fill(x, y, 1, h, color);
    gfx_fill(x + w - 1, y, 1, h, color);
}

void gfx_frame(int x, int y, int w, int h, uint32_t color) { gfx_rect(x, y, w, h, color); }

void gfx_round_frame(int x, int y, int w, int h, uint32_t color) {
    gfx_hline(x + 1, y, w - 2, color);
    gfx_hline(x + 1, y + h - 1, w - 2, color);
    gfx_vline(x, y + 1, h - 2, color);
    gfx_vline(x + w - 1, y + 1, h - 2, color);
}

void gfx_clear(uint32_t color) {
    if (!info.ready) return;
    gfx_clear_clip();
    for (uint32_t y = 0; y < info.height; y++) gfx_hline(0, (int)y, (int)info.width, color);
}

/* ----------------------------------------------------------------- text */

int gfx_text_width(const char *s, int scale) {
    int n = 0;
    while (s && s[n]) n++;
    return n * 8 * scale;
}

int gfx_text(int x, int y, const char *s, uint32_t color, int scale) {
    if (!info.ready || !s) return x;
    if (scale < 1) scale = 1;
    int cx = x;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\n') { cx = x; y += 8 * scale; continue; }
        if (c < 0x20 || c > 0x7F) c = '?';
        const uint8_t *g = spiral_font8x8[c - 0x20];
        if (scale == 1) {
            for (int row = 0; row < 8; row++) {
                uint8_t bits = g[row];
                if (!bits) continue;
                int py = y + row;
                if (py < clip_y0 || py >= clip_y1) continue;
                for (int col = 0; col < 8; col++) {
                    if (!((bits >> col) & 1)) continue;
                    int px = cx + col;
                    if (px < clip_x0 || px >= clip_x1) continue;
                    put_raw(px, py, color);
                    info.pixels++;
                }
            }
        } else {
            for (int row = 0; row < 8; row++) {
                uint8_t bits = g[row];
                if (!bits) continue;
                for (int col = 0; col < 8; col++) {
                    if (!((bits >> col) & 1)) continue;
                    gfx_fill(cx + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
        cx += 8 * scale;
        if (cx > (int)info.width) break;
    }
    return cx;
}

int gfx_text_1x(int x, int y, const char *s, uint32_t color) {
    return gfx_text(x, y, s, color, 1);
}

/* --------------------------------------------------------- block moves */

void gfx_save_rect(void *dst, int x, int y, int w, int h) {
    if (!info.ready || !dst) return;
    uint32_t *out = dst;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int px = x + i, py = y + j;
            if (px < 0 || py < 0 || px >= (int)info.width || py >= (int)info.height) {
                *out++ = 0;
                continue;
            }
            if (info.bpp == 32) {
                const volatile uint32_t *row = (const volatile uint32_t *)(info.fb +
                    (size_t)py * info.pitch * 4);
                *out++ = row[px];
            } else {
                const volatile uint8_t *p = info.fb + (size_t)py * info.pitch * 3 + (size_t)px * 3;
                *out++ = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
            }
        }
    }
}

void gfx_restore_rect(const void *src, int x, int y, int w, int h) {
    if (!info.ready || !src) return;
    const uint32_t *in = src;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int px = x + i, py = y + j;
            uint32_t c = *in++;
            if (px < 0 || py < 0 || px >= (int)info.width || py >= (int)info.height) continue;
            put_raw(px, py, c);
        }
    }
    info.pixels += (uint64_t)w * (uint64_t)h;
}
