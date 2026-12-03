/* Spiral - the machine the kernel found, independent of the hypervisor
 *
 * QEMU is one way to run this image, not the assumption behind it.  The
 * platform layer discovers CPU features with CPUID, firmware interfaces with
 * ACPI, devices with PCI and the boot loader from the Multiboot headers.
 * Everything it cannot find is reported as absent rather than faked.
 */
#ifndef SPIRAL_PLATFORM_H
#define SPIRAL_PLATFORM_H

#include "kernel.h"
#include "fs.h"

typedef struct {
    bool      boot_valid;
    bool      boot_multiboot2;
    const char *loader;
    const char *firmware;        /* "multiboot1", "multiboot2" or "none" */

    char      cpu_vendor[13];
    char      cpu_brand[64];
    uint32_t  family, model, stepping;
    uint32_t  logical_cpus;
    bool      has_msr, has_apic, has_xsave, has_nx, has_smep, has_smap;
    bool      has_htt;

    uint64_t  mem_bytes;
    uint64_t  tsc_hz;

    bool      acpi;
    uint8_t   acpi_revision;
    bool      ecam;
    uint64_t  ecam_base;
    int       ioapics;
    bool      hpet;
    uint64_t  hpet_base;

    int       pci_devices;
    bool      framebuffer;
    bool      storage;
} platform_info_t;

void platform_init(void);
const platform_info_t *platform_info(void);
void platform_summary(stream_t *out);
const char *platform_firmware(void);
bool platform_has_acpi(void);

void platform_reboot(void) __attribute__((noreturn));
void platform_poweroff(void) __attribute__((noreturn));
/* Test builds exit through the QEMU isa-debug-exit device; a normal build
 * never touches that port, so nothing here depends on QEMU. */
void platform_test_exit(int code) __attribute__((noreturn));

#endif /* SPIRAL_PLATFORM_H */
