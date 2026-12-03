/* Spiral - on-demand MMIO window
 *
 * PAGING_WINDOW_BASE is in PML4 slot 320 and is never used by the kernel
 * image or by user space.  Each request is rounded out to 2 MiB pages so the
 * device window is one page-table operation, and the same physical range is
 * cached so a repeated probe (soft reboot) does not leak mappings.
 */
#include "paging.h"

#define WIN_ENTRIES  64      /* up to 64 distinct mappings */

typedef struct {
    uint64_t phys;      /* 2 MiB aligned */
    uint64_t virt;      /* 2 MiB aligned */
    uint64_t pages;     /* 2 MiB pages */
} win_map_t;

static win_map_t maps[WIN_ENTRIES];
static int map_count;
static uint64_t next_offset;
static uint64_t *win_pd;
static uint64_t *win_pml4;

static uint64_t *pml4_current(void) {
    return (uint64_t *)(uintptr_t)(arch_read_cr3() & PTE_ADDR_MASK);
}

void paging_flush(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

void paging_init(void) {
    memset(maps, 0, sizeof maps);
    map_count = 0;
    next_offset = 0;
    win_pd = NULL;
    win_pml4 = pml4_current();
}

uint64_t paging_window_used(void) { return next_offset; }

static bool protect_range(uint64_t phys, uint64_t virt, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t p = phys + i * 0x200000ULL;
        uint64_t v = virt + i * 0x200000ULL;
        uint64_t i2 = (v >> 21) & 0x1FF;
        win_pd[i2] = (p & ~0x1FFFFFULL) |
                     PTE_PRESENT | PTE_WRITE | PTE_PWT | PTE_PCD |
                     PTE_HUGE | PTE_NX;
    }
    return true;
}

void *paging_map(uint64_t phys, size_t bytes) {
    if (!bytes) return NULL;
    if (phys + bytes < phys) return NULL;
    /* Bits above 51 are reserved in a page-table address; a value carrying
     * them would install a non-present entry. */
    if (phys >> 52) return NULL;

    uint64_t base = ALIGN_DOWN(phys, 0x200000ULL);
    uint64_t end = ALIGN_UP(phys + bytes, 0x200000ULL);
    uint64_t pages = (end - base) / 0x200000ULL;

    for (int i = 0; i < map_count; i++)
        if (maps[i].phys == base && maps[i].pages == pages)
            return (void *)(uintptr_t)(maps[i].virt + (phys - base));

    if (!win_pml4) win_pml4 = pml4_current();
    if (!win_pml4) return NULL;

    /* One page directory per 1 GiB of the window.  The 512 MiB window stays
     * inside a single PD; the per-1GiB check refuses a mapping that would
     * silently wrap into a second one. */
    uint64_t i4 = (PAGING_WINDOW_BASE >> 39) & 0x1FF;
    uint64_t *pdpt;
    if (!(win_pml4[i4] & PTE_PRESENT)) {
        pdpt = page_alloc();
        if (!pdpt) return NULL;
        memset(pdpt, 0, PAGE_SIZE);
        win_pml4[i4] = (uint64_t)(uintptr_t)pdpt | PTE_PRESENT | PTE_WRITE;
    } else {
        pdpt = (uint64_t *)(uintptr_t)(win_pml4[i4] & PTE_ADDR_MASK);
    }

    uint64_t virt = PAGING_WINDOW_BASE + next_offset;
    if (next_offset + pages * 0x200000ULL > PAGING_WINDOW_SIZE) return NULL;

    uint64_t i3 = (virt >> 30) & 0x1FF;
    if (!(pdpt[i3] & PTE_PRESENT)) {
        win_pd = page_alloc();
        if (!win_pd) return NULL;
        memset(win_pd, 0, PAGE_SIZE);
        pdpt[i3] = (uint64_t)(uintptr_t)win_pd | PTE_PRESENT | PTE_WRITE;
    } else {
        /* Only the first PD is expected; a mapping crossing the 1 GiB
         * boundary is refused instead of overwriting a second PD. */
        if (i3 != ((PAGING_WINDOW_BASE >> 30) & 0x1FF)) return NULL;
        win_pd = (uint64_t *)(uintptr_t)(pdpt[i3] & PTE_ADDR_MASK);
    }
    if (virt + pages * 0x200000ULL > ALIGN_DOWN(PAGING_WINDOW_BASE, 1ULL << 30) +
                                          (1ULL << 30)) return NULL;

    if (!protect_range(base, virt, pages)) return NULL;
    paging_flush();

    if (map_count < WIN_ENTRIES) {
        maps[map_count].phys = base;
        maps[map_count].virt = virt;
        maps[map_count].pages = pages;
        map_count++;
    }
    next_offset += pages * 0x200000ULL;
    return (void *)(uintptr_t)(virt + (phys - base));
}

void *paging_map_rw(uint64_t phys, size_t bytes) { return paging_map(phys, bytes); }
