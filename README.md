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
image: build/spiral.elf (193988 bytes)
[ ok ] ps/2: keyboard, ps2-mouse+wheel (id 3, 8042 cfg 41->43, irq mask f8/ef)
[ ok ] multiboot1 -> long mode, paging, NX, 4-level tables
[ ok ] gdt + tss, idt 256 vectors, pic, pit 1000 Hz
[ ok ] cpu: QEMU Virtual CPU version 2.5+
[ ok ] heap 4032 KiB, frames 2048 x 4 KiB
[ ok ] initrd 51200 bytes -> ramfs, 11 files
[ ok ] personalities: linux-elf, android-dex, windows-pe, darwin-macho
[ ok ] sections: console fs input graphics shell desktop personas
[ ok ] desktop: 1024x768x32 bochs-vbe, mouse + keyboard + touch
[ ok ] conch shell ready, boot complete at 2 ms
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
Multiboot-capable loader such as GRUB works too: the `Release ISO` workflow
builds `spiral-os-<version>.iso` with `grub-mkrescue` and boot-tests it from
CD-ROM. It is a BIOS/CSM image (x86_64); there is no UEFI path and no
bare-metal installer.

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
  argv[0]=/bin/hello
  brk() = 0x0000000000403000
  mmap(4 KiB) = 0x0000000050000000 (writable)
  syscall ABI: int 0x80 and syscall both dispatch here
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

## Desktop, input and soft reboot

When a linear framebuffer is available (a Multiboot one, or QEMU's stdvga
through Bochs VBE) the kernel hands the screen to a small compositor: a panel
with the shell, a system monitor and a sections window, plus the conch
terminal in a window that still mirrors every line to COM1. It runs at
1024x768x32, has no back buffer, paints only dirty rectangles, and updates the
terminal one text row at a time. An idle desktop repaints only its clock and
status text, a few frames per second.

* **Mouse and keyboard.** PS/2 keyboard and IntelliMouse (wheel) on IRQ1 and
  IRQ12. Both interrupts feed one 8042 byte dispatcher, and the 1 kHz timer
  drains a pending byte, so an unread mouse packet can never block the
  keyboard. Typing always goes to the terminal, whichever window was clicked
  last.
* **Touchscreen.** An absolute digitizer on COM2 speaking
  `T <x> <y> <state> [pressure]`, with `x`/`y` scaled 0..32767 across the
  screen and `state` 1=down, 0=up, 2=move (`R` resets the digitizer). A tap
  clicks, a drag moves, a still long press (>700 ms) emits a right-button click
  (no context menu yet), and
  `F1` — or the `Kbd` panel button — opens an on-screen QWERTY keyboard for
  touch-only machines.
* **Soft reboot.** The kernel is split into restartable sections — `console`,
  `fs`, `input`, `graphics`, `shell`, `desktop`, `personas` — each with the
  same `start()` function the boot used. `softboot <section>` quiesces one
  section and starts it again while everything else keeps running;
  `softboot rolling` bounces all seven one at a time. Nothing resets, the PIT
  keeps ticking, and the compositor keeps painting between sections. `core`
  (paging, heap, PIC/PIT) is listed but not restartable, and says so.

Verified on QEMU 8.2.2 with a VNC display client: clicking the `input` row in
the sections window restarted it in about 0.3 ms (`softboot: input restarted
in 312 us`), and keyboard and mouse still worked afterwards; a rolling restart
brought all seven sections back without a machine reset; a COM2 tap on the
on-screen keyboard typed `q` into the terminal and a touch on its `Enter` key
submitted the line. The protocol, the section table and the exact test
procedure are in [docs/DESKTOP.md](docs/DESKTOP.md). There is no package or
update format yet: `softboot fs` re-imports the image the machine booted with.

## Build and run

Requirements: `gcc`, `ld`, `objcopy`, GNU `make`, `python3`, and QEMU (`qemu-system-x86_64`).
No cross-compiler is needed: stage 1 is built with `-m32`, the kernel with the
host's `-m64`.

```sh
make            # build build/spiral.elf
make run        # boot it, serial console on stdio (Ctrl-A X to quit)
make gui        # boot it with a graphical window (VNC, SDL, GTK, Cocoa...)
make test       # build with the in-kernel self-test and run headlessly
make clean
```

Pushing a `v*` tag (or running the `Release ISO` workflow by hand) builds the
bootable ISO, boots it from CD-ROM in QEMU, and attaches it to a GitHub
release; a push to `main` does the same and replaces the rolling `latest-iso`
release, whose asset is `spiral-os-latest.iso`. To boot a published image:

