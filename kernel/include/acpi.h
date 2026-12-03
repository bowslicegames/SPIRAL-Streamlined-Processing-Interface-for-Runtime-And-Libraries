/* Spiral - ACPI discovery (RSDP, FADT, MADT, MCFG, HPET)
 *
 * ACPI is how the machine tells the OS about its firmware: the power and
 * reset registers, the interrupt controller, the PCIe configuration window
 * and the high-precision timer.  The kernel does not need an ACPI interpreter
 * for any of that; it validates each table's checksum, reads the few fields
 * it uses and reports anything missing honestly.
 *
 * The kernel is a generic x86_64 system image: ACPI tables may be anywhere
 * in physical memory, so they are reached through the paging window, never
 * through an identity-map assumption.
 */
#ifndef SPIRAL_ACPI_H
#define SPIRAL_ACPI_H

#include "kernel.h"
#include "fs.h"

typedef struct {
    bool      present;
    uint8_t   revision;
    bool      xsdt;
    char      oem_id[7];
    bool      fadt;
    bool      reset;
    bool      reset_is_io;
    uint16_t  reset_port;
    uint8_t   reset_value;
    uint16_t  pm1a_cnt, pm1b_cnt;
    uint8_t   pm1_cnt_len;
    uint8_t   s5_type;
    bool      s5_known;
    bool      madt;
    int       cpus;              /* enabled processor entries in the MADT */
    uint8_t   cpu_apic_id[16];
    uint32_t  lapic_base;
    int       ioapics;
    uint32_t  ioapic_addr[4];
    uint32_t  ioapic_gsi[4];
    bool      ecam;
    uint64_t  ecam_base;
    uint8_t   ecam_start_bus, ecam_end_bus;
    bool      hpet;
    uint64_t  hpet_base;
    uint32_t  tables;            /* signature-validated tables found */
} acpi_info_t;

void acpi_init(void);
const acpi_info_t *acpi_info(void);
void acpi_summary(stream_t *out);
void acpi_poweroff(void);
/* Issues an ACPI reset and returns only if the machine did not reset, so the
 * caller can continue with the chipset/8042 fallbacks. */
bool acpi_reboot(void);

#endif /* SPIRAL_ACPI_H */
