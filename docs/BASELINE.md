# The Spiral hardware baseline

Spiral is not written against QEMU. QEMU is the machine used by `make test`,
`make run` and the release ISO boot test; it is not the machine the kernel
assumes. The kernel asks the boot loader, the CPU, ACPI and PCI what the
machine is and reports what it cannot find instead of inventing it.

This page defines **the baseline**: the smallest machine on which Spiral is
expected to boot to a usable shell, and the measured numbers that make the
"better than Windows" claim testable rather than a slogan. `docs/IMPROVEMENTS.md`
is the roadmap built on top of it.

## Better than Windows, defined

"Better" here means a smaller, faster, more predictable machine, not a feature
count. Windows 11's published minimums are compared with the baseline the kernel
measures:

| Requirement | Windows 11 minimum | Spiral baseline | Spiral measured (QEMU test machine, i440fx/q35) |
|---|---|---|---|
| CPU | 1 GHz, 2 cores, UEFI, TPM 2.0 | any x86_64 with long mode + NX | QEMU Virtual CPU 2.5+, 1 vCPU, nx |
| RAM | 4 GiB | **128 MiB required** | 255 MiB usable, 47 ms boot |
| Storage | 64 GiB | **16 MiB recommended** (a disk is optional) | 32 MiB QEMU HARDDISK / NVMe |
| Firmware | UEFI + Secure Boot | Multiboot 1 or 2; BIOS and UEFI/OVMF boot-tested | multiboot2, BIOS + UEFI/OVMF |
| Boot time to shell | tens of seconds on typical hardware | **<= 3000 ms** | 45-48 ms |
| Image / runtime footprint | ~20+ GiB installed | ~16 MiB heap + frames, no libc | 3988 KiB heap, 2048 frames |
| Telemetry / account | telemetry and a Microsoft account | none: no network account is required | `nic none`, fully offline boot |
| Kernel write protection | yes | **CR0.WP=1, W^X user mappings** | PASS after the baseline caught WP=0 |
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
* **Tests.** `isa-debug-exit` is compiled only into self-test builds.
  `fw_cfg` is compiled only into an explicit `APPS_TAR` build, so a normal
  image never programs its ports. `scripts/qemu.sh` is only a test harness.

## Reproducing the numbers

```sh
make && make run          # boot the default i440fx machine, type `baseline`/`platform`
make test                 # 57/57, includes the baseline checks
make test-storage         # two boots, persistence across reboots
make test-net             # full network suite on e1000
make test-net-rtl         # the same suite on RTL8139
```

The test machine is QEMU 8.2.2 with 256 MiB and one vCPU; the plain boot uses
QEMU's default i440fx machine with no NIC, and only the UEFI ISO leg uses q35.
`make test-net` attaches the emulated e1000 and `make test-net-rtl` repeats the
same end-to-end checks on an emulated RTL8139. Real-hardware boot
is not tested in CI, so the baseline reports it as measured on the machine that
booted and never claims a physical machine was validated.

## Deliberate limits

* No SMP scheduler yet: the kernel runs on the bootstrap CPU; the baseline
  reports the logical CPU count but does not require more than one.
* No installer: the image is live, `/home` persists only when a disk is present.
* Storage probes the first IDE, AHCI and NVMe controller of each family; a
  boot disk behind a second controller is not selected yet. `block_primary()`
  then picks the first non-removable disk.
* UEFI: the hybrid ISO is boot-tested in QEMU with OVMF (`make test-iso`), but
  physical UEFI firmware and Secure Boot are not tested.
* SMEP/SMAP are reported as CPU capabilities when offered; enabling them is
  part of the security work in `docs/IMPROVEMENTS.md`.