```sh
qemu-system-x86_64 -cdrom spiral-os-<version>.iso -m 256M
```

`make test` boots a self-test image that exercises the heap, frame allocator,
initrd, shell pipelines/redirection/globbing/variables, input redirection, each personality,
binary identification, the compatibility matrix, the restartable-section
registry (single restart, rolling restart, shell survival) and the desktop,
then reports:

```
SELFTEST: PASS 34/34
selftest: PASS
```

`build/spiral.elf` is a 32-bit Multiboot 1 ELF that carries the 64-bit kernel
as an embedded blob, so it is not a Linux `bzImage`: whatever loads it must be
a Multiboot loader that enters the 32-bit stage 1, which then switches to long
mode. QEMU's `-kernel` is one of those loaders, and `make run`/`make gui` use
it through `scripts/qemu.sh`; GRUB is the other, so `grub-mkrescue` (which
needs `xorriso` and `grub-pc-bin`) packs the same ELF into the bootable ISO
that the `Release ISO` workflow builds and boot-tests from CD-ROM.

## Quick run

Fork this project and open it in a github codespace. Then run the command below and a notification will come up saying “your service is running on port …” click on that and then it will open a web preview from which you select vnc.html and then click connect. It will then show your temporary spiral os test

```
sudo apt update && sudo apt install -y gcc-multilib grub-pc-bin xorriso mtools qemu-system-x86 novnc websockify && make && mkdir -p iso/boot/grub && cp build/spiral.elf iso/boot/ && printf 'set timeout=0\nmenuentry "Spiral OS" {\n multiboot /boot/spiral.elf\n boot\n}\n' > iso/boot/grub/grub.cfg && grub-mkrescue -o spiral.iso iso && qemu-system-x86_64 -cdrom spiral.iso -m 256M -vnc :1 -daemonize && websockify --web=/usr/share/novnc/ 0.0.0.0:6085 127.0.0.1:5901
```

## The shell: conch

A from-scratch shell with quoting, variables, globbing, pipelines, redirection,
`&&`/`||`/`;` lists, history, tab completion, and 48 builtins
(`ls`, `cat`, `grep`, `wc`, `tree`, `ps`, `mem`, `file`, `compat`, `run`,
`bench`, `selftest`, `softboot`, `desktop`, ...). It also runs foreign
executables directly:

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
  input.c        PS/2 keyboard/mouse, COM2 touch digitizer, event queue
  gfx.c          framebuffer probe, primitives, 8x8 text, pointer saves
  desktop.c      compositor, window manager, terminal window, sections UI
  subsys.c       restartable sections and the soft-reboot engine
  font8x8.c      public-domain 8x8 VGA glyphs
  selftest.c     in-kernel test suite
  compat.c       format identification and the compatibility matrix
user/            freestanding Linux-ABI test programs
tools/           mkpe.py, mkmacho.py, mkdex.py, mkinitrd.py
initrd/          files baked into the ramfs
scripts/         qemu.sh, test.sh
docs/            architecture, compatibility, design, desktop, shell, demo transcript
```

## Design goals

1. **One kernel, many ABIs.** Compatibility is a property of the process
   personality, not of a second kernel or a user-space emulator.
2. **Small and legible.** The whole image is just under 190 KiB (193,988
   bytes) and boots in milliseconds; every subsystem fits in a file you can
   read in one sitting.
3. **Fail soft.** A bad foreign binary must never take the machine down: faults
   become exit status 139, not a panic.
4. **No pretend.** Anything not implemented returns `-ENOSYS` and is reported;
   the `compat` and `file` commands tell the truth about what will run.
5. **Restart in place.** A section can be bounced without resetting the
   machine, so rebuilding one subsystem does not cost the others their state;
   the rest of the system keeps running and the UI keeps painting. (The
   package/update format that would drive this does not exist yet.)
6. **A quiet screen.** The compositor has no back buffer: it paints dirty
   rectangles only, the terminal updates one text row per change, and the
   pointer saves and restores the rectangle it covers. The only periodic work
   is the clock and status text at 1–2 Hz — never a full repaint.

## Roadmap

The honest gaps, in rough priority order: a block device and a real filesystem,
ELF dynamic linking, a PE DLL loader, ARM64 execution for iOS/Android native
code, SMP, networking, GPU acceleration and mode setting beyond Bochs VBE,
per-process page tables, and a capability-based security model. None of these
are claimed today.
