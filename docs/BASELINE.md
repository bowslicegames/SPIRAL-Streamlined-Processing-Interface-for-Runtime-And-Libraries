# The Spiral hardware baseline

Spiral is not written against QEMU. `make test` and `make run` now use
**spiral-vm**, the repository's own KVM loader/VMM (`tools/spiral-vm.c`); QEMU
is only the machine for the ISO/UEFI boot test, the e1000 NIC, AHCI/NVMe
persistence and the graphical window. The kernel asks the boot loader, the
CPU, ACPI and PCI what the machine is and reports what it cannot find instead
of inventing it.

This page defines **the baseline**: the smallest machine on which Spiral is
expected to boot to a usable shell, and the measured numbers that make the
"better than Windows" claim testable rather than a slogan. `docs/IMPROVEMENTS.md`
is the roadmap built on top of it.

## Better than Windows, defined

"Better" here means a smaller, faster, more predictable machine, not a feature
count. Windows 11's published minimums are compared with the baseline the kernel
measures:

| Requirement | Windows 11 minimum | Spiral baseline | Spiral measured (spiral-vm, KVM, 256 MiB) |
|---|---|---|---|
| CPU | 1 GHz, 2 cores, UEFI, TPM 2.0 | any x86_64 with long mode + NX | x86_64 processor, 1 vCPU, nx |
| RAM | 4 GiB | **128 MiB required** | 255 MiB usable, 150-200 ms boot |
| Storage | 64 GiB | **16 MiB recommended** (a disk is optional) | 16 MiB IDE disk; QEMU AHCI/NVMe tested separately |
| Firmware | UEFI + Secure Boot | Multiboot 1 or 2; BIOS and UEFI/OVMF boot-tested | multiboot2; QEMU BIOS + UEFI/OVMF for the ISO |
| Boot time to shell | tens of seconds on typical hardware | **<= 3000 ms** | 150-200 ms |
| Image / runtime footprint | ~20+ GiB installed | 24 MiB heap + 8 MiB frames, no libc | 24290 KiB heap, 2048 frames |
| Telemetry / account | telemetry and a Microsoft account | none: no network account is required | `nic none`, fully offline boot |
| Kernel write protection | yes | **CR0.WP=1, kernel text R-X + data NX** | PASS after the baseline caught WP=0 and the RWX kernel segment |
| Supervisor access guard | SMEP + SMAP | **CR4.SMEP when offered** | SMEP on; SMAP stays off until every user copy has STAC/CLAC |
| Power management | ACPI | ACPI S5 poweroff, reset | ACPI present, S5 works |

The comparison is deliberately conservative: the baseline requires less RAM
than a browser tab, boots in the time a monitor takes to show a picture, and
does not require TPM, Secure Boot, an account or a network. It does **not**
claim that Spiral supports every device Windows supports; unsupported hardware
is reported as such by `platform` and `baseline`.

## Targets

`baseline` in conch measures every row on the running machine, so the same
command answers the question on physical hardware, under UEFI or under another
hypervisor.

| id | target | level | measured from |
|---|---|---|---|
| `firmware` | Multiboot 1 or 2 handoff | required | boot loader tags |
| `long-mode` | 64-bit long mode, 4-level paging | required | the kernel itself |
| `nx` | no-execute pages | required | `EFER.NXE` |
| `wp` | write-protected kernel pages | required | `CR0.WP` |
| `memory` | >= 128 MiB usable RAM | required | boot memory map |
| `boot-time` | <= 3000 ms to the shell | required | PIT tick count at shell ready |
| `acpi` | ACPI tables, S5 poweroff | required | RSDP/FADT walk |
| `pci` | PCI configuration space | required | legacy ports or ECAM |
| `disk` | >= 16 MiB IDE, AHCI or NVMe | recommended | probed block device |
| `framebuffer` | linear framebuffer | recommended | Multiboot tag or Bochs VBE |
| `network` | Intel 82540EM (e1000) or RTL8139 | recommended | PCI probe |
| `smep-smap` | SMEP and SMAP when offered | recommended | CPUID |

