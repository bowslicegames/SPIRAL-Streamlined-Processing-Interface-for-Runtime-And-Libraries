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
| Boot to a usable shell | **2–5 ms** in QEMU (measured, `boot complete at N ms`) | seconds |
| Whole OS image | **193,956 bytes** | gigabytes |
| Restart a subsystem | **17 µs – 7.5 ms** per section, in place, without a reboot | reboot required |
| Source to read | ~7k lines of C/asm in a small tree | millions of lines |
| Foreign binaries in one box | ELF64, PE32+, Mach-O, DEX in one kernel | one ABI family each |
| Compatibility model | ABI **personality** per process, not a second kernel | compatibility layers bolted on |
| Foreign code isolation | ring 3, U/S pages, kernel never user-mapped | comparable in principle |
| Honest failure | faults become exit 139; unsupported calls return `-ENOSYS` and are reported | variable |
| Transparency | `file`, `compat`, `syscalls`, `trace`, `mem`, `bench` built in | tools optional |

A representative run is captured in `docs/DEMO.txt`: the allocator pair
measures hundreds of cycles, `exec /bin/hello` a few million cycles under QEMU
TCG, and `mem` reports 62 KiB of kernel heap in use. Absolute cycle counts vary
per run; the interesting number is the frame count:
after a Linux process, a Windows process, a Mach-O process and a DEX program
have all run and exited, **zero frames leak**, because address spaces are torn
down and empty page tables are released.

## Where Spiral is not ahead, and cannot pretend to be

Windows, Linux and macOS each contain decades of work that this project does not
replicate:

* **Drivers.** Spiral supports what QEMU exposes on x86_64 with the BIOS: VGA
  text, serial, PS/2 keyboard and mouse, a linear framebuffer through Bochs
  VBE, a COM2 touch digitizer, PIT, PIC. There is no AHCI/NVMe, USB, GPU,
  Wi-Fi, Ethernet, audio, ACPI power management or SMP bring-up.
* **Ecosystems.** No browsers, office suites, games, container runtimes, package
  managers or app stores. The shell runs four demo payloads and its own builtins.
* **Security.** There is no user model, no capabilities, no ASLR/KASLR, no W^X
  enforcement across the kernel, no audit trail. Ring 3 + NX + U/S pages is a
  start, not a security architecture.
* **Scale.** One process at a time, one page table, no scheduler, no threads,
  no networking, no persistent storage.
* **ABI coverage.** The Linux syscall list is ~40 calls; glibc-level programs
  need far more. The Win32 shim is 13 functions; real Windows software needs
  thousands. The DEX VM runs a subset of Dalvik.

So the correct claim is: **Spiral is a small, working, legible kernel that
demonstrates multi-ABI compatibility in one address space, and beats the big
systems on size, boot time and transparency — not on features or ecosystem.**
Anyone claiming otherwise for a weekend-sized codebase is selling something.

## Design decisions and their trade-offs

### One shared page table instead of per-process CR3

Every process uses the kernel's page table; user pages are marked `U/S` and
unmapped at exit.

* **Win:** simpler, no CR3 switching on syscall/IRQ, loaders can map at native
  addresses directly, and the kernel can inspect/copy user memory without
  temporary mappings.
* **Cost:** no true address-space isolation between *simultaneously* live
  processes (there is only one at a time), and a bug in `user_ensure` is a
  kernel bug. This is documented, not hidden.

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

### Context save/land instead of a scheduler

`cpu_saveland`/`cpu_longland` record the shell's resume point and registers;
process exit or fault jumps back to it. `arch_enter_user` uses its own kernel
stack so the saved frame cannot be clobbered.

* **Win:** extremely small, deterministic, no scheduler to get wrong.
* **Cost:** no concurrency. `fork`, threads and background jobs are out of scope
  until a real scheduler exists.

### Soft reboot: restart the section, not the machine

The brief asked for restarts that do not disrupt work in progress. Resetting
or rebooting the machine is the wrong tool: it throws away every other
subsystem's state. Spiral instead splits itself into seven restartable
sections, each with a `start()` function that is also the boot path, and
restarts one section by quiescing it and replaying that function. The timer,
the interrupt controllers and the compositor keep running; the rolling restart
even keeps painting and scanning input between sections.

* **Win:** a subsystem comes back without losing the session, and there is
  exactly one start path to test — the one the boot already used.
* **Cost:** the sections share one address space and one kernel stack, so a
  restart cannot be preempted and `core` (paging, heap, PIC/PIT) has no
  restart path at all. The registry states that instead of pretending.

### A desktop that draws when nothing changes

The compositor writes straight into the framebuffer, with no back buffer and
no timer-driven repaint: every change marks dirty rectangles (a window, the
pointer, the panel clock) and `desktop_present` returns immediately when none
are pending. The pointer saves and restores the rectangle it covers instead of
repainting the window beneath it, terminal text updates one row at a time, and
bulk output is coalesced to at most one frame per 16 ms. Measured on this
build: an idle desktop produced 7 frames in 3 seconds (the clock and status
text), and the whole kernel, desktop included, lives in 62 KiB of heap.

* **Win:** an idle machine does a few small repaints a second, not full
  frames, which matters on battery and in a VM.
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
   frees empty PTs and upper-level PDs; `mem` reports zero frames in use after
   every personality has run.

## Roadmap to "better than the big three" (not claimed today)

1. Per-process page tables and a real scheduler (SMP, threads).
2. Block device + persistent filesystem, then package installation.
3. ELF dynamic linking and a PE DLL loader.
4. ARM64 execution mode (iOS/Android native), or an AOT/JIT bridge.
5. Networking and a graphics stack.
6. A capability-based security model with verified boot.
7. Drivers: AHCI/NVMe, USB HID, virtio-net, framebuffer.

Each item is a project of its own. The current system is the foundation: a
kernel small enough to understand end-to-end, with four working personalities
and tests that prove they run and clean up after themselves.
