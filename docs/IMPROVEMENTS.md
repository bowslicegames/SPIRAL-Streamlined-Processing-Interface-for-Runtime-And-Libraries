# Spiral improvements: the 32-section manifest

This is the working list behind "make Spiral better than Windows". The original
31-item list was given in an earlier conversation and was not stored in this
repository; this manifest is a faithful reconstruction from the system as it
exists in this tree, so every section points at code instead of describing a
wish. Where a section is not implemented it says so and names the baseline
hook it will build on.

Status legend: **done** = implemented and covered by `make test` or one of the
named hardware tests (`test-storage`, `test-net`, `test-net-rtl`,
`test-fwcfg`); **partial** = works for the documented subset or is built but
not exercised on this runner; **next** = not implemented yet, with the hook
already in the baseline.

## Firmware and boot

1. **Dual Multiboot 1 + 2 handoff — done.** `kernel/boot32.S` publishes both
   headers; `kernel/bootinfo.c` parses either tag list and reports missing data
   instead of assuming QEMU. Covered by the boot line and `make test`.
2. **GRUB / UEFI ISO — partial.** `scripts/mkiso.sh` builds both El Torito
   entries: a BIOS core and a standalone x86_64-efi GRUB in a FAT image.
   `make test-iso` boots the same ISO under BIOS and UEFI/OVMF and requires the
   shell, the 8/8 baseline and `halt` on both; the `Release ISO` workflow runs
   the same test. Physical UEFI firmware, Secure Boot and USB boot are still
   not tested.
3. **Loader-independent memory map — done.** Lower/upper memory and the full
   memory map are read from either Multiboot tag, with a conservative fallback
   and a 2 MiB start bound so a loader that places its info block at 1 MiB is
   parsed correctly (`kernel/bootinfo.c`).
4. **Framebuffer handoff — done.** A Multiboot linear framebuffer is used when
   present; Bochs VBE is the legacy fallback (`kernel/gfx.c`). A text console
   remains when neither exists.

## CPU, memory and security

5. **64-bit long mode and 4-level paging — done.** Spiral's own stage 1 builds
   the tables and enters long mode; the baseline verifies it on the running CPU.
6. **NX and W^X — done.** `EFER.NXE` is required by the baseline; user
   mappings are never writable and executable at once (`kernel/proc.c`), the ELF,
   PE and Mach-O loaders fill writable+NX and then apply final protections,
   and `CR0.WP=1` write-protects kernel pages (`kernel/arch.c`). The kernel's
   own segments are split by the linker (`kernel/linker64.ld`: text R E, rodata
   R, data/bss RW) and the 2 MiB bootstrap pages are split into 4 KiB pages
   by `paging_protect_kernel()` so the hardware sees text R-X, rodata R+NX
   and data/bss RW+NX; both the boot line and the self-test read the real
   PTEs back. The baseline `baseline` command now checks the EFER bit *and*
   those page permissions. The baseline caught and fixed three real loader
   faults here (including `kernel/isr.S` leaving code in `.rodata`).
7. **Heap and frame allocators — done.** `kernel/mm.c` provides a coalescing
   heap and a zeroed 4 KiB frame allocator with statistics and self-checks.
8. **On-demand MMIO window — done.** `kernel/paging.c` maps ACPI tables, PCI
   ECAM and device BARs in one 256 MiB higher-half window instead of assuming
   identity-mapped QEMU devices.
9. **SMEP/SMAP — partial.** `CR4.SMEP` is enabled in `arch_init()` when CPUID
   offers it, the self-test checks the real CR4 bit, and the baseline target
   requires SMEP *and* SMAP. SMAP stays off on purpose: every kernel access to
   a user buffer (syscall copy-in/copy-out, ELF loading, DMA setup) would need
   STAC/CLAC around it, so it is enabled only together with that discipline.
10. **Kernel stack protection — done.** Kernel and user code are built with
    `-fstack-protector-strong` and a global canary
    (`-mstack-protector-guard=global`), because Spiral has no TLS block in
    kernel mode: `kernel/stackprotect.c` seeds `__stack_chk_guard` at the top
    of `kmain()` (the CPUID flags are not available yet, so early boot uses the
    TSC-mixed fallback), `__stack_chk_fail()` panics with the serial console
    message, and user binaries seed their own guard through `getrandom` and
    exit 139 on a smash. `objdump` shows 299 protected call sites in the
    kernel ELF; `scripts/test.sh` fails the test run if that instrumentation, or
    `__stack_chk_guard` itself, disappears. The deliberate `/bin/smash` test
    proves the user failure path end to end. In addition, every `proc_t` and every kernel thread carries a
    guard word at the bottom of its 16 KiB stack, checked on activation, exit
    and reap, so a frame larger than the compiler canary covers is caught.
    Covered by `stack protection: kernel canary` and `process stacks: bottom
    guards` in `make test`.