Required targets must pass for `baseline` to exit 0; skipped recommended
targets are printed as `OPT`, never as failures. A diskless or headless machine
therefore boots, and says `/home is volatile` instead of refusing to start.

## Why this is not QEMU-specific

* **Boot.** `boot32.S` has both Multiboot 1 and Multiboot 2 headers; the kernel
  parses either tag list. QEMU `-kernel` and GRUB (BIOS and UEFI/OVMF, both
  boot-tested by `make test-iso`) are loaders. A normal image contains no `fw_cfg` code;
  only an explicit `APPS_TAR` build probes that optional device.
* **Firmware.** ACPI tables come from the RSDP the loader supplies; PCI comes
  from legacy config ports or ECAM, whichever ACPI advertises. The ACPI FADT
  offsets, `_S5_` scan and reset register are the real chipset interfaces.
* **Storage.** IDE/ATA, AHCI and NVMe are standard controllers, each probed by
  PCI class and driven by polling, so no interrupt controller or QEMU device
  model is assumed.
* **Display.** The desktop uses the framebuffer the boot loader supplies, or
  Bochs VBE through the DISPI ports on a legacy VGA machine. A text console is
  the documented fallback.
* **Network.** e1000 (Intel 82540EM) and RTL8139 (Realtek) are two real
  adapter families with separate transmit/receive paths behind one
  `net_link_send`; the stack is polled, so it does not depend on QEMU's
  interrupt routing. Either can be absent: the kernel reports no adapter
  instead of assuming one.
* **Tests.** The test-exit port (0xf4) is compiled only into self-test
  builds; spiral-vm and QEMU's `isa-debug-exit` both implement it. `fw_cfg` is
  compiled only into an explicit `APPS_TAR` build, so a normal image never
  programs its ports. `spiral-vm` is the default harness; `scripts/qemu.sh` is
  used only where QEMU still has the device (e1000, AHCI/NVMe, ISO/UEFI, GUI).

## Reproducing the numbers

```sh
make vmm && make run      # boot on spiral-vm, type `baseline`/`platform`
make test                 # 80/80 on spiral-vm, includes the baseline checks
make test-storage         # two boots on a fresh AHCI disk (QEMU), persistence
make test-net             # full network suite on e1000 (QEMU)
make test-net-rtl         # the same suite on RTL8139 (QEMU)
```

The base test machine is spiral-vm, this repository's own KVM loader, with
256 MiB, one vCPU and no NIC: it boots in 150-200 ms, passes 80/80 and
supports IDE, the 8042 keyboard/mouse, an xHCI controller with USB HID
keyboard/mouse, Bochs VBE and the ivshmem radio. QEMU
8.2.2 remains the second machine for the e1000/RTL8139 network tests, the
AHCI/NVMe persistence tests, the ISO/UEFI legs (i440fx for BIOS, q35 for UEFI)
and the graphical window. Real-hardware boot
is not tested in CI, so the baseline reports it as measured on the machine that
booted and never claims a physical machine was validated.

## Deliberate limits

* No SMP scheduler yet: the kernel runs on the bootstrap CPU. The MADT
  processor list is parsed and the boot line reports how many enabled CPUs
  the firmware offers and this CPU's APIC id, but APs are not started and no
  baseline target requires more than one.
* No installer: the image is live, `/home` persists only when a disk is present.
* Storage probes the first IDE, AHCI and NVMe controller of each family; a
  boot disk behind a second controller is not selected yet. `block_primary()`
  then picks the first non-removable disk.
* UEFI: the hybrid ISO is boot-tested in QEMU with OVMF (`make test-iso`), but
  physical UEFI firmware and Secure Boot are not tested.
* USB is xHCI 1.0 boot-protocol HID on root ports only: hubs, root-port
  hotplug, USB storage, isochronous audio/video and USB boot are not
  implemented. The driver is tested against spiral-vm's xHCI model, not
  physical hardware.
* SMEP is enabled when CPUID offers it (and the self-test checks the real
  CR4 bit); SMAP is still not enabled, because every kernel copy to or from a
  user buffer would need STAC/CLAC around it. The `smep-smap` baseline target
  reports the capability and the CR4 state.
