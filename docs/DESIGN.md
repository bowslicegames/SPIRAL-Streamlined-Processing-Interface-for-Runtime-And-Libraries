# Design notes: what "better" means here

The brief asked for an operating system that runs files from Windows, Android,
iOS, macOS, Samsung and the common Linux distributions, and that is noticeably
better than macOS, Linux and Windows combined. Two of those sentences pull in
opposite directions: the first asks for enormous surface area, the second asks
for quality. This document is explicit about which parts Spiral actually
delivers, and where it does not.

## Where Spiral is genuinely ahead

These are properties of the system as built, not aspirations:

| Property | Spiral | A mainstream system |
|---|---|---|
| Boot to a usable shell | **~127 ms** on spiral-vm, 47 ms on QEMU TCG (measured, `boot complete at N ms`; target <= 3000 ms) | seconds |
| Whole OS image | **547,432 bytes** | gigabytes |
| Restart a subsystem | **2 µs – 14.3 ms** per section, in place, without a reboot | reboot required |
| Source to read | ~9k lines of C/asm in a small tree | millions of lines |
| Foreign binaries in one box | ELF64, PE32+, Mach-O, DEX in one kernel | one ABI family each |
| Compatibility model | ABI **personality** per process, not a second kernel | compatibility layers bolted on |
| Foreign code isolation | ring 3, per-process CR3, U/S pages, W^X user mappings, kernel never user-mapped | comparable in principle |
| Honest failure | faults become exit 139; unsupported calls return `-ENOSYS` and are reported | variable |
| Transparency | `file`, `compat`, `syscalls`, `trace`, `mem`, `bench` built in | tools optional |

A representative run is captured in `docs/DEMO.txt`: the allocator pair
measures hundreds of cycles, `exec /bin/hello` a few million cycles under QEMU
TCG, and `mem` reports 260 KiB of kernel heap in use with the full desktop
(260 KiB peak). Absolute cycle counts vary per run; the interesting number is the
frame count:
after a Linux process, a Windows process, a Mach-O process and a DEX program
have all run and exited, **zero frames leak**, because address spaces are torn
down and empty page tables are released.

## Where Spiral is not ahead, and cannot pretend to be

Windows, Linux and macOS each contain decades of work that this project does not
replicate:

* **Drivers.** Spiral supports the standard x86_64 machine the boot loader,
  ACPI and PCI report: ACPI power management (S5 and reset), PCI legacy or
  ECAM configuration, IDE/ATA, AHCI/SATA and NVMe disks behind one block
  interface, PS/2 keyboard and mouse, xHCI USB HID keyboards and mice, a
  linear framebuffer (Multiboot or Bochs VBE), an e1000-compatible NIC and a
  COM2 touch digitizer. There is no GPU, Wi-Fi radio, audio, TPM, USB storage
  or SMP bring-up, and USB hubs are not supported. QEMU is the test machine,
  not a requirement: the same paths are standard chipset interfaces.
* **Ecosystems.** The built-in Browser is a graphical HTML/CSS/layout engine
  with TLS, images and forms, but has no JavaScript engine, HTTP/2, POST or
  web fonts, so script-driven sites do not work. There are no office suites,
  games, container runtimes or app stores. `app install` copies one self-contained runnable binary at a
  time; there are no dependencies, updates or signatures. A host tar can be
  brought in through an optional host-published fw_cfg tar (2 MiB, used by the
  QEMU test harness and compiled only into `APPS_TAR` builds) and installed
  with `app import`, up to 32 packages. The shell runs five demo packages and its
  own builtins.
* **Security.** There is no user model, no capabilities, no ASLR/KASLR and no
  audit trail, and the kernel image itself is still linked RWX (the linker
  warns). User mappings are W^X, live in private page tables, and CR0.WP now
  write-protects kernel pages after the baseline caught it being off; ring 3 +
  NX + U/S pages + WP is a start, not a security architecture.
* **Scale.** A 16-slot priority-aware, timer-preemptive process table
  (processes still run on the bootstrap CPU; APs boot and idle), cooperative
  kernel threads, IPv4 plus an IPv6 foundation (link-local, SLAAC/global,
  UDP6, client TCP6, QEMU user-network IPv6 and synthetic external ND; no
  DHCPv6, TLS or firewall language), one ATA disk, MBR/GPT parsing and a
  journalled filesystem that is not yet the root. Storage is a whole-tree
  snapshot, not a
  general filesystem.