## Devices and storage

11. **ACPI discovery and power — done.** RSDP/XSDT/FADT/MADT/MCFG/HPET are
    parsed with corrected offsets, `_S5_` is scanned, and S5 poweroff works
    (`kernel/acpi.c`, `kernel/platform.c`). The FADT reset register is parsed
    at the correct offset with chipset/8042 fallbacks, but QEMU exposes no
    reset register, so only the fallback path is exercised here.
12. **PCI legacy + ECAM enumeration — done.** Every function of every present
    slot is scanned, BARs are sized, and ECAM is used when MCFG advertises it
    (`kernel/pci.c`).
13. **IDE/ATA — done.** Polled PIO with LBA48 (`kernel/ata.c`), behind the
    block interface.
14. **AHCI/SATA — done.** Polled AHCI with COMRESET, command lists, PRDT DMA
    and IDENTIFY (`kernel/ahci.c`); verified read/write and persistence in
    QEMU.
15. **NVMe — done.** Polled admin/I/O queue pairs, phase-bit completion,
    PRP1 transfers and 4K-namespace read-modify-write (`kernel/nvme.c`);
    verified read/write and persistence in QEMU.
16. **Block abstraction — done.** `kernel/block.c` gives one 512-byte-sector
    interface for IDE, AHCI and NVMe, and `block_primary()` picks the disk the
    store uses.
17. **Persistent `/home` — done.** `kernel/store.c` snapshots ramfs to the
    primary disk and restores it at boot with generation checks; verified
    across reboots on both AHCI and NVMe.
18. **NVMe 4K namespaces — done.** Native 4K namespaces are supported with
    read-modify-write for 512-byte requests, and other block sizes are
    rejected with a report instead of misread.

## Input, display and desktop

19. **Keyboard and mouse — done.** Polled 8042 PS/2 input with scan-set
    translation, wheel and buttons (`kernel/input.c`), plus USB HID boot
    keyboards and mice behind xHCI on machines without a working 8042
    (`kernel/xhci.c`).
20. **Touch — done.** Absolute pointer reports are consumed as touch/tap/long
    press events (`kernel/input.c`), and the Settings window can mute or
    resume the panel at runtime, with the choice persisted in
    `/home/user/.config/desktop.conf`.
21. **Framebuffer desktop — done.** A compositor with windows, terminal,
    editor, browser, files, settings and taskbar (`kernel/desktop.c`,
    `kernel/gfx.c`); measured repaint and dirty-rectangle costs are in
    `docs/DESKTOP.md`. Windows resize from all eight edges/corners with a
    visible grip, snap to half/whole screen, clamp to the work area with
    per-window minimums, clip their content to their own frame, and restore
    under the pointer when a maximised window is dragged. A Settings window
    holds the touch, keyboard, snapping and layout-reset switches.
    The Browser is a graphical HTML/CSS/layout engine with PNG/GIF/BMP/JPEG
    images, TLS 1.3/1.2 HTTPS and X.509 verification (`kernel/dom.c`,
    `css.c`, `layout.c`, `browser.c`, `tls.c`, `x509.c`, `image.c`); it has no
    JavaScript engine, which remains an open gap.
22. **Text-console fallback — done.** Without a framebuffer the shell runs on
    the serial/text console and the boot line says so.

## Processes, filesystems and shell

23. **Process isolation — done.** Per-process page tables, a 16-slot
    scheduler, fork/wait4, per-process FS/GS bases and FPU/SIMD context
    switching (`kernel/proc.c`, `kernel/syscall.c`). A child still costs no
    frames at fork, because `user_space_clone()` copies every mapped page into
    a fresh frame eagerly (no COW yet); tables and
    pages are returned by `munmap`, by reaping a child and by teardown, and the
    self-test measures that the frame count comes back (a memset'd slot used to
    leak every fork/exit pair). `fork` preserves the callee-saved registers
    the child needs to return 0 like Linux, `sched_yield` is a real switch of
    the saved syscall frame rather than one more syscall, and descriptor
    offsets, `O_APPEND`, `getrandom` and the `access` execute bit have real
    semantics instead of stub success.
