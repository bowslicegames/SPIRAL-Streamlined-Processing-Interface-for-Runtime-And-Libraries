# Spiral OS

**A compatibility-first operating system: one small 64-bit kernel, one native
shell, and a set of personality layers that run foreign binaries in ring 3.**

Spiral OS is written from scratch: its own Multiboot stage 1, long-mode entry,
GDT/TSS, IDT, interrupt controllers, page-table management, heap, ramfs, system
call entry, process isolation, four binary personalities and a shell. There is
no Linux kernel, no Windows NT executive and no XNU underneath. The Linux ELF
test payloads are built from `user/hello.c` and `user/fault.c`; the PE, Mach-O
and DEX demos are synthesized by `tools/mkpe.py`, `tools/mkmacho.py` and
`tools/mkdex.py`.

```
image: build/spiral.elf (157000 bytes)
[ ok ] multiboot1 -> long mode, paging, NX, 4-level tables
[ ok ] gdt + tss, idt 256 vectors, pic, pit 1000 Hz
[ ok ] heap 4095 KiB, frames 2048 x 4 KiB
[ ok ] initrd 51200 bytes -> ramfs, 6 files
[ ok ] personalities: linux-elf, android-dex, windows-pe, darwin-macho
[ ok ] conch shell ready, boot complete at 3 ms
```

## Is this a Linux distribution?

No. There is no Linux, BSD, XNU or Android source in the tree, and the image
links no libc: `readelf -d build/spiral.elf` reports no dynamic section and
`nm -u build/spiral.elf` lists no undefined symbols. The boot path and runtime
are all in this repository:

* `kernel/boot32.S`, `kernel/boot64.S` — Spiral's own Multiboot stage 1,
  page-table setup and long-mode entry (no GRUB or Linux boot code in the
  image; QEMU's loader is the tested path)
* `kernel/*.c` — kernel, heap and frame allocators, ramfs, syscall entry,
  process isolation, interrupt handling
* `kernel/string.c` — Spiral's own freestanding C library (`memcpy`, `strlen`,
  `printf`, `strtol`, …), so there is no libc in the image
* `kernel/shell.c` — conch, the native shell
* `kernel/elf.c`, `pe.c`, `macho.c`, `dex.c` — Spiral's own ELF, PE, Mach-O and
  DEX loaders plus the Dalvik interpreter

The Linux/Windows/macOS/Android personalities **reimplement those ABIs** so
their binaries can run; implementing Linux's syscall numbers is compatibility,
not lineage. The system name reported by `uname -s` is the single word
`Spiral`; the product name is **Spiral OS**.

Build-time externals are the toolchain (GCC, binutils, objcopy), GNU Make,
Python 3 for the payload generators, and QEMU as the test machine. The image is
a Multiboot 1 ELF, not a boot sector: QEMU's `-kernel` loader loads the 32-bit
stage 1, which then builds the page tables and enters the 64-bit kernel. A
Multiboot-capable loader such as GRUB should also work but is not tested here;
there is no MBR or bare-metal boot path.

## What actually runs

| Payload | Format | Status |
|---|---|---|
| `build/root/bin/hello` | static Linux ELF64, x86_64, raw `syscall` | **runs** in ring 3 |
| `build/root/bin/fault` | same, deliberately dereferences NULL | **killed**, shell survives with status 139 |
| `build/root/bin/hello.exe` | PE32+ x86_64, imports bound to Win32 thunks | **runs** in ring 3 |
| `build/root/bin/hello.macho` | Mach-O 64 x86_64, BSD syscalls, no dyld | **runs** in ring 3 |
| `build/root/apps/hello.apk` | Android APK with a real `classes.dex` | **runs** in the in-kernel DEX VM |

```
conch:/ run /bin/hello
hello from a real Linux ELF64 binary
  pid=100 uid=0 argc=1
  brk() = 0x0000000000403000
  mmap(4 KiB) = 0x0000000050000000 (writable)
conch:/ run /bin/hello.exe
hello from a Windows PE32+ binary (imports bound by Spiral)
conch:/ run /bin/hello.macho
hello from a Mach-O x86_64 binary (BSD syscalls, no dyld)
conch:/ run /apps/hello.apk
  android dex 035: 15 strings, 3 methods, 1 class
hello from Android Dalvik bytecode (DEX VM)
15
1+2+3+4+5 =
conch:/ run /bin/fault
fault test: writing to address 0x0 ...

  [linux] pid 104 (fault) killed: segmentation fault at rip=000000000040102c (bad user access)
          faulting address: 0000000000000000
conch:/ echo survived-fault:$?
survived-fault:139
```

A longer transcript is in [docs/DEMO.txt](docs/DEMO.txt).

## Build and run

Requirements: `gcc`, `ld`, `objcopy`, GNU `make`, `python3`, and QEMU (`qemu-system-x86_64`).
No cross-compiler is needed: stage 1 is built with `-m32`, the kernel with the
host's `-m64`.

```sh
make            # build build/spiral.elf
make run        # boot it, serial console on stdio (Ctrl-A X to quit)
make test       # build with the in-kernel self-test and run headlessly
make clean
```

`make test` boots a self-test image that exercises the heap, frame allocator,
initrd, shell pipelines/redirection/globbing/variables, input redirection, each personality,
binary identification and the compatibility matrix, then reports:

```
SELFTEST: PASS 28/28
selftest: PASS
```

