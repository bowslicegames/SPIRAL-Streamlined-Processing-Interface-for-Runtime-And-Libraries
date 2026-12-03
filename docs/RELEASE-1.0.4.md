# Spiral OS 1.0.4

This release makes Spiral independent of QEMU as a platform assumption **and**
as the default test machine. The repository now ships `spiral-vm`, a
first-party KVM loader/VMM (`tools/spiral-vm.c`), and `make run`/`make test`
use it; QEMU remains only for the device models spiral-vm does not implement
yet (e1000/RTL8139, AHCI/NVMe, ISO/UEFI, GUI). The same release adds a real
xHCI 1.0 host-controller driver and USB HID boot keyboard/mouse input, with
a matching xHCI device model in spiral-vm so the default test machine
exercises the hardware path end to end. The kernel boots from any
Multiboot 1 or 2 loader, discovers the machine through ACPI and PCI, and
reports what is missing instead of assuming a QEMU device.

This is the 1.0.4 release, the next patch after 1.0.3, not 1.1.0: the WiFi item
now has real 802.11
frame parsing/building and a PCI ivshmem frame transport, but it is still a
test radio with no hardware Wi-Fi driver; IPv6 has link-local/global SLAAC,
QEMU's user-network IPv6 router and a synthetic external-peer test, but no real
LAN/Internet upstream, DHCPv6 or TCP6. `make test` also probes the host KVM by
booting a stub guest and falls back to QEMU when the host cannot enter a
guest at all, which is what a nested Intel VMX runner does.

## Hardware baseline

`baseline` in conch measures the machine that actually booted and prints the
targets from [docs/BASELINE.md](../docs/BASELINE.md):

```
[ ok ] baseline 8/8 required targets met (127 ms, 255 MiB RAM, multiboot2 firmware)
```

Eight required targets (boot handoff, long mode, NX, CR0.WP, 128 MiB RAM,
3000 ms boot, ACPI, PCI) and four optional ones (16 MiB disk, linear
framebuffer, network, SMEP/SMAP). USB HID input is not a baseline target: the
controller is optional hardware and the boot line reports whether it exists.
The same command exits non-zero when a required target is missing, so the
baseline is a test, not a slogan. The Windows 11 comparison and the exact
measurement points are in [docs/BASELINE.md](../docs/BASELINE.md).

## USB HID input

Modern PCs no longer expose a working 8042 for the keyboard and mouse: HID
devices sit behind an xHCI controller. `kernel/xhci.c` implements the xHCI 1.0
sequence a machine needs: PCI discovery of the class `0x0C/0x03/0x30`
controller, BAR mapping, controller reset, the command/event rings with an
ERST and interrupter 0, Enable Slot, Address Device, GET_DESCRIPTOR,
SET_CONFIGURATION, the HID SET_PROTOCOL/SET_IDLE requests and Configure
Endpoint. It reads boot-protocol keyboard and mouse reports from interrupt-IN
endpoints with one normal TRB per report and re-arms the endpoint after each
completion, so no MSI/IOAPIC interrupt route is required. Both 32-byte and
64-byte device contexts are supported.

`tools/spiral-vm.c` now models an xHCI controller with a full-speed port
(a 64-byte EP0 keyboard) and a port that advertises SuperSpeed speed ID 4
with a 512-byte EP0 mouse, so `make test` exercises both packet paths and
the EP0 re-address without QEMU. The model also has a USB Legacy Support
capability whose BIOS-owned semaphore the first boot has to take over. It
does not model USB3 link training or SSP, so it is not a SuperSpeed device
emulator. The keyboard honours Caps Lock/Num Lock and repeats a held key
from the timer, because boot reports only report changes.
The model rejects EP0 sizes that are not USB-legal, endpoint contexts with
an interval outside the Table 6-12 range or no TX info, a Run/Stop without
the required scratchpad array, and control requests outside
SET_CONFIGURATION/SET_INTERFACE/SET_PROTOCOL/SET_IDLE, so the 61/61 run
checks the fields a real controller checks. The kernel allocates the
scratchpads and writes the array to DCBAA[0] before Run/Stop. `--usb-keys`
scripts the reports.
The model is a test device, not a hardware validation: USB input has not yet
been run on physical hardware.

## Firmware and devices

* `tools/spiral-vm.c`: a KVM VMM that loads the Multiboot ELF, builds the
  Multiboot 2 tags, synthesizes the ACPI tables (FADT, DSDT, MADT, MCFG),
  provides ECAM PCI configuration space, an 8042 keyboard/mouse, a
  Bochs VBE linear framebuffer, the ivshmem Wi-Fi test radio, a legacy IDE
  disk, serial COM1, the test-exit port and ACPI poweroff.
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
* The kernel's SYSRET STAR base is `0x13`, not `0x10`: AMD's SYSRET keeps the
  user SS at RPL 0 (`0x18`), and the old base produced a #GP in the first
  context switch under KVM. This was the one real bug KVM exposed; QEMU TCG had
  hidden it.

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

* `make test`: `SELFTEST: PASS 61/61` on spiral-vm in 5.6 s wall time
  (120 ms guest boot; the baseline adds one check). If `/dev/kvm` is not
  usable the test scripts fall back to QEMU, so CI without nested
  virtualization still runs.
* `make run-disk` on a populated 32 MiB IDE disk: `baseline 8/8`, boot
  387 ms after the ATA driver was changed from 256 per-word port exits per
  sector to one `rep insw`/`rep outsw` per sector.
* `make test-nic`: the same selftest with `-nic user,model=e1000` under QEMU;
  loopback and the local IPv6 link-local echo path both pass (`PASS 61/61`).
* `make test-wifi`: the self-test with spiral-vm `--ivshmem` and
  `tools/wifi-peer.py`; the PCI driver scans, authenticates, associates and
  round-trips a real 802.11 data frame (`PASS 61/61`).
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
  reports what the machine that booted provides. USB HID input is exercised
  against spiral-vm's xHCI model, not a physical controller.
* USB support is HID boot keyboards and mice on root ports. Hubs, USB storage,
  isochronous audio/video, and USB as a boot device are not implemented.
* IPv6 is a link-local/global-SLAAC foundation: `make test-net` sends RS and
  gets a real RA/global address from QEMU's user-network IPv6 router; the
  self-test also drives ND, echo and UDP6 against a synthetic external L2
  peer. A real LAN/Internet upstream, DHCPv6 and TCP6 are not implemented or
  tested.
* WiFi has real 802.11 frames and a PCI ivshmem test radio, but no hardware
  Wi-Fi driver, no WPA2 handshake and no IP-over-WiFi data path; the host peer
  in `make test-wifi` is a test transport, not an access point.
* No installer: `/home` persists when a disk is attached, otherwise it is
  volatile and `store` says so. spiral-vm supports the IDE disk; AHCI/NVMe
  persistence is still tested with QEMU.
* spiral-vm has no graphics window, no e1000/RTL8139 NIC, no AHCI/NVMe
  controller and no fw_cfg device yet: `make gui`, `make test-nic`,
  `make test-net`, `make test-storage` and `make test-fwcfg` still use QEMU,
  which is why those device models are stated as QEMU-tested only. It does
  have the xHCI controller used by the USB HID tests.
* No SMP, USB storage/hubs, GPU, Wi-Fi radio, audio or TPM support yet; these
  are the next sections in [docs/IMPROVEMENTS.md](../docs/IMPROVEMENTS.md).
* The kernel image is still linked with one RWX load segment; `paging`/`linker`
  splitting is future work.