24. **Four binary personalities — done.** Static Linux ELF64, Windows PE32+,
    Mach-O 64 and Android DEX run or are refused with a specific error
    (`kernel/elf.c`, `pe.c`, `macho.c`, `dex.c`, `win32.c`); other formats are
    inspected by `file`/`compat` and never faked.
25. **Native shell — done.** `conch` has quoting, variables, globbing,
    pipelines, redirection, `&&`/`||`/`;` lists, history, tab completion and
    55+ builtins (`kernel/shell.c`).
26. **ramfs and initrd — done.** A writable ramfs unpacked from the initrd,
    with create/read/write/rename/unlink and mode preservation
    (`kernel/fs.c`, `kernel/subsys.c`).
27. **Application registry — done.** `app install` accepts a manifest and
    payload under `/apps`; the desktop launcher and `run` execute the runnable
    formats (`kernel/apps.c`).

## Network and system services

28. **IPv4 stack — done.** e1000 and RTL8139 polling, Ethernet/ARP/IPv4/
    ICMP/UDP/TCP, DHCP, ping, outbound HTTP and the Linux socket ABI
    (`kernel/net.c`, `kernel/net_sock.c`, `kernel/net_http.c`).
29. **IPv6 — partial.** Address parsing/formatting, link-local generation,
    ICMPv6 echo, NS/NA, router solicitation/advertisements/SLAAC, global
    addresses and UDP6 (`kernel/net6.c`); `make test-net` sends RS and gets a
    real RA/global address from QEMU's user-network IPv6 router, and the
    self-test also drives ND, echo and UDP6 against a synthetic external L2
    peer. A real LAN/Internet upstream, DHCPv6 and TCP6 are not exercised.
30. **WiFi frames and PCI test radio — partial.** Real 802.11 management/
    data frames (`kernel/wifi80211.c`) over QEMU `ivshmem-plain`
    (`kernel/wifi_pci.c`, `tools/wifi-peer.py`) plus a deterministic fallback
    (`kernel/wifi.c`). It is a PCI test transport, not a hardware Wi-Fi
    driver: there is no 802.11 hardware, WPA2 handshake or IP-over-WiFi path.
31. **Kernel threads and blocking services — done.** Cooperative kernel
    threads with their own 16 KiB stacks (`kernel/kthread.c`), used by the
    shell's `kthread` command and the self-test; blocking network connects use
    the `net_connecting` flag rather than a thread, so a blocking connect does
    not service inbound HTTP. A join waits for the target body to finish and
    then reaps the slot, so sequential create/join cycles do not exhaust
    `KTHREAD_MAX` (the self-test does 3× the table). Threads may join other
    threads: the joiner blocks in the `KTHREAD_BLOCKED` state, the target's
    exit wakes every waiter, the slot is reaped only after the last waiter
    has the result, and self-join returns `EDEADLK`.  A woken joiner resumes
    through the same `ctx` the scheduler restores (a separate context made the
    body re-run; the tests now count body entries and require exactly one).
    Covered by `kernel threads: join ordering`, `kernel threads: wait queue`,
    `kernel threads: two waiters` and `kernel threads: host + thread join`.

32. **USB HID input over xHCI — done.** PCI discovery, controller reset,
    command/event rings, slot addressing, control transfers, boot-protocol
    HID reports for a keyboard and a mouse, and endpoint re-arming
    (`kernel/xhci.c`). spiral-vm models the controller so `make test` runs
    the whole path; physical USB hardware and hubs are still untested.
33. **SMP foundation — partial.** The MADT processor list is parsed and the
    boot line reports how many CPUs the firmware offers and which APIC id this
    CPU is (`kernel/acpi.c`, `kernel/arch.c`); `kernel/include/spinlock.h`
    provides a ticket lock with `lock xaddl` and guards the syscall logger.
    AP startup (INIT-SIPI trampoline, per-CPU GDT/TSS/stacks, IPIs, per-core
    scheduling) is not implemented, and no test claims a second CPU runs.

## What is deliberately not on the list

SMP scheduling (the MADT processor list and a ticket spinlock exist, AP
startup and per-CPU state do not), a real WiFi radio driver, physical
UEFI/Secure Boot and USB
boot, USB storage and hubs, audio and an installer are not claimed as complete. They are the next
sections to add on top of the baseline in `docs/BASELINE.md`; the boot line and
`baseline` command report their absence rather than hiding it.
