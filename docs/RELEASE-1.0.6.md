# Spiral OS 1.0.6

This patch ships the kernel changes that landed after the 1.0.5 ISO was
built. The 1.0.5 release artifact was cut from commit `d163761`; the
follow-up fixes (`fcb4cc4`, `c9752e9`) never reached an ISO, so this version
bumps the number instead of silently replacing a published file.

## Since the 1.0.5 ISO

- `paging_protect_kernel()` now fills each 4 KiB kernel page table while the
  2 MiB entry it replaces is still installed, then swaps the page-directory
  entry and `invlpg`s that page: the window where a stale TLB entry could
  walk a zeroed table (a triple fault on real hardware) is gone. It returns
  a status, so boot prints `[warn] W^X: kernel page split incomplete`
  instead of `[ ok ]` when a split cannot be allocated, and the self-test
  calls it a second time to prove the split is idempotent.
- `sched_yield` (syscall 24) is covered by `user/yielddemo.c`: a forked
  child writes a ramfs marker, the parent yields once and only passes if the
  marker appeared before it read it, i.e. if another process really ran
  across the yield. `wait4`'s POSIX `WEXITSTATUS` encoding is what the test
  asserts.
- SMP foundation: the MADT parser keeps the enabled Processor Local APIC
  entries, `arch_lapic_id()` reads CPUID leaf 1, and boot prints
  `smp: N CPUs in MADT, CPUID APIC id x (AP startup not implemented)`;
  `kernel/include/spinlock.h` adds a ticket lock (`lock xaddl` plus an
  ordered store) that guards the syscall logger. AP startup, per-CPU state,
  IOAPIC routing and IPIs are still not implemented, and no test claims a
  second CPU runs. `tools/spiral-vm.c` now models the processor entry a real
  machine's MADT has.
- The test harness no longer treats the string `no xHCI controller` as proof
  that a USB controller exists: the scripted-HID gate now requires
  `xhci: controller and HID devices ... root ports enumerated`. `make test`
  therefore passes truthfully on both spiral-vm and QEMU.

## Tests

`make test`: `SELFTEST: PASS 70/70` on spiral-vm (KVM) and on QEMU; the same
gate runs before the ISO is built. `make test-wifi`, `make test-net`,
`make test-storage` and the CD-ROM BIOS/UEFI boot tests in the release
workflow run as before. All of it is emulated hardware: no physical machine
was available for this release, so the physical validation listed in
[docs/BASELINE.md](BASELINE.md) is still outstanding.
