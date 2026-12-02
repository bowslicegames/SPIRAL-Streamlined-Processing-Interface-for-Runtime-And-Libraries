# Spiral OS

**A compatibility-first operating system: one small 64-bit kernel, one native
shell, and a set of personality layers that run foreign binaries in ring 3.**

Spiral OS is written from scratch: its own Multiboot stage 1, long-mode entry,
GDT/TSS, IDT, interrupt controllers, page-table management, heap, ramfs, system
call entry, process isolation, four binary personalities, a windowed desktop,
persistent disk storage, an application registry and a shell. There is
no Linux kernel, no Windows NT executive and no XNU underneath. The Linux ELF
test payloads are built from `user/hello.c` and `user/fault.c`; the PE, Mach-O
and DEX demos are synthesized by `tools/mkpe.py`, `tools/mkmacho.py` and
`tools/mkdex.py`.

```
image: build/spiral.elf (440300 bytes)
[ ok ] ps/2: keyboard, ps2-mouse+wheel (id 3, 8042 cfg 41->43, irq mask f8/ef)
[ ok ] multiboot1 -> long mode, paging, NX, 4-level tables
[ ok ] gdt + tss, idt 256 vectors, pic, pit 1000 Hz
[ ok ] cpu: QEMU Virtual CPU version 2.5+
[ ok ] heap 3988 KiB, frames 2048 x 4 KiB
[ ok ] initrd 81920 bytes -> ramfs, 19 files
[ .. ] no ATA disk: ramfs only, /home is volatile
[ ok ] personalities: linux-elf, android-dex, windows-pe, darwin-macho
[ ok ] applications: 5 installed under /apps, 5 built in
[ ok ] sections: console fs storage input graphics shell desktop personas
[ ok ] desktop: 1024x768x32 bochs-vbe, mouse + keyboard + touch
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

## Desktop, input and persistent storage

When a linear framebuffer is available (a Multiboot one, or QEMU's stdvga
through Bochs VBE) the kernel hands the screen to a window manager: a 40 px
bottom taskbar, seven overlapping windows (Terminal, Files, Editor, System,
Sections, Network, Browser), an application launcher, movable/maximisable/
minimisable windows, toasts and an on-screen keyboard. The terminal still mirrors every line to
COM1. It runs at 1024x768x32, has no back buffer, paints only dirty
rectangles, skips windows outside the damaged area, and updates terminal text
one row at a time. A thousand idle presents produce zero frames.

* **Windows.** Drag a title bar to move a window; double-click it to maximise
  or restore. The title buttons minimise, maximise and close. Clicking any
  window raises and focuses it, and the keyboard follows that focus (`F2`–`F8`
  open Terminal, Sections, System, Files, Editor, Network and Browser).
* **Launcher and apps.** `APPS` opens a searchable tile grid containing the
  seven built-ins and every installed package (up to 32). The card shows 16
  tiles at 1024x768 and pages with the arrow keys; the footer shows the visible
  range. `RUN` means the package can be executed here, `INFO` means catalogued
  only; clicking a runnable tile runs it. See
  [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md).
* **Files and Editor.** Files starts in `/home/user`, sorts directories first,
  navigates with Up/Home/New, runs executable files and opens text in the
  editor. Its second row creates folders, deletes the selected item and
  installs an app bundle, so package management does not need the shell. The
  editor loads up to 16 KiB, saves with `Ctrl+S`, and reports whether the save
  reached the disk.
* **Network and Browser.** An e1000 driver with an IPv4 stack (ARP, ICMP,
  UDP, TCP, DHCP, DNS, HTTP) and an IPv6 foundation (link-local addresses,
  ICMPv6 echo, neighbour discovery, UDP6 and `::1`) run entirely by polling
  from idle time. `ipv6 status`, `ipv6 ping` and `ping6` expose the new stack.
  The WiFi control plane supports scan, WPA2/open association, disconnect and
  status over a deterministic test radio; QEMU has no 802.11 device, so no
  wireless frames or IP-over-WiFi path is claimed. The
  Network window shows the adapter, address, gateway/DNS, traffic and open
  sockets, and edits all of them: renew DHCP, set a static address/prefix and
  gateway, set the resolver, toggle the inbound, outbound and ICMP firewall, ping a host,
  start/stop the file server and see its hit count. The Browser window fetches
  `http://` pages, renders them as wrapped text with clickable links, keeps
  back/forward history and scrolls with the wheel. The machine can reach its
  own address and `127.0.0.1` through a loopback path, so the Browser can open
  the server it ships with and local programs can use local services. The same
  stack backs the Linux socket ABI (`socket`, `connect`, `accept`, `bind`,
  `listen`, `sendto`, `recvfrom`, `getsockname`, `getpeername`, `shutdown`).
  Files can rename a file and uninstall a package from `/apps`; System offers
  `Restart` and `Power off`. IPv6, HTTPS/TLS, raw sockets and a DHCP server are
  **not** implemented.
