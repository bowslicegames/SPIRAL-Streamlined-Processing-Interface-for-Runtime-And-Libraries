# Physical-hardware validation procedure

**Status: no physical machine has been tested.**  This environment provides
only virtual machines (spiral-vm/KVM, QEMU), so every compatibility claim in
this repository is a virtual-machine result unless a section below says
otherwise.  This page is the procedure and record format for a real machine;
it is not evidence that one has run.

## What is expected to work

The baseline is documented in [BASELINE.md](BASELINE.md): x86-64 with long
mode, NX and 128 MiB RAM, Multiboot 1/2 (BIOS) or GRUB x86_64-efi (UEFI), ACPI,
PCI, an IDE/AHCI/NVMe disk, a PS/2 or xHCI boot-protocol keyboard, a linear
framebuffer (GOP or Bochs VBE), and an e1000 or RTL8139 Ethernet controller.
Anything outside that is reported by `platform`/`baseline`, not pretended.

## Preparing a boot medium

```sh
make iso                         # build/spiral.iso (BIOS + UEFI El Torito)
sha256sum build/spiral.iso       # record this in the test record
sudo dd if=build/spiral.iso of=/dev/sdX bs=4M conv=fsync status=progress
```

Do not overwrite a disk you need.  A USB stick written this way boots on BIOS
and on UEFI firmware; Secure Boot must be disabled unless the firmware trusts
the unsigned GRUB image (Spiral does not ship a signed shim).

## Record fields (fill one per machine)

| Field | Value |
|---|---|
| Machine model / board | |
| Firmware vendor, version, date | |
| Firmware mode (BIOS / UEFI), Secure Boot state | |
| CPU model, physical/logical cores, microcode | |
| RAM installed / usable as reported by `platform` | |
| Storage controller and model (IDE/AHCI/NVMe) | |
| Disk size and whether it was written | |
| Network controller (e1000/RTL8139/other/none) | |
| Graphics adapter and connection | |
| Display resolution / colour depth as detected | |
| Keyboard and mouse (PS/2, USB, hub, wireless dongle) | |
| Audio device (informational; unsupported) | |
| Wi-Fi device (informational; unsupported) | |
| `build/spiral.iso` SHA-256 | |
| Boot time to shell (`baseline_boot_ms`) | |
| Test date and tester | |

Attach the complete serial console log (see below); a screenshot alone is not
a record.

## Capturing evidence

Connect a null-modem/USB-serial adapter to the machine's COM1 and capture with:

```sh
picocom -b 115200 /dev/ttyUSB0 | tee spiral-hardware-$(date +%F).log
```

On the guest shell:

```text
platform                       # firmware, loader, RAM, ACPI, PCI count
baseline                       # required/recommended targets, PASS/OPT/FAIL
cpuinfo                        # brand, features, APIC id
netstat                        # link, MAC, addresses (if a NIC exists)
store                          # disk, generation, file count
usb                            # xHCI and HID devices
desktop status                 # framebuffer, windows
```

`baseline` must exit 0 (all required targets PASS).  A recommended target that
reports `OPT` is not a failure, but record it.

## Test matrix

1. **Boot.**  BIOS mode and UEFI mode (if the firmware offers both).  Cold boot
   twice; record the boot time and whether the shell is usable.
2. **Input.**  Type at the shell; move the pointer; click and drag a window,
   resize from every edge and corner; check minimise/restore and the taskbar.
   On a USB-only machine, confirm the keyboard works before and after a hub.
3. **Storage.**  Attach an AHCI/NVMe disk with no data you need; run `store`
   after writing a file, reboot, and verify `/home` persists.  Note that this
   is a whole-disk snapshot, not a partition install; there is no installer.
4. **Network.**  With e1000/RTL8139: `dhcp`, `ping <gateway>`, `nslookup`,
   `http get` an HTTPS page, then `test-net`-equivalent manual checks.  Record
   whether the NIC is real hardware or a emulated device.
5. **Graphics.**  Check the detected resolution, a full-screen repaint, window
   drag/resize, and the text-console fallback if no framebuffer exists.
6. **USB.**  Keyboard, mouse, hub.  USB mass storage and EHCI-only machines
   are expected to fail; record the `usb` output.
7. **Power.**  `halt` (ACPI S5) and `reboot`.
8. **Negative.**  Boot with an unsupported NIC/GPU/audio device and confirm
   `platform` reports it instead of claiming support.

## Known unsupported hardware

- Real Wi-Fi (no WPA2/WPA3, no hardware driver; the 802.11 code is a test
  transport).
- Audio (no HDA/USB audio subsystem).
- USB mass storage, EHCI, hubs and hotplug beyond xHCI root-port HID.
- GPUs other than the firmware framebuffer (no Intel/AMD/NVIDIA acceleration).
- ARM, 32-bit-only, and Secure-Boot-signed boot.
- Partitions/installer: the image is live and uses a whole-disk snapshot for
  `/home`; it will not install alongside another OS.

## Reporting

Open an issue with the record table, the serial log, the exact ISO checksum and
the failing command output.  Do not report "works" from a QEMU run as physical
hardware validation.