* **ABI coverage.** The Linux syscall list is ~40 calls; glibc-level programs
  need far more. The Win32 shim is 13 functions; real Windows software needs
  thousands. The DEX VM runs a subset of Dalvik.

So the correct claim is: **Spiral is a small, working, legible kernel that
demonstrates multi-ABI compatibility in one kernel, and beats the big
systems on size, boot time and transparency — not on features or ecosystem.**
Anyone claiming otherwise for a weekend-sized codebase is selling something.

## Design decisions and their trade-offs

### Per-process page tables

Every process gets a private PML4, PDPT and low page directories. The kernel
identity window and the supervisor-only device windows are copied into each
new PML4; user pages are `U/S` and disappear when the process exits.

* **Win:** the next process cannot inherit a single user mapping from the
  previous one, kernel memory is supervisor-only in every tree, and the
  address-space lifetime is explicit (`user_space_create` / `user_reset`).
  User mappings are W^X: write+execute requests are mapped read+execute.
* **Cost:** 16 page-table roots plus 16 KiB kernel stacks are kept in BSS.
  The 1 kHz timer switches only at a ring-3 boundary; a process blocked inside
  a syscall is not preempted. `fork` copies mapped pages eagerly, so a large
  process pays for its whole working set at fork time.

### Personalities, not emulators

A personality is a loader plus a syscall translator. The CPU executes foreign
code natively; the kernel does not emulate instructions.

* **Win:** near-native speed and no emulator complexity.
* **Cost:** the foreign ABI must match the host ISA. x86_64 Linux/Windows/macOS
  work; ARM64 iOS/Android native code does not — and the system says so.

### Fail-fast on unsupported input

Dynamic ELF binaries, deflated APK entries, ARM64 iOS apps and unknown imports
are rejected with a specific message rather than mis-loaded.

* **Win:** predictable behaviour, debuggable, no silent corruption.
* **Cost:** some binaries that "almost" work do not run. That is the honest
  boundary of the current implementation.

### In-kernel DEX VM

Android bytecode is interpreted inside the kernel rather than by a user-space
runtime.

* **Win:** no ART, no JNI, no native code — a DEX file cannot escape the
  interpreter's bounds checks, depth limit and instruction budget.
* **Cost:** it is still kernel code; a VM bug is a kernel bug. A user-space
  runtime would be the better long-term isolation boundary.

### Timer-driven round-robin scheduler

The process table has 16 slots. Each process owns a private kernel stack and a
saved `regs_t` trap frame. IRQ0 saves the interrupted frame, picks the next
`READY` slot, switches CR3 and the TSS stack, and returns through the next
process's frame. Scheduling happens only at a ring-3 boundary, so a syscall
never runs on another process's kernel stack. Each activation restores the
process's FS and GS bases; the file-descriptor table lives in `proc_t`.
`fork` clones the current address space page by page, copies the descriptor
table, FPU/SIMD state and callee-saved registers, and adds a child that
resumes after `syscall` with `rax = 0`. Socket handles are not shared with
the child. Exiting closes a process's sockets, releases its address space and
recycles child slots; the main process's status is retained until the shell
resumes.

`cpu_saveland`/`cpu_longland` still record the shell's resume point for the
case where the last live process exits; that is the kernel's own context, not
a schedulable thread. `arch_enter_user` keeps its own kernel stack for the
same reason.

* **Win:** two CPU-bound processes really share the CPU, and a fault or exit
  in one does not kill the other.
* **Cost:** processes stay on one CPU, there is no fairness accounting,
  kernel threads are cooperative, and APs boot but run no processes. `wait4`
  blocks correctly, but a process stuck in
  another blocking syscall is not preempted, and kernel threads cannot be
  preempted while inside a kernel data structure.

### Soft reboot: restart the section, not the machine

The brief asked for restarts that do not disrupt work in progress. Resetting
or rebooting the machine is the wrong tool: it throws away every other
subsystem's state. Spiral instead splits itself into eight restartable
sections, each with a `start()` function that is also the boot path, and
restarts one section by quiescing it and replaying that function. The timer,
the interrupt controllers and the compositor keep running; the rolling restart
even keeps painting and scanning input between sections.