* **Persistent storage.** An ATA PIO driver (primary master, LBA28/48) backs a
  two-slot whole-tree snapshot store with header and payload CRC32s. The
  newest valid slot replaces the initrd tree at boot in one detached restore
  and is authoritative:
  files deleted before the snapshot stay deleted instead of reappearing from
  the initrd. The desktop commits 2.5 seconds after the last filesystem
  change; `Ctrl+S`, `app install` and the shell's `sync` commit immediately.
  If a file cannot be represented (over 4 MiB or a path beyond the snapshot
  limit), the commit fails loudly instead of publishing a snapshot that omits
  it; the store's addressable capacity is 4 GiB. A boot restore is transactional;
  a failed restore blocks writes until reboot rather than publishing a partial
  tree. With no disk the system boots
  normally and says `/home is volatile`. Details and the exact failure model
  are in [docs/DESKTOP.md](docs/DESKTOP.md).
* **Packages.** `app install FILE` copies a runnable ELF/PE/Mach-O/APK into
  `/apps/<slug>`, writes its manifest and commits the snapshot; `app list`,
  `app info`, `app run` and `app remove` manage it. To bring files in from the
  host, publish a tar with QEMU; its packages are installed at boot (see below). `.deb` and
  `.rpm` are still inspected, not installed, and ARM64 iOS/iPadOS apps are
  catalogued but not run.
* **Mouse, keyboard and touch.** PS/2 keyboard and IntelliMouse (wheel) on
  IRQ1/IRQ12 share one 8042 dispatcher, with the 1 kHz timer draining pending
  bytes so a mouse packet cannot block the keyboard. An absolute digitizer on
  COM2 speaks `T <x> <y> <state> [pressure]`; a tap clicks, a drag moves, a
  long press (>700 ms) emits a right click, and `F1`/`Kbd` opens the on-screen
  QWERTY keyboard.
* **Soft reboot.** Nine restartable sections — `console`, `fs`, `storage`,
  `network`, `input`, `graphics`, `shell`, `desktop`, `personas` — each have
  the same `start()` the boot used. `softboot <section>` restarts one while
  everything else runs; `softboot rolling` bounces all nine. `core` is listed but not
  restartable and says so.

Measured on QEMU 8.2.2 with five windows open: a full 1024x768 repaint is
23.1 ms, a 180x60 dirty rectangle 1.18 ms, and 1000 idle presents 0 frames. The
whole kernel, shell, desktop, terminal grid and editor use 260 KiB of kernel
heap (260 KiB peak) and four 4 KiB frames; the allocators are fixed at 4 MiB of
heap and 8 MiB of frames, so the machine's footprint is around 16 MiB. Disk
persistence, the editor's save toast, taskbar/launcher hit tests, minimising
and restoring from the taskbar, and a Windows PE package installed through
`app install` were exercised across reboots; `make test` reports 56/56 and
`make test-net` exercises DHCP, ping, outbound HTTP, the Linux socket ABI and
the inbound HTTP server in one boot. The
exact procedures and the things **not** verified (real VNC input, real touch
or ATA hardware, power loss) are listed in [docs/DESKTOP.md](docs/DESKTOP.md).

## Build and run

Requirements: `gcc`, `ld`, `objcopy`, GNU `make`, `python3`, and QEMU (`qemu-system-x86_64`).
No cross-compiler is needed: stage 1 is built with `-m32`, the kernel with the
host's `-m64`.

```sh
make            # build build/spiral.elf
make run        # boot it, serial console on stdio (Ctrl-A X to quit)
make gui        # boot it with a graphical window (VNC, SDL, GTK, Cocoa...)
make disk       # create spiral-disk.img (32 MiB, once; survives make clean)
make run-disk   # serial machine with the persistent disk
make gui-disk   # graphical desktop with the persistent disk
make run-disk APPS_TAR=/host/apps.tar   # plus a host app inbox
make test       # build with the in-kernel self-test and run headlessly
make test-storage # boot twice on a fresh disk: deep path + deletion survival
make test-restore # a validating but failing snapshot must not damage the tree
make test-net     # DHCP, ping, HTTP in/out and the socket ABI in one boot
make clean
```

Pushing a `v*` tag (or running the `Release ISO` workflow by hand) builds the
bootable ISO, boots it from CD-ROM in QEMU, and attaches it to a GitHub
release. A push to `main` builds the version in `kernel/include/kernel.h` and
publishes it as `spiral v<version> iso`, creating its tag if needed; bump
`SPIRAL_VERSION` before pushing so an existing release is never overwritten.
The pre-versioned rolling release is kept as `spiral v0.1.0 iso`. To boot a
published image:

```sh
qemu-system-x86_64 -cdrom spiral-os-<version>.iso -m 256M
```

`make test` boots a self-test image that exercises the heap, frame allocator,
initrd, shell pipelines/redirection/globbing/variables, input redirection, each personality,
binary identification, the compatibility matrix, the restartable-section
registry (single restart, rolling restart, shell survival) and the desktop,
then reports:

```
SELFTEST: PASS 56/56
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
`&&`/`||`/`;` lists, history, tab completion, and 55 builtins
(`ls`, `cat`, `grep`, `wc`, `tree`, `ps`, `mem`, `file`, `compat`, `run`,
`bench`, `selftest`, `softboot`, `desktop`, `sync`, `store`, `app`, ...). It also runs foreign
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
* **Filesystem and storage.** A ramfs populated from an embedded ustar initrd;
  streams unify files, pipes, the console and a null sink. A polled ATA PIO
  driver and a two-slot CRC32-checked snapshot store persist the tree, and the
  app registry installs runnable foreign binaries under `/apps`.
* **DEX VM.** A real DEX parser (header, string/type/proto/field/method tables,
  class_data, code items) and a Dalvik interpreter for integer arithmetic,
  branches, method calls and `System.out.println`.

### Bringing an app in from the host

QEMU's `fw_cfg` device carries a host tar into the guest without a host
filesystem driver:

```sh
tar -C /path/to/apps -cf /tmp/apps.tar hello.exe tool.elf
make run-disk APPS_TAR=/tmp/apps.tar
# the boot installs hello; at conch:
app run hello
```

The inbox is `/home/user/import`; each top-level regular file is passed to
`app install` at boot, so it appears in the desktop launcher immediately.
`app import` re-scans the inbox if you add files later. The blob is capped at 2 MiB. Installation is
a normal package install, so it commits the snapshot.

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
* **iOS / iPadOS** — ARM64 Mach-O app binaries are recognised and classified,
  but not executed: there is no ARM64 execution mode and no UIKit. This is
  inspection, not compatibility.
* **Android** — APKs with stored `classes.dex` run through the DEX VM subset
  (no JNI, no native libraries, no Android framework UI).
* **Samsung** — Samsung phones run Android, so the APK path applies. Tizen
  TPK/WGT packages are inspected, not executed.
* **Packages** — `.deb` and `.rpm` are identified and described but not
  installed. `app install` handles Spiral's own package directory: it copies a
  runnable binary into `/apps/<slug>`, records its format and runner, and
  persists it; there is no dependency resolution. A host tar published with
  `-fw_cfg name=opt/spiral/apps,file=apps.tar` is unpacked into
  `/home/user/import` at boot, and executable top-level files are installed
  automatically; `app import` re-scans the inbox.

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
  ata.c          polled ATA PIO driver (primary master, LBA28/48)
  fwcfg.c        QEMU fw_cfg host inbox -> /home/user/import
  store.c        two-slot CRC32 snapshot store over ATA
  apps.c         /apps registry, install/remove/run, package manifests
  shell.c        conch
  input.c        PS/2 keyboard/mouse, COM2 touch digitizer, event queue
  gfx.c          framebuffer probe, primitives, 8x8 text, pointer saves
  desktop.c      window manager, launcher, Files, Editor, taskbar, OSK
  subsys.c       restartable sections and the soft-reboot engine
  font8x8.c      public-domain 8x8 VGA glyphs
  selftest.c     in-kernel test suite
  compat.c       format identification and the compatibility matrix
user/            freestanding Linux-ABI test programs
tools/           mkpe.py, mkmacho.py, mkdex.py, mkios.py, mkinitrd.py
initrd/          files baked into the ramfs, including apps/*/app.conf
scripts/         qemu.sh, test.sh
docs/            architecture, compatibility, design, desktop, shell, demo transcript
```

## Design goals

1. **One kernel, many ABIs.** Compatibility is a property of the process
   personality, not of a second kernel or a user-space emulator.
2. **Small and legible.** The whole image is 440,300 bytes and boots in
   milliseconds; every subsystem fits in a file you can read in one sitting.
   Fixed allocators cap the runtime at 4 MiB of heap, 8 MiB of frames and a
   ~3 MiB framebuffer.
3. **Fail soft.** A bad foreign binary must never take the machine down: faults
   become exit status 139, not a panic.
4. **No pretend.** Anything not implemented returns `-ENOSYS` and is reported;
   the `compat` and `file` commands tell the truth about what will run.
5. **Restart in place.** A section can be bounced without resetting the
   machine, so rebuilding one subsystem does not cost the others their state;
   the rest of the system keeps running and the UI keeps painting. Package
   installation exists; OS update/rollback images do not.
6. **A quiet screen.** The compositor has no back buffer: it paints dirty
   rectangles only, the terminal updates one text row per change, and the
   pointer saves and restores the rectangle it covers. The only periodic work
   is the clock and status text at 1–2 Hz; idle presents are O(1) and produce
   no frame at all.

## Roadmap

The honest gaps, in rough priority order: a journaling filesystem with
partitions and multiple disks, ELF dynamic linking, a PE DLL loader, ARM64
execution for iOS/Android native code, SMP scheduling and threads,
HTTPS/TLS, IPv6, a graphics stack (GPU acceleration and mode setting beyond
Bochs VBE), and a capability-based security model. None of these are claimed
today.
