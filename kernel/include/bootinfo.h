/* Spiral - firmware/boot-loader information
 *
 * The kernel accepts both Multiboot 1 and Multiboot 2, so it can be started
 * by QEMU (-kernel), GRUB (BIOS or UEFI), and any other compliant loader.
 * Nothing in the kernel requires a specific loader: a missing tag is reported
 * as "not supplied" and the subsystem that wanted it says so at boot.
 */
#ifndef SPIRAL_BOOTINFO_H
#define SPIRAL_BOOTINFO_H

#include "kernel.h"

#define MB1_BOOT_MAGIC 0x2BADB002u
#define MB2_BOOT_MAGIC 0x36D76289u

typedef struct {
    bool      valid;             /* a magic the kernel understands */
    bool      multiboot2;
    uint32_t  magic;
    uint32_t  addr;
    const char *loader;          /* loader name, or "unknown loader" */
    const char *cmdline;
    bool      mem_lower_valid, mem_upper_valid;
    uint64_t  mem_lower_kb, mem_upper_kb;
    uint64_t  mem_total_bytes;   /* usable RAM from the memory map */
    bool      mmap_present;
    bool      fb_present;
    uint64_t  fb_addr;
    uint32_t  fb_pitch, fb_width, fb_height;
    uint8_t   fb_bpp;
    uint8_t   fb_type;
    bool      acpi_rsdp_valid;   /* Multiboot 2 supplied an RSDP tag */
    uint8_t   acpi_rsdp[36];     /* inline RSDP copy from tag 14/15 */
    uint8_t   acpi_rsdp_len;     /* 20 (RSDP 1.0) or 36 (ACPI 2.0+) */
} bootinfo_t;

void  bootinfo_init(uint32_t magic, uint32_t addr);
const bootinfo_t *bootinfo(void);
const char *bootinfo_name(void);
bool  bootinfo_multiboot2(void);

#endif /* SPIRAL_BOOTINFO_H */