* **Win:** a subsystem comes back without losing the session, and there is
  exactly one start path to test — the one the boot already used.
* **Cost:** the kernel sections share one kernel address space and one kernel
  stack, so a restart cannot be preempted and `core` (paging, heap, PIC/PIT)
  has no restart path at all. The registry states that instead of pretending.
  Restarting `storage` reloads the last snapshot, so unsaved RAM changes are
  discarded — the same contract as restarting `fs`.

### Persistent storage as two snapshots, not a journal

The disk holds a superblock and two independent snapshot slots. A commit
serialises the whole ramfs, writes the inactive slot, flushes it, reads it back
and verifies the payload CRC, then publishes a new header with a new
generation. Boot picks the newest slot that validates.

* **Win:** the failure mode is simple and testable. A torn write fails its CRC
  and the previous snapshot still boots; there is no partially applied log.
  The whole store fits in a few tens of KiB for this system.
* **Cost:** every commit rewrites every record, there is no fine-grained
  metadata, no power-loss window smaller than the last auto-save (2.5 s), and
  concurrent writers would need a real filesystem. A file over 4 MiB makes the
  commit fail rather than drop it silently, and the store is capped at 4 GiB.
  One disk, no partitions.

### A desktop that draws when nothing changes

The compositor writes straight into the framebuffer, with no back buffer and
no timer-driven repaint: every change marks dirty rectangles (a window, the
pointer, the panel clock) and `desktop_present` returns immediately when none
are pending. The pointer saves and restores the rectangle it covers instead of
repainting the window beneath it, terminal text updates one row at a time, and
bulk output is coalesced to at most one frame per 16 ms. Measured on this
build: 1000 idle presents produced 0 frames, a full 1024x768 repaint with all
five windows open took 23.1 ms under QEMU TCG, a 180x60 dirty rectangle took
1.18 ms, and the whole kernel, desktop included, lives in 260 KiB of heap.

* **Win:** an idle machine does no repaint at all between clock ticks, which
  matters on battery and in a VM.
* **Cost:** a window change repaints that window's rectangle, not just the
  changed line, and there is no vsync, so real hardware could tear.

## Bugs found and fixed while building this

Recorded because they shaped the design:

1. **User bit missing at intermediate page-table levels.** Leaf PTEs were `U/S`
   but PML4/PDPT entries were supervisor-only, so every ring-3 fetch faulted with
   `err=0x15`. Fixed by marking intermediate entries `P|RW|US`.
2. **iret frame clobbered the resume RIP.** `call arch_enter_user` pushed its
   return address onto the slot `cpu_saveland` had saved. Fixed by storing the
   resume RIP in the context and switching to a private kernel stack before the
   call.
3. **NX bit mistaken for an address bit.** `user_reset` compared
   `pte & ~0xFFF` with the frame number; non-executable pages kept the NX bit and
   were never unmapped, so a later process could inherit a freed frame — which
   showed up as a PE image whose `.rdata` contained Win32 thunk code. Fixed with
   `PTE_ADDR_MASK`.
4. **RVA treated as a file offset in PE imports.** The import directory lives at
   an RVA, not a file offset; section translation was added.
5. **`$?` expanded to the empty string.** `expand_one` set `name[0]='?'` but then
   wrote `name[n]=0` with `n==0`.
6. **Empty page tables leaked a frame per process.** `user_release_tables` now
   frees empty PTs and upper-level PDs; `mem` shows the same frame count after
   every personality has run.

## Roadmap to "better than the big three" (not claimed today)

1. SMP scheduling, preemptive kernel threads and priorities.
2. A journaling filesystem with partitions, multiple disks and fine-grained
   metadata, replacing whole-tree snapshots.
3. ELF dynamic linking, a PE DLL loader and package dependencies.
4. An ARM64 application loader/execution mode for iOS/Android native code
   (the separate arm64 kernel is a platform bring-up), or an AOT/JIT bridge.
5. A JavaScript engine, full IPv6 routing and a graphics stack.
6. A capability-based security model with verified boot.
7. Drivers: virtio-net, physical Wi-Fi, audio, GPU and USB storage/hubs.

Each item is a project of its own. The current system is the foundation: a
kernel small enough to understand end-to-end, with four working personalities
and tests that prove they run and clean up after themselves.
