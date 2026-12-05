/* Spiral - kernel page tables: MMIO window and kernel W^X
 *
 * PAGING_WINDOW_BASE is in PML4 slot 320 and is never used by the kernel
 * image or by user space.  Each request is rounded out to 2 MiB pages so the
 * device window is one page-table operation, and the same physical range is
 * cached so a repeated probe (soft reboot) does not leak mappings.
 *
 * The bootstrap loader maps the kernel with 2 MiB pages that are writable and
 * executable.  paging_protect_kernel() splits those pages and applies the
 * linker's three permission classes, so code is R-X, rodata is R+NX and data,
 * bss, heap and page arena are RW+NX.  CR0.WP is already set by arch_init(),
 * so the permissions are enforced for the kernel itself, not just user space.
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

/* Kernel section boundaries from linker64.ld. */
extern char _kernel_text_start[], _kernel_text_end[];
extern char _kernel_rodata_start[], _kernel_rodata_end[];
extern char _kernel_data_start[], _kernel_data_end[];
extern char _kernel64_end[];

static uint64_t *pml4_current(void) {
    return (uint64_t *)(uintptr_t)(arch_read_cr3() & PTE_ADDR_MASK);
}

void paging_flush(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

static void invlpg(uint64_t va) {
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

void paging_init(void) {
    memset(maps, 0, sizeof maps);
    map_count = 0;
    next_offset = 0;
    win_pd = NULL;
    win_pml4 = pml4_current();
}

uint64_t paging_window_used(void) { return next_offset; }

/* Flags of the entry that maps va, or 0 when it is not mapped.  Works through
 * 1 GiB and 2 MiB leaves so callers never guess the table level. */
uint64_t paging_query(uint64_t va) {
    uint64_t *pml4 = pml4_current();
    if (!pml4) return 0;
    uint64_t e = pml4[(va >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(e & PTE_ADDR_MASK);
    e = pdpt[(va >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_HUGE) return e;
    uint64_t *pd = (uint64_t *)(uintptr_t)(e & PTE_ADDR_MASK);
    e = pd[(va >> 21) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_HUGE) return e;
    uint64_t *pt = (uint64_t *)(uintptr_t)(e & PTE_ADDR_MASK);
    return pt[(va >> 12) & 0x1FF];
}

static bool kernel_page_flags(uint64_t pa, uint64_t *out) {
    uint64_t text_start = (uint64_t)(uintptr_t)_kernel_text_start;
    uint64_t text_end = (uint64_t)(uintptr_t)_kernel_text_end;
    uint64_t ro_start = (uint64_t)(uintptr_t)_kernel_rodata_start;
    uint64_t ro_end = (uint64_t)(uintptr_t)_kernel_rodata_end;

    uint64_t f = PTE_PRESENT;
    if (pa >= text_start && pa < text_end) {
        /* executable, read-only */
        f |= 0;
    } else if (pa >= ro_start && pa < ro_end) {
        f |= PTE_NX;                        /* read-only data */
    } else {
        f |= PTE_WRITE | PTE_NX;            /* data, bss, heap, page arena */
    }
    *out = f;
    return true;
}

/* The AP trampoline runs from low memory, which paging_protect_kernel()
 * deliberately marks NX.  Make the page executable again before starting
 * secondary CPUs: with EFER.NXE still clear at that point a stale NX bit is a
 * reserved-bit fault, and the AP would triple fault on its first fetch. */
bool paging_allow_exec(uint64_t virt, size_t bytes) {
    uint64_t *pml4 = pml4_current();
    if (!pml4 || !(pml4[0] & PTE_PRESENT)) return false;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4[0] & PTE_ADDR_MASK);
    if (!(pdpt[0] & PTE_PRESENT) || (pdpt[0] & PTE_HUGE)) return false;
    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt[0] & PTE_ADDR_MASK);
    uint64_t first = virt & ~0x1FFFFFULL;
    uint64_t last = (virt + bytes - 1) & ~0x1FFFFFULL;
    for (uint64_t base = first; base <= last; base += 0x200000ULL) {
        size_t i2 = (base >> 21) & 0x1FF;
        if (!(pd[i2] & PTE_PRESENT)) return false;
        if (pd[i2] & PTE_HUGE) {
            /* Split the 2 MiB page, then run the range through the 4 KiB
             * table.  Clearing NX on the huge entry would make the whole
             * page (stage-1, IVT, low data) executable. */
            uint64_t *pt = page_alloc();
            if (!pt) return false;
            uint64_t flags = (pd[i2] & 0xFFF) | (pd[i2] & PTE_NX);
            for (int j = 0; j < 512; j++)
                pt[j] = (base + (uint64_t)j * PAGE_SIZE) | flags;
            pd[i2] = (uint64_t)(uintptr_t)pt | PTE_PRESENT | PTE_WRITE;
            paging_flush();
        }
        if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_HUGE)) return false;
        uint64_t *pt = (uint64_t *)(uintptr_t)(pd[i2] & PTE_ADDR_MASK);
        for (uint64_t page = base; page < base + 0x200000ULL; page += PAGE_SIZE) {
            size_t j = (page >> 12) & 0x1FF;
            if (page >= virt && page < virt + bytes) {
                pt[j] &= ~PTE_NX;
                invlpg(page);
            }
        }
    }
    paging_flush();
    return true;
}

bool paging_protect_kernel(void) {
    uint64_t *pml4 = pml4_current();
    if (!pml4) return false;
    if (!(pml4[0] & PTE_PRESENT)) return false;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4[0] & PTE_ADDR_MASK);
    if (!(pdpt[0] & PTE_PRESENT) || (pdpt[0] & PTE_HUGE)) return false;
    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt[0] & PTE_ADDR_MASK);

    uint64_t kstart = ALIGN_DOWN((uint64_t)(uintptr_t)_kernel_text_start, 0x200000ULL);
    uint64_t kend = ALIGN_UP((uint64_t)(uintptr_t)_kernel64_end, 0x200000ULL);

    /* 4 KiB pages across the whole image: text, rodata and data share the
     * first 2 MiB page, so only a finer split can give them different
     * permissions.  Each table is built and filled while the 2 MiB entry it
     * replaces is still installed: a CPU that walks the old entry sees valid
     * memory, and by the time the new table is reachable it is complete.
     * Installing a zeroed table first could be walked after a TLB eviction
     * and triple-fault the machine. */
    uint64_t bases[32];
    uint64_t *tables[32];
    size_t nt = 0;
    bool ok = true;

    for (uint64_t base = kstart; base < kend; base += 0x200000ULL) {
        size_t i2 = (base >> 21) & 0x1FF;
        if (!(pd[i2] & PTE_HUGE)) continue;   /* already split or absent */
        if (nt >= 32) { ok = false; continue; }   /* cannot happen: 2 MiB window */
        uint64_t *pt = page_alloc();
        if (!pt) {
            /* Out of frames: leave the 2 MiB mapping alone rather than
             * removing access to the running kernel, and report it. */
            ok = false;
            continue;
        }
        for (int i = 0; i < 512; i++) {
            uint64_t pa = base + (uint64_t)i * PAGE_SIZE;
            if (pa >= (uint64_t)(uintptr_t)_kernel64_end) break;
            uint64_t f = 0;
            kernel_page_flags(pa, &f);
            pt[i] = f | (pa & PTE_ADDR_MASK);
        }
        bases[nt] = base;
        tables[nt] = pt;
        nt++;
    }
    for (size_t t = 0; t < nt; t++) {
        size_t i2 = (bases[t] >> 21) & 0x1FF;
        pd[i2] = (uint64_t)(uintptr_t)tables[t] | PTE_PRESENT | PTE_WRITE;
        /* Drop every stale 2 MiB translation for this page now: until the
         * flush an old TLB entry would still bypass the new permissions. */
        for (int i = 0; i < 512; i++)
            invlpg(bases[t] + (uint64_t)i * PAGE_SIZE);
    }

    /* Everything else the bootstrap identity map still covers is data: the
     * stage-1 image and the VGA hole are never executed once long mode runs. */
    for (size_t i2 = 0; i2 < 32; i2++) {
        uint64_t base = (uint64_t)i2 * 0x200000ULL;
        if (base >= kstart && base < kend) continue;
        if (!(pd[i2] & PTE_PRESENT)) continue;
        pd[i2] |= PTE_NX;
    }
    paging_flush();
    return ok;
}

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
