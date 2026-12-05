/* Spiral - page-table helpers shared by the device drivers
 *
 * The bootstrap loader maps low memory and the kernel image; everything else
 * (ACPI tables, PCI ECAM, MMIO BARs, the framebuffer) is mapped on demand in
 * one reserved higher-half window with 2 MiB pages.  A driver never touches
 * the identity map directly, so a device above 1 GiB is reachable without
 * changing the kernel's own mappings.
 */
#ifndef SPIRAL_PAGING_H
#define SPIRAL_PAGING_H

#include "kernel.h"

#define PTE_PRESENT   (1ULL << 0)
#define PTE_WRITE     (1ULL << 1)
#define PTE_USER      (1ULL << 2)
#define PTE_PWT       (1ULL << 3)
#define PTE_PCD       (1ULL << 4)
#define PTE_ACCESSED  (1ULL << 5)
#define PTE_DIRTY     (1ULL << 6)
#define PTE_HUGE      (1ULL << 7)
#define PTE_GLOBAL    (1ULL << 8)
#define PTE_NX        (1ULL << 63)
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* Highest virtual slot used for ACPI/PCI/MMIO mappings.  The window is
 * 512 MiB: a full 256-bus PCI ECAM is 256 MiB and ACPI tables share the same
 * window.  proc.c copies this PML4 entry into user address spaces so the
 * kernel can still reach the devices while a process runs. */
#define PAGING_WINDOW_BASE 0xFFFFA00000000000ULL
#define PAGING_WINDOW_SIZE (512ULL * 1024ULL * 1024ULL)

void  paging_init(void);
/* Split the kernel's 2 MiB identity pages and apply the linker's permission
 * classes: text R-X, rodata R+NX, data/bss R+NX.  Called once during boot. */
bool  paging_protect_kernel(void);
/* Flags of the page-table entry that maps va, or 0 when va is unmapped. */
uint64_t paging_query(uint64_t va);
/* Map [phys, phys+bytes) in the window and return a virtual pointer to phys.
 * The range is rounded to 2 MiB pages; repeated mappings of the same range
 * return the same pointer.  MMIO is mapped uncached and non-executable. */
void *paging_map(uint64_t phys, size_t bytes);
void *paging_map_rw(uint64_t phys, size_t bytes);
void  paging_flush(void);
bool  paging_allow_exec(uint64_t virt, size_t bytes);
uint64_t paging_window_used(void);

#endif /* SPIRAL_PAGING_H */