QEMU's `-kernel` refuses this image (it is a 32-bit Multiboot ELF that contains
a 64-bit blob), so the build produces `build/spiral.elf` directly and
`scripts/qemu.sh` runs it as a Multiboot kernel.

## The shell: conch

A from-scratch shell with quoting, variables, globbing, pipelines, redirection,
`&&`/`||`/`;` lists, history, tab completion, and 47 builtins
(`ls`, `cat`, `grep`, `wc`, `tree`, `ps`, `mem`, `file`, `compat`, `run`,
`bench`, `selftest`, ...). It also runs foreign executables directly:

```
conch:/ hello.exe
conch:/ /apps/hello.apk
```

See [docs/SHELL.md](docs/SHELL.md) for the full reference.

## Architecture in one page

* **Boot.** A 32-bit Multiboot1 stage 1 relocates the 64-bit kernel blob to
  `0x01000000`, builds 4-level page tables, enables PAE + long mode + NX, loads
  a GDT and jumps to the 64-bit entry.
* **Memory.** Identity map of 0–2 MiB (VGA/BIOS) and 16–64 MiB (kernel); user
  programs at their native link addresses (`0x400000`, stack below `0x80000000`).
  A 2048-frame allocator and a 4 MiB kernel heap back the system.
* **Interrupts.** 256 IDT vectors, remapped PIC, 1 kHz PIT, exception stubs with
  error-code normalisation. User faults are caught, reported, and long-jumped
  back to the shell instead of panicking.
* **System calls.** `syscall` (STAR/LSTAR/SFMASK + `sysretq`) and `int 0x80`
  both build the same frame and dispatch to the Linux, Darwin or Win32
  personality based on the current process.
* **Personalities.** ELF64, PE32+, Mach-O 64 and DEX each have a loader. Foreign
  code executes with user/supervisor page bits in ring 3; the kernel never maps
  itself user-accessible.
* **Filesystem.** A ramfs populated from an embedded ustar initrd; streams unify
  files, pipes, the console and a null sink.
* **DEX VM.** A real DEX parser (header, string/type/proto/field/method tables,
  class_data, code items) and a Dalvik interpreter for integer arithmetic,
  branches, method calls and `System.out.println`.

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Compatibility, honestly

[The matrix](docs/COMPATIBILITY.md) distinguishes **runs**, **runs a subset**
and **inspects**. In short:

* **Linux** — static ELF64 x86_64 programs using the implemented syscall subset
  run natively in ring 3. Dynamically linked binaries (PT_INTERP) are rejected,
  not emulated.
* **Windows** — PE32+ x86_64 console programs importing the implemented kernel32
  subset (`GetStdHandle`, `WriteFile`, `ExitProcess`, ...) run. Real Windows
  applications need ntdll/kernel32/user32 and DLL loading, which do not exist yet.
* **macOS** — Mach-O x86_64 programs using raw BSD syscalls run. dyld, Objective-C
  and Cocoa do not exist here.
* **iOS** — ARM64 Mach-O app binaries are recognised and classified, but not
  executed: there is no ARM64 execution mode and no UIKit. This is inspection,
  not compatibility.
* **Android** — APKs with stored `classes.dex` run through the DEX VM subset
  (no JNI, no native libraries, no Android framework UI).
* **Samsung** — Samsung phones run Android, so the APK path applies. Tizen
  TPK/WGT packages are inspected, not executed.
* **Packages** — `.deb` and `.rpm` are identified and described; they are not
  installed.

This is a small, readable system that demonstrates the *architecture* of
cross-format compatibility. It is not a drop-in replacement for the operating
systems named above, and [docs/DESIGN.md](docs/DESIGN.md) says exactly where it
wins and where it does not.

## Repository map

```
kernel/          the kernel and shell
  boot32.S       32-bit Multiboot stage 1 -> long mode
  boot64.S       64-bit entry, GDT load, BSS, halt
  isr.S          ISR stubs, syscall entry, user entry, context save/land
  arch.c         GDT/TSS, IDT, PIC/PIT, exception dispatch, reboot
  mm.c           frame allocator + kernel heap
  proc.c         address spaces, ring-3 entry, processes, faults
  elf.c pe.c macho.c dex.c   personalities
  syscall.c win32.c          syscall dispatch and Win32 shim
  fs.c           ramfs, initrd unpacking, streams and pipes
  shell.c        conch
  selftest.c     in-kernel test suite
  compat.c       format identification and the compatibility matrix
user/            freestanding Linux-ABI test programs
tools/           mkpe.py, mkmacho.py, mkdex.py, mkinitrd.py
initrd/          files baked into the ramfs
scripts/         qemu.sh, test.sh
docs/            architecture, compatibility, design, shell, demo transcript
```

## Design goals

1. **One kernel, many ABIs.** Compatibility is a property of the process
   personality, not of a second kernel or a user-space emulator.
2. **Small and legible.** The whole image is under 160 KiB and boots in
   milliseconds; every subsystem fits in a file you can read in one sitting.
3. **Fail soft.** A bad foreign binary must never take the machine down: faults
   become exit status 139, not a panic.
4. **No pretend.** Anything not implemented returns `-ENOSYS` and is reported;
   the `compat` and `file` commands tell the truth about what will run.

## Roadmap

The honest gaps, in rough priority order: a block device and a real filesystem,
ELF dynamic linking, a PE DLL loader, ARM64 execution for iOS/Android native
code, SMP, networking, a graphics stack, per-process page tables, and a
capability-based security model. None of these are claimed today.
