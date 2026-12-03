# Spiral OS 1.0.next

This release makes Spiral independent of QEMU as a platform assumption. QEMU
is still the CI test machine, but the kernel now boots from any Multiboot 1 or
2 loader, discovers the machine through ACPI and PCI, and reports what is
missing instead of assuming a QEMU device.

This is the next 1.0.x snapshot, not 1.1.0: the WiFi item now has real 802.11
frame parsing/building and a PCI ivshmem frame transport, but it is still a
test radio with no hardware Wi-Fi driver; IPv6 has link-local/global SLAAC,
QEMU's user-network IPv6 router and a synthetic external-peer test, but no real
LAN/Internet upstream, DHCPv6 or TCP6. The release name is 1.0.next; this
is the numeric 1.0.4 snapshot (the next patch after 1.0.3).

## Hardware baseline

`baseline` in conch measures the machine that actually booted and prints the
targets from [docs/BASELINE.md](../docs/BASELINE.md):

```
[ ok ] baseline 8/8 required targets met (47 ms, 249 MiB RAM, multiboot2 firmware)
```

Eight required targets (boot handoff, long mode, NX, CR0.WP, 128 MiB RAM,
3000 ms boot, ACPI, PCI) and four optional ones (16 MiB disk, linear
framebuffer, network, SMEP/SMAP). The same command exits non-zero when a
required target is missing, so the baseline is a test, not a slogan. The
Windows 11 comparison and the exact measurement points are in
[docs/BASELINE.md](../docs/BASELINE.md).

## Firmware and devices

* Multiboot 1 and Multiboot 2 headers; `bootinfo.c` parses either tag list,
  including the memory map, command line, framebuffer and the inline RSDP
  copies in ACPI tags 14/15 (they are not address fields).
* ACPI: corrected FADT offsets, `_S5_` scan, S5 poweroff and reset; MCFG/ECAM
  and HPET discovery; MADT IOAPIC count.
* PCI: every function of every present slot, BAR sizing, legacy ports or ECAM.
* Network: two real NIC families, Intel e1000 (MMIO) and Realtek RTL8139
  (I/O BAR), behind one polled IPv4/IPv6 stack; ARP, DHCP, HTTP, the socket
  ABI and IPv6 RS/RA/SLAAC run on either.
* Storage: IDE/ATA (PIO, LBA48), AHCI/SATA (COMRESET, PRDT DMA, IDENTIFY) and
  NVMe (admin and I/O queue pairs, phase-bit completion, PRP1, 4K namespaces)
  behind one block interface. The store persists `/home` on any of them.
* `scripts/mkiso.sh` builds one ISO with real BIOS and UEFI El Torito entries:
  a BIOS core and a standalone x86_64-efi GRUB in a FAT boot image.
  `make test-iso` boots it under BIOS and UEFI/OVMF; the Release ISO workflow
  runs the same two boot tests from CD-ROM.

## Security fixes the baseline found

Turning on the baseline's CR0.WP target exposed three real loader faults,
which are fixed rather than suppressed:

* ELF text segments were written after being mapped read-only; the loader now
  fills writable+NX and then applies the final protections.
* fork copied pages into read-only text; each private copy is filled writable
  then protected.
* Windows PE imports were bound into a protected section; the IAT page is made
  writable (and non-executable) for the fixup, as a loader must.

## Verification

* `make test`: `SELFTEST: PASS 57/57` (the baseline adds one check).
* `make test-nic`: the same selftest with `-nic user,model=e1000`; loopback and
  the local IPv6 link-local echo path both pass (`PASS 57/57`).
* `make test-wifi`: the self-test with QEMU `ivshmem-plain` and
  `tools/wifi-peer.py`; the PCI driver scans, authenticates, associates and
  round-trips a real 802.11 data frame (`PASS 57/57`).
* `make test-storage`: two boots on a fresh AHCI disk, deep-path write and
  deletion survival across reboots.
* `make test-net` (e1000) and `make test-net-rtl` (RTL8139): DHCP, IPv4 ping,
  QEMU user-network IPv6 RS/RA/SLAAC and link-local/global pings, outbound
  HTTP, the socket ABI and the inbound HTTP server in one boot, on each
  backend.
* `make test-iso`: one hybrid ISO booted under BIOS and UEFI/OVMF; both reach
  conch, report baseline 8/8 and power off after `halt`.
* `make test-fwcfg`: a host tar published through fw_cfg is unpacked and read
  in the guest.
* NVMe and AHCI read/write persistence were exercised by hand with QEMU 8.2.2
  using the same two-boot snapshot workflow as `make test-storage`; no
  hardware test claims more than that.

## Limits, stated

* Real-hardware boot, physical UEFI/Secure Boot and USB boot are **not**
  tested. BIOS and UEFI/OVMF boot from CD-ROM are tested in QEMU; the baseline
  reports what the machine that booted provides.
* IPv6 is a link-local/global-SLAAC foundation: `make test-net` sends RS and
  gets a real RA/global address from QEMU's user-network IPv6 router; the
  self-test also drives ND, echo and UDP6 against a synthetic external L2
  peer. A real LAN/Internet upstream, DHCPv6 and TCP6 are not implemented or
  tested.
* WiFi has real 802.11 frames and a PCI ivshmem test radio, but no hardware
  Wi-Fi driver, no WPA2 handshake and no IP-over-WiFi data path; the host peer
  in `make test-wifi` is a test transport, not an access point.
* No installer: `/home` persists when a disk is attached, otherwise it is
  volatile and `store` says so.
* No SMP, USB, GPU, Wi-Fi radio, audio or TPM support yet; these are the next
  sections in [docs/IMPROVEMENTS.md](../docs/IMPROVEMENTS.md).
* The kernel image is still linked with one RWX load segment; `paging`/`linker`
  splitting is future work.
