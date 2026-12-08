# Spiral OS arm64 bring-up

`arm64/` is an independent aarch64 kernel, not the x86_64 kernel recompiled.
The x86 kernel is built around port I/O, descriptor tables and the PC boot
chain, so the arm64 port starts with its own entry path and grows from a tested
platform base. It is a bring-up, not a second desktop: it reaches a serial shell
on QEMU's `virt` machine and stops at the platform boundary.

The image is `build-arm64/spiral-os-<version>-arm64.img`. The `ARM64 bring-up`
workflow builds and tests it on Ubuntu; on a successful push to main it
publishes the tested image as a separate `arm64-v<version>` pre-release. That
tag deliberately does not start with `v`, so the x86_64 `v*` release workflow
is not triggered. The asset is not attached to the v1.1.x releases, and no
placeholder arm64 asset is added to them.

## Verified scope

Verified locally on 2026-12-08 with GCC 13.3.1 (aarch64-none-elf) and QEMU
8.2.2. The workflow repeats this on Ubuntu with `aarch64-linux-gnu` and is the
release gate:

```sh
make test-arm64
# arm64: boot, self-test, serial input and PSCI poweroff verified
```

The test makes two QEMU runs. The first boots with
`-append spiral.selftest=1`, requires `selftest: PASS` (12 checks), and requires
QEMU to exit 0 after PSCI `SYSTEM_OFF`. The second boots to the shell, sends
`version`, `mem`, `selftest` and `poweroff`, and also requires exit 0.

| Area | State |
|---|---|
| Entry | EL2 to EL1 drop, BSS clear, 64 KiB stack |
| Console | PL011 TX (polled) and RX (interrupt plus timer drain) |
| Firmware | flat device tree: RAM, CPUs, PL011, GIC, PSCI, `/chosen` bootargs |
| MMU | 39-bit identity map, 4 KiB pages, kernel text R-X, rodata R-NX, data RW-NX, caches on |
| Interrupts | GICv2 distributor and CPU interface; timer PPI 30, PL011 SPI 33 |
| Timer | ARM generic physical timer, 100 Hz tick |
| Power | PSCI `SYSTEM_OFF` and `SYSTEM_RESET` over `hvc` |
| Exceptions | 2 KiB-aligned 16-entry vector table; synchronous faults reported; BRK recovered |
| Shell | `help`, `version`, `uname`, `mem`, `cpus`, `dtb`, `uptime`, `selftest`, `brk`, `echo`, `clear`, `reboot`, `poweroff` |

The shell is a bring-up console. It does not claim the x86 kernel's
filesystems, applications or desktop.

## Build and run

Requirements: an `aarch64-none-elf-` or `aarch64-linux-gnu-` cross toolchain,
GNU make, Python 3 and `qemu-system-aarch64`. The Makefile tries
`aarch64-none-elf-` first and falls back to `aarch64-linux-gnu-`; set
`ARM64_CROSS` to choose one explicitly. No arm64 libc or startup files are
used: the kernel is freestanding and links with `-nostdlib`.

```sh
make arm64        # build build-arm64/spiral-os-<version>-arm64.img
make arm64-run    # boot it on QEMU virt with the serial console on stdio
make test-arm64   # build, boot twice and check the self-test, shell and poweroff
```

`make arm64-run` is interactive; quit QEMU with `Ctrl-A X`, or type `poweroff`
at the `spiral-arm64>` prompt. `scripts/arm64-qemu.sh IMAGE [args...]` accepts
extra QEMU arguments. `QEMU` selects another `qemu-system-aarch64`, and
`QEMU_DATA` adds `-L` for an extracted QEMU tree.

QEMU is pinned to GICv2 because the bring-up drives the GICv2 distributor and
CPU interface:

```sh
qemu-system-aarch64 -M virt,gic-version=2 -cpu cortex-a53 -m 256M -smp 1 \
    -net none -display none -monitor none -serial stdio -no-reboot \
    -kernel build-arm64/spiral-os-<version>-arm64.img
```

The 256 MiB and one-CPU values are the tested configuration, not limits
enforced by the kernel. The kernel maps up to 4 GiB and reads the CPU count
from the device tree, but SMP startup is not implemented, so `-smp 1` is the
only supported configuration.

## Image format

The output is a raw arm64 Linux `Image`, not an ELF and not a disk image. Its
64-byte header contains:

| Field | Value |
|---|---|
| `code0` | `b #0x40`, a branch to `_start` |
| `text_offset` | `0x80000` |
| `image_size` | effective memory image size (`_kernel_end - 0x40080000`), including BSS and the stack |
| `flags` | 0 (little-endian, 4 KiB pages) |
| `magic` | `ARM\x64` |

QEMU's `virt` loader places a `text_offset` of `0x80000` at `0x40080000`, so the
branch lands at the linked entry `0x40080040`. The `image_size` field is the
effective memory image, not the file length: it includes BSS and the stack.
This matters to a loader that places an initrd at `entry + image_size`; using
the file length would put the initrd inside BSS, which the boot code clears.
`text_offset` must not be below
one 4 KiB bootloader page: QEMU then adds 2 MiB to the load address, while the
image is linked at `0x40080040`, and every absolute pointer is wrong. This was
observed during bring-up, which is why the wrapper writes `0x80000` explicitly.

`tools/mkarm64img.py` writes the header. The build is:

```
arm64/*.c, arm64/*.S  ->  spiral-arm64.elf  ->  objcopy -O binary
                      ->  spiral-arm64.bin ->  mkarm64img.py -> .img
```

The current file is about 28 KiB. Its `image_size` field is larger (112 KiB)
because it includes BSS and the stack. The linker asserts that the kernel ends
before `0x40200000`, the single 2 MiB block that the MMU splits into 4 KiB
pages for W^X.

## Memory layout

| Address | Use |
|---|---|
| `0x00000000`–`0x3FFFFFFF` | device mappings (GIC, PL011, virtio-mmio, RTC) |
| `0x40000000`–`0x7FFFFFFF` | RAM via 2 MiB blocks; the first 2 MiB is 4 KiB pages |
| `0x40080000` | image load address (64-byte header) |
| `0x40080040` | `_start`, `.text` |
| `0x40083800` | exception vector table (2 KiB aligned) |
| after `.text` | `.rodata` (read-only, NX), then `.data`/`.bss` (read-write, NX) |
| `_kernel_end` | first free page; the boot arena starts here |
| `0x80000000`–`0xBFFFFFFF` | optional further RAM (2 MiB blocks) |
| `0xC0000000`–`0xFFFFFFFF` | high device mappings |

The boot arena is a simple bump allocator over the discovered RAM (less 1 MiB
at the end). It backs early setup; it is not a general kernel heap.

## Design notes

* **One exception level.** `boot.S` drops from EL2 to EL1 when QEMU starts with
  virtualization enabled, so the rest of the kernel sees one EL. `cpacr_el1`
  traps floating point and SIMD; the kernel is built `-mgeneral-regs-only`.
* **Separate vector section.** The 16 entries must be 128 bytes each and the
  table must be 2 KiB aligned. A separate `.vectors` output section keeps
  `_start` at the header's branch target instead of aligning all of `.text`.
* **W^X by page, not by segment.** The first 2 MiB is split into 4 KiB pages:
  `.text` is R-X, `.rodata` is R-NX, everything else in the kernel block is
  RW-NX. The rest of RAM uses normal 2 MiB blocks.
* **GICv2 only.** GICv3 systems need system-register access and redistributors;
  the current driver reads the GICv2 MMIO interface and QEMU is pinned
  accordingly.
* **Level-sensitive timer PPI.** The generic timer PPI must be configured
  level-sensitive. Edge configuration delivers one tick and then goes quiet.
* **PSCI over `hvc`.** `SYSTEM_OFF` and `SYSTEM_RESET` are the only PSCI calls
  used. CPU_ON/CPU_OFF are not implemented.
* **Interrupt retirement.** The GICv2 CPU-interface EOI register is at offset
  `0x10`. Writing the acknowledged ID to `0x18` leaves the interrupt active and
  blocks every later interrupt; the timer self-test catches that class of bug.

## Not implemented

* SMP startup, CPU_ON/CPU_OFF, per-CPU state and IPIs
* GICv3, MSI/MSI-X and PCIe
* UEFI, ACPI and a bootloader install path (QEMU `-kernel` is the tested path)
* block, network, USB and display drivers; virtio
* filesystems, a general kernel heap and a persistent store
* user mode, an ELF loader and any application compatibility
* graphics, the desktop, the shell language and the x86 personalities
* hardware testing: QEMU `virt` is the only machine this has run on

The x86_64 kernel and its compatibility layers are unchanged; see
[ARCHITECTURE.md](ARCHITECTURE.md) and [COMPATIBILITY.md](COMPATIBILITY.md).
