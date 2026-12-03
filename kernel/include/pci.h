/* Spiral - PCI bus enumeration
 *
 * The kernel enumerates PCI through the firmware's configuration space: the
 * legacy 0xCF8/0xCFC pair when no MCFG is present, and the ACPI MCFG memory
 * window when it is.  Devices are discovered by class, never by a fixed slot
 * or I/O port, so an IDE controller in native mode, an AHCI controller, an
 * NVMe drive or a NIC can sit anywhere on any bus.
 */
#ifndef SPIRAL_PCI_H
#define SPIRAL_PCI_H

#include "kernel.h"
#include "fs.h"

#define PCI_MAX_DEVICES 96

typedef struct {
    bool     used;
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint8_t  revision;
    uint8_t  class_code, subclass, prog_if;
    uint8_t  header_type;
    uint8_t  irq;
    uint32_t bar_raw[6];
    bool     bar_io[6];
    uint64_t bar_phys[6];
    uint64_t bar_size[6];
} pci_dev_t;

void  pci_init(void);
int   pci_count(void);
const pci_dev_t *pci_at(int index);
const pci_dev_t *pci_find_class(uint8_t cls, uint8_t sub, uint8_t prog_if, int nth);
const pci_dev_t *pci_find_id(uint16_t vendor, uint16_t device, int nth);

uint32_t pci_cfg_read32(const pci_dev_t *d, uint16_t off);
uint16_t pci_cfg_read16(const pci_dev_t *d, uint16_t off);
uint8_t  pci_cfg_read8(const pci_dev_t *d, uint16_t off);
void     pci_cfg_write32(const pci_dev_t *d, uint16_t off, uint32_t v);
void     pci_cfg_write16(const pci_dev_t *d, uint16_t off, uint16_t v);

void pci_enable(const pci_dev_t *d, bool io, bool mem, bool bus_master);
void pci_summary(stream_t *out);

#endif /* SPIRAL_PCI_H */
