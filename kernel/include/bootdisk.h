/* Spiral - on-disk boot layout
 *
 * The live ISO uses GRUB.  An installed disk must boot without it, so the
 * installer writes its own three-stage chain into a small raw partition:
 *
 *   LBA 0                     stage 1 (the MBR boot sector)
 *   boot partition + 0        this header
 *   boot partition + 1..16    stage 2 (the boot menu, 8 KiB)
 *   boot partition + 17       the previous MBR, kept for dual boot
 *   boot partition + 32       stage 3 (the 32-bit long-mode shim)
 *   boot partition + 48       the 64-bit kernel image
 *
 * Stage 1 only knows how to read stage 2.  Stage 2 validates this header,
 * offers the menu, copies every segment to its load address and enters
 * protected mode.  The shim builds the bootstrap page tables and enters long
 * mode at the kernel's link address, so no part of the chain needs a
 * filesystem driver, a firmware-provided loader or a GRUB installation.
 *
 * Every field is little-endian and every offset below is mirrored by
 * `kernel/bootmenu.S` (H_* constants); change both together.
 *
 * Stage 2 reads flags to decide whether to offer the previous bootloader, and
 * orig_mbr_lba to replay it; everything else it uses comes from `seg[]` and
 * the two LBAs it is handed through low memory.  `boot_lba`, `stage2_lba`,
 * `stage2_sectors`, `other_lba`, `seg[].bytes` and `title` are written by the
 * installer and read by it (and by tools) when verifying an install, not by
 * the loader: they describe the layout rather than drive it.
 */
#ifndef SPIRAL_BOOTDISK_H
#define SPIRAL_BOOTDISK_H

#include "kernel.h"

#define SPIRAL_BOOT_MAGIC    "SPBOOT01"
#define SPIRAL_BOOT_VERSION  2u

#define SPIRAL_BOOT_STAGE2_SECTORS  16u    /* 8 KiB */
#define SPIRAL_BOOT_SAVED_MBR_LBA   17u
#define SPIRAL_BOOT_SHIM_LBA         32u
#define SPIRAL_BOOT_SHIM_SECTORS    16u    /* 8 KiB */
#define SPIRAL_BOOT_KERNEL_LBA      48u
#define SPIRAL_BOOT_SEGMENTS        2u

/* A 512-byte sector immediately after the boot code holds the MBR patch
 * field.  Stage 1 reads the partition start from here. */
#define SPIRAL_MBR_PATCH_OFFSET     430u
#define SPIRAL_MBR_MAGIC_OFFSET     434u
#define SPIRAL_MBR_MAGIC            "SPBT"

typedef struct {
    uint32_t lba;          /* first sector on the disk */
    uint32_t sectors;      /* 512-byte sectors to read */
    uint32_t load;         /* physical load address */
    uint32_t bytes;        /* sector-serialised length (all of `sectors`) */
    uint32_t sum;          /* sum of the little-endian dwords of those bytes */
} spiral_boot_seg_t;

typedef struct {
    char     magic[8];     /* "SPBOOT01" */
    uint32_t version;      /* SPIRAL_BOOT_VERSION */
    uint32_t flags;        /* SPIRAL_BOOT_FLAG_* */
    uint32_t boot_lba;     /* boot partition start */
    uint32_t stage2_lba;   /* absolute LBA of stage 2 */
    uint32_t stage2_sectors;
    uint32_t orig_mbr_lba; /* saved previous MBR, 0 when there is none */
    uint32_t other_lba;    /* foreign partition start, 0 when there is none */
    uint32_t menu_ticks;   /* 18.2 Hz ticks before the default entry boots */
    uint32_t segments;     /* 1..SPIRAL_BOOT_SEGMENTS */
    spiral_boot_seg_t seg[SPIRAL_BOOT_SEGMENTS];
    char     title[32];    /* menu title, NUL-terminated */
    uint32_t reserved[8];
    uint32_t crc;          /* CRC-32 of every byte before this field */
} __attribute__((packed)) spiral_boot_hdr_t;

#define SPIRAL_BOOT_FLAG_PREVIOUS 1u   /* "previous bootloader" entry exists */

typedef char spiral_boot_hdr_size_check[(sizeof(spiral_boot_hdr_t) == 152) ? 1 : -1];

#endif /* SPIRAL_BOOTDISK_H */
