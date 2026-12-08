# Spiral OS

**A compatibility-first operating system: one small 64-bit kernel, one native
shell, and a set of personality layers that run foreign binaries in ring 3.**

The measured hardware baseline and the Windows comparison are in
[docs/BASELINE.md](docs/BASELINE.md); the 32-section roadmap is in
[docs/IMPROVEMENTS.md](docs/IMPROVEMENTS.md).

Spiral OS is written from scratch: its own Multiboot stage 1, long-mode entry,
GDT/TSS, IDT, interrupt controllers, page-table management, heap, ramfs, system
call entry, process isolation, four binary personalities, a windowed desktop,
persistent disk storage, an application registry and a shell. There is
no Linux kernel, no Windows NT executive and no XNU underneath. An independent
aarch64 bring-up lives in `arm64/` (see [docs/ARM64.md](docs/ARM64.md)) and
shares neither the x86_64 boot path nor its application layers. The Linux ELF
test payloads are built from `user/hello.c` and `user/fault.c`; the PE, Mach-O
and DEX demos are synthesized by `tools/mkpe.py`, `tools/mkmacho.py` and
`tools/mkdex.py`.

```
spiral-vm: build/spiral.elf, 256 MiB, entry 001100e0, Multiboot 2 at 00007000
[ .. ] no network adapter (e1000 or rtl8139)
[ ok ] ps/2: keyboard, ps2-mouse (id 0, 8042 cfg 03->03, irq mask f8/ef)
[ ok ] usb: xHCI 1.0, 2 port(s), 2 HID device(s): 1 keyboard, 1 mouse
[ ok ] multiboot2 -> long mode, paging, NX, 4-level tables
[ ok ] gdt + tss, idt 256 vectors, pic, pit 1000 Hz
[ ok ] cpu: x86_64 processor
[ ok ] heap 24290 KiB, frames 2048 x 4 KiB
[ ok ] initrd 215040 bytes -> ramfs, 28 files
[ .. ] no disk: ramfs only, /home is volatile
[ ok ] platform multiboot2 firmware, loader spiral-vm, 255 MiB, ACPI present, PCI 4 devices
[ ok ] personalities: linux-elf, android-dex, windows-pe, darwin-macho
[ ok ] applications: 5 installed under /apps, 5 built in
[ ok ] sections: console fs storage network input graphics shell desktop personas
[ ok ] desktop: 1024x768x32 bochs-vbe, mouse + keyboard + touch
[ ok ] conch shell ready, boot complete at 167 ms
[ ok ] baseline 8/8 required targets met (167 ms, 255 MiB RAM, multiboot2 firmware)
```

## Is this a Linux distribution?

No. There is no Linux, BSD, XNU or Android source in the tree, and the image
links no libc: `readelf -d build/spiral.elf` reports no dynamic section and
`nm -u build/spiral.elf` lists no undefined symbols. The boot path and runtime
are all in this repository:

* `kernel/boot32.S`, `kernel/boot64.S` — Spiral's own Multiboot 1+2 stage 1,
  page-table setup and long-mode entry (no GRUB or Linux boot code in the
  image; any Multiboot loader can start it, and QEMU/GRUB are both tested)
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
Python 3 for the payload generators, and **spiral-vm**, this repository's own
KVM loader/VMM (`tools/spiral-vm.c`), as the default test machine. QEMU is
used only where spiral-vm has no equivalent device model yet: the e1000/RTL8139
NIC tests, AHCI/NVMe persistence, the ISO/UEFI boot test and the graphical
window. The image is a Multiboot 1+2 ELF, not a boot sector: any compliant
loader (spiral-vm, QEMU's `-kernel`, GRUB BIOS or GRUB UEFI) enters the 32-bit
stage 1, which builds the page tables and enters the 64-bit kernel. The image
does not depend on QEMU: it uses ACPI, PCI (legacy or ECAM) and IDE/AHCI/NVMe
through their standard interfaces, and reports missing hardware instead of
faking it. `make iso` builds a hybrid BIOS/UEFI ISO with `scripts/mkiso.sh`; `make test-iso`
boots `build/spiral.iso` under BIOS and UEFI/OVMF, and the `Release ISO`
workflow copies it to `spiral-os-<version>.iso` and boot-tests both paths from
CD-ROM. The
measured hardware baseline and the Windows comparison are in
[docs/BASELINE.md](docs/BASELINE.md); the 32-section roadmap is in
[docs/IMPROVEMENTS.md](docs/IMPROVEMENTS.md). The live image carries a bootable
installer: `install 0 yes` writes GPT, spiralfs, the tree copy *and* the whole
boot chain (stage 1, menu, shim, kernel) and verifies it, while
`install 0 dual yes` keeps the existing partitions and MBR and adds a second
menu entry for the previous bootloader. See [docs/INSTALL.md](docs/INSTALL.md).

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

When a linear framebuffer is available (a Multiboot one, or Bochs VBE on
spiral-vm's display / QEMU's stdvga) the kernel hands the screen to a window
manager: a 40 px
bottom taskbar, eight overlapping windows (Terminal, Files, Editor, System,
Sections, Network, Browser, Settings), an application launcher, movable,
resizable, maximisable and minimisable windows, toasts and an on-screen
keyboard. The terminal still mirrors every line to COM1. It runs at 1024x768x32, has no back buffer, paints only dirty
rectangles, skips windows outside the damaged area, and updates terminal text
one row at a time. A thousand idle presents produce zero frames.

* **Windows.** Drag a title bar to move a window; double-click it to maximise
  or restore. Every window resizes from all eight edges and corners, with a
  visible bottom-right grip and an 8 px grab band; a dragged maximised window
  restores under the pointer, and drag-to-edge snaps to half or full screen.
  The title buttons minimise, maximise and close, and hover highlights the one
  under the pointer. Clicking any window raises and focuses it, and the
  keyboard follows that focus (`F2`–`F9` open Terminal, Sections, System,
  Files, Editor, Network, Browser and Settings).
* **Launcher and apps.** `APPS` opens a searchable tile grid containing the
  eight built-ins and every installed package (up to 32). The card shows 16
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
* **Network and Browser.** Intel 82540EM (e1000) and RTL8139 drivers with one IPv4 stack (ARP, ICMP,
  UDP, TCP, DHCP, DNS, HTTP) and an IPv6 stack (link-local addresses,
  ICMPv6 echo, neighbour discovery, router solicitation and advertisements,
  SLAAC global addresses, UDP6 and `::1`) run entirely by polling from idle time.
  `ipv6 status`, `ipv6 ping` and `ping6` expose it; `make test-net` uses
  QEMU's user-network IPv6 router, and the self-test also uses a synthetic
  external L2 peer. The WiFi MAC builds and parses real
  802.11 management/data frames (probe, auth, association, data + FCS), and
  the ivshmem PCI test radio does (spiral-vm `--ivshmem`, or QEMU's
  `ivshmem-plain`); it carries them to a host peer; the
  in-kernel radio is the no-peer fallback. The PSK is a control-plane string
  comparison, not WPA2, and there is still no hardware Wi-Fi driver or
  IP-over-WiFi path. The
  Network window shows the adapter, address, gateway/DNS, traffic and open
  sockets, and edits all of them: renew DHCP, set a static address/prefix and
  gateway, set the resolver, toggle inbound, outbound and ICMP policy (the full
  first-match rule table is edited with `fw`), ping a host,
  start/stop the file server and see its hit count. The machine can reach its
  own address and `127.0.0.1` through a loopback path, so the Browser can open
  the server it ships with and local programs can use local services. The same
  stack backs the Linux socket ABI (`socket`, `connect`, `accept`, `bind`,
  `listen`, `sendto`, `recvfrom`, `getsockname`, `getpeername`, `shutdown`).
  Files can rename a file and uninstall a package from `/apps`; System offers
  `Restart` and `Power off`. IPv6 TCP is client-only (no listening sockets);
  DHCPv6, upstream routing, HTTP/2, raw sockets and a DHCP server are **not**
  implemented; the IPv6
  link-local/SLAAC, ICMPv6, ND and UDP6 path is a tested foundation, not a
  full upstream stack.
* **Browser engine and TLS.** The Browser is a graphical engine, not a text
  formatter. `kernel/dom.c` builds a real tree from HTML (implied and
  self-closing tags, entities, raw-text elements, bounded depth/arena),
  `kernel/css.c` parses stylesheets and the user-agent sheet, matches
  type/class/id/attribute/descendant/child selectors, orders the cascade by
  importance, specificity and source order, resolves em/percent lengths and
  media queries, and `kernel/layout.c` builds the box tree: block and inline
  flow with word wrapping and line boxes, inline-block, flex rows/columns,
  a basic grid, tables, forms, images, borders/padding/margins, `position`
  offsets, painting, hit-testing and find. Pages are laid out in a scrollable
  viewport, reflowed on resize and zoom (100/200/300 %).
  `kernel/image.c` decodes PNG (all filters and bit depths, palette, tRNS),
  GIF (including interlaced), BMP and baseline JPEG; `image_inflate_zlib`
  also serves `Content-Encoding: gzip`/`deflate`. The browser keeps three
  tabs, 64 history entries, 32 bookmarks, an in-memory cookie jar and a
  downloads list, follows up to five redirects, submits GET forms, strips
  scripts, and loads same-origin stylesheets and images.
  `kernel/tls.c` and `kernel/x509.c` add HTTPS: a TLS 1.3 client
  (X25519/P-256 ECDHE, AES-128/256-GCM and ChaCha20-Poly1305, the RFC 8448
  key schedule, certificate verification) with a TLS 1.2 ECDHE fallback,
  SNI, `http/1.1` ALPN, full chain and hostname checks against 120 roots
  generated from the system CA bundle by `tools/mkroots.py`, and fail-closed
  handling of bad records, chains or names. A small JavaScript engine is built
  into the kernel and self-tested, but the browser does not run page scripts
  yet; HTTP/2, POST, proxy, font loading and OCSP/CRL checking are also
  missing, and a page still
  blocks the cooperative UI while it is fetched.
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
* **Mouse, keyboard and touch.** The hardware path on a modern machine is
  USB HID behind an xHCI controller: the driver enumerates root ports, reads
  boot-protocol keyboard and mouse reports over interrupt-IN endpoints, and
  feeds the same event queue as the legacy paths. PS/2 keyboard and
  IntelliMouse (wheel) remain supported as the 8042 fallback, with the 1 kHz
  timer draining pending bytes so a mouse packet cannot block the keyboard.
  An absolute digitizer on COM2 speaks `T <x> <y> <state> [pressure]`; a tap
  clicks, a drag moves, a long press (>700 ms) emits a right click, and
  `F1`/`Kbd` opens the on-screen QWERTY keyboard. Settings (`SET` or `F9`)
  switches the touch panel off and on manually, remembers the choice in
  `/home/user/.config/desktop.conf`, and can also toggle snapping and reset
  the window layout.
* **Soft reboot.** Nine restartable sections — `console`, `fs`, `storage`,
  `network`, `input`, `graphics`, `shell`, `desktop`, `personas` — each have
  the same `start()` the boot used. `softboot <section>` restarts one while
  everything else runs; `softboot rolling` bounces all nine. `core` is listed but not
  restartable and says so.

Measured on QEMU 8.2.2 with five windows open: a full 1024x768 repaint is
23.1 ms, a 180x60 dirty rectangle 1.18 ms, and 1000 idle presents 0 frames. The
kernel heap is fixed at 24 MiB so a page document, TLS records and decoded
images fit without per-page allocation, and frame allocation is fixed at 8 MiB;
outside those transient objects the kernel, shell, desktop, terminal grid and
editor use a few hundred KiB. Disk
persistence, the editor's save toast, taskbar/launcher hit tests, minimising
and restoring from the taskbar, and a Windows PE package installed through
`app install` were exercised across reboots; `make test` now runs on spiral-vm
and reports 97/97 checks in 150-200 ms of boot (including the kernel's own
W^X page permissions, SMEP, entropy quality, address-space reclamation, the
ACPI processor list, the ticket spinlock, stack canaries and the kernel-thread
wait queue), and
`make test-net` (e1000) / `make test-net-rtl` (RTL8139) exercise DHCP, ping,
outbound HTTP, the Linux socket ABI and the inbound HTTP server in one boot.
The exact procedures and the things **not** verified (real VNC input, real touch
or ATA hardware, power loss) are listed in [docs/DESKTOP.md](docs/DESKTOP.md).

## Build and run

Requirements: `gcc`, `ld`, `objcopy`, GNU `make`, `python3`, a Linux host with
`/dev/kvm` for spiral-vm, and `grub-mkimage`/`grub-mkstandalone`
(`grub-pc-bin`, `grub-efi-amd64-bin`), `xorriso` and `mtools` for `make iso`.
QEMU is only needed for `make test-iso`/`test-fwcfg` and the e1000, storage and
GUI tests; `make test-iso` also needs OVMF (`ovmf`). If `/dev/kvm` is not
usable (for example a CI runner without nested virtualization), `make test` and
`make test-wifi` fall back to QEMU automatically; `SPIRAL_MACHINE=qemu` forces
that path, and `SPIRAL_MACHINE=spiral-vm` forces KVM.
No cross-compiler is needed for the x86_64 build: stage 1 is built with `-m32`,
the kernel with the host's `-m64`. The arm64 bring-up described below does need
an aarch64 cross compiler and `qemu-system-aarch64`. The build pins `-march=x86-64 -mtune=generic` for the kernel and
the user binaries, and `make test`/`make test-smp` reject the non-baseline
families a higher `-march` can introduce (BMI, ABM, POPCNT, MOVBE, AVX, AMX,
...) in the kernel and every user binary, so a newer host compiler cannot
silently raise the CPU the image needs. The check is a denylist of known
families, not a proof, but it catches what a compiler target emits.

```sh
make            # build build/spiral.elf
make vmm        # build build/spiral-vm (the first-party KVM loader)
make run        # boot on spiral-vm, serial console on stdio (Ctrl-A X to quit)
make iso        # hybrid BIOS/UEFI ISO through scripts/mkiso.sh
make test-iso   # boot that ISO under BIOS and UEFI/OVMF (QEMU)
make gui        # boot it with a graphical window (VNC, SDL, GTK, Cocoa...; QEMU)
make disk       # create spiral-disk.img (32 MiB, once; survives make clean)
make run-disk   # spiral-vm with the persistent IDE disk
make gui-disk   # graphical desktop with the persistent disk (QEMU)
make run-disk APPS_TAR=/host/apps.tar   # plus a host app inbox (QEMU fw_cfg)
make test       # build with the in-kernel self-test and run on spiral-vm
make test-nic   # the same self-test with an e1000 (QEMU), IPv6 link-local
make test-wifi  # 802.11 frames over the ivshmem radio (spiral-vm --ivshmem)
make test-storage # boot twice on a fresh disk: deep path + deletion survival
make test-restore # a validating but failing snapshot must not damage the tree
make test-net     # DHCP, IPv4/IPv6 ping, HTTP in/out and sockets in one boot
make test-net-rtl # the same network suite on the RTL8139 backend
make test-fwcfg   # publish a tar through fw_cfg and read it in the guest
make clean
```

Pushing a `v*` tag (or running the `Release ISO` workflow by hand) runs the
base/802.11 self-tests plus the network/IPv6 test, builds the bootable ISO,
boots it from CD-ROM in QEMU, and attaches it to a GitHub release. A push to `main` builds the version in `kernel/include/version.h` and
publishes it as `spiral v<version> iso`, creating its tag if needed; bump
`SPIRAL_VERSION` before pushing so an existing release is never overwritten.
A later push whose version is already released still builds and boot-tests
the ISO, but skips the upload instead of replacing the release; only a
hand-run workflow fails when its named tag points at another commit. The tag
lookup fails the job if `origin` cannot be read, and a tag parked on another
commit without a release is reported and skipped rather than guessed at.
The pre-versioned rolling release is kept as `spiral v0.1.0 iso`. To boot a
published image:

```sh
qemu-system-x86_64 -cdrom spiral-os-<version>-x86_64.iso -m 256M
```

Release assets name their architecture: this x86_64 build is
`spiral-os-<version>-x86_64.iso`. The v1.1.0-v1.1.5 assets were renamed to
that form; earlier releases keep their original names. The arm64 bring-up
builds `build-arm64/spiral-os-<version>-arm64.img`; the `ARM64 bring-up`
workflow boots and self-tests it, then publishes it as a separate
`arm64-v<version>` pre-release on a successful main push. It is not attached to
the x86_64 v1.1.x releases, and there is no placeholder arm64 asset on v1.1.x.

### Container image

The `Dockerfile` packages the same toolchain and a prebuilt ISO, published to
the GitHub Container Registry by `.github/workflows/docker-image.yml` on every
push to `main` and on every `v*` tag:

```sh
IMG=ghcr.io/bowslicegames/spiral-streamlined-processing-interface-for-runtime-and-libraries:latest

docker run --rm -v "$PWD/out:/out" "$IMG"          # rebuild the ISO -> out/spiral-os-<version>.iso
docker run --rm -it "$IMG" run                      # serial console, QEMU (TCG)
docker run --rm --device /dev/kvm "$IMG" test       # self-test (QEMU without KVM)
```

The default command (`build`) runs `make iso` in `/spiral` and copies the ISO to
`/out` and to `/spiral/spiral-os-<version>.iso`; `test` runs `scripts/test.sh`
(KVM when `/dev/kvm` was passed, QEMU otherwise); `run` boots the ISO's serial
console; `shell` opens a shell in the source tree. The workflow builds the
image, rebuilds the ISO inside the container, and checks the ISO before pushing
any tag, so an image whose sources no longer build is never published.

`make test` boots a self-test image that exercises the heap, frame allocator,
initrd, shell pipelines/redirection/globbing/variables, input redirection, each personality,
binary identification, the compatibility matrix, the restartable-section
registry (single restart, rolling restart, shell survival) and the desktop,
then reports:

```
SELFTEST: PASS 97/97
selftest: PASS
```

With more than one vCPU the suite adds the AP work check and reports 98/98;
`make test-smp` runs that configuration.

`build/spiral.elf` is a 32-bit Multiboot 1 ELF that carries the 64-bit kernel
as an embedded blob, so it is not a Linux `bzImage`: whatever loads it must be
a Multiboot loader that enters the 32-bit stage 1, which then switches to long
mode. spiral-vm, QEMU's `-kernel` and GRUB are those loaders: `make run` and
`make test` use spiral-vm, `make gui` and the ISO tests use QEMU/GRUB, and
`scripts/mkiso.sh` packs
the same ELF into a bootable ISO with BIOS and UEFI El Torito entries, and
`make test-iso` / the `Release ISO` workflow boot-test both from CD-ROM.

## Quick run

Fork this project and open it in a github codespace. Then run the command below and a notification will come up saying “your service is running on port …” click on that and then it will open a web preview from which you select vnc.html and then click connect. It will then show your temporary spiral os test

```
sudo apt update && sudo apt install -y gcc-multilib grub-pc-bin grub-efi-amd64-bin xorriso mtools qemu-system-x86 novnc websockify && make && make iso && qemu-system-x86_64 -cdrom build/spiral.iso -m 256M -vnc :1 -daemonize && websockify --web=/usr/share/novnc/ 0.0.0.0:6085 127.0.0.1:5901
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
filesystem driver. This optional path is compiled only into an `APPS_TAR`
build (which uses `build-fwcfg/`); a normal image contains no fw_cfg code:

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

## arm64 bring-up

The repository also carries an experimental aarch64 kernel in `arm64/`, separate
from the x86_64 kernel described above. It is a boot-path bring-up, not a second
desktop: it reaches a serial shell on QEMU's `virt` machine and stops at the
boundary of platform and application support. The full status, memory map and
gaps are in [docs/ARM64.md](docs/ARM64.md).

```sh
make arm64        # build-arm64/spiral-os-<version>-arm64.img
make arm64-run    # boot it on QEMU virt, serial console on stdio
make test-arm64   # boot, run the self-tests, type commands, PSCI poweroff
```

It needs an `aarch64-none-elf-` or `aarch64-linux-gnu-` cross toolchain and
`qemu-system-aarch64`; QEMU is pinned to `-M virt,gic-version=2` because the
bring-up drives GICv2. The image is a raw arm64 Linux `Image`: a 64-byte header
with `text_offset 0x80000` and a branch to `_start` at `0x40080040`.

What works today: EL2-to-EL1 entry, BSS and stack setup, PL011 console, flat
device tree discovery, a 39-bit identity MMU with kernel text R-X and rodata/
data NX, GICv2, the ARM generic timer at 100 Hz, PSCI `SYSTEM_OFF`/
`SYSTEM_RESET`, exception vectors with BRK recovery, and a small shell. What
does not exist yet: SMP, GICv3, UEFI/ACPI boot, block/network/USB, filesystems,
user mode or an ELF loader, graphics and the desktop, and any application
compatibility. The x86_64 kernel and its personalities are unchanged.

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
  but not executed: the separate arm64 bring-up boots a kernel, not iOS apps,
  and there is no ARM64 application loader or UIKit. This is inspection, not
  compatibility.
* **Android** — APKs with stored `classes.dex` run through the DEX VM subset
  (no JNI, no native libraries, no Android framework UI).
* **Samsung** — Samsung phones run Android, so the APK path applies. Tizen
  TPK/WGT packages are inspected, not executed.
* **Packages** — `.deb` and `.rpm` are identified and described but not
  installed. `app install` handles Spiral's own package directory: it copies a
  runnable binary into `/apps/<slug>`, records its format and runner, and persists it; there is no dependency resolution. In an `APPS_TAR` build
  only, a host tar published with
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
  fwcfg.c        optional QEMU fw_cfg inbox (APPS_TAR builds only)
  store.c        two-slot CRC32 snapshot store over ATA
  apps.c         /apps registry, install/remove/run, package manifests
  shell.c        conch
  input.c        PS/2 keyboard/mouse, USB HID glue, COM2 touch, event queue
  xhci.c         xHCI 1.0 host controller and USB HID boot devices
  gfx.c          framebuffer probe, primitives, 8x8 text, pointer saves
  desktop.c      window manager, launcher, Files, Editor, taskbar, OSK
  subsys.c       restartable sections and the soft-reboot engine
  font8x8.c      public-domain 8x8 VGA glyphs
  selftest.c     in-kernel test suite
  compat.c       format identification and the compatibility matrix
arm64/           independent aarch64 bring-up (QEMU virt, PL011, GICv2, PSCI)
user/            freestanding Linux-ABI test programs
tools/           spiral-vm.c, mkpe.py, mkmacho.py, mkdex.py, mkios.py, mkinitrd.py,
                 mkarm64img.py
initrd/          files baked into the ramfs, including apps/*/app.conf
scripts/         qemu.sh, test.sh, arm64-qemu.sh, arm64-test.sh
docs/            architecture, arm64, compatibility, design, desktop, shell, demo transcript
```

## Design goals

1. **One kernel, many ABIs.** Compatibility is a property of the process
   personality, not of a second kernel or a user-space emulator.
2. **Small and legible.** The whole image is under 1 MiB and boots in
   milliseconds; every subsystem fits in a file you can read in one sitting.
   Fixed allocators cap the runtime at 24 MiB of heap, 8 MiB of frames and a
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

The honest gaps, in rough priority order: browser integration for the
JavaScript engine, mounting the journalled filesystem as the system root and
supporting multiple disks, ELF
dynamic linking, a PE DLL loader, an ARM64 application loader for iOS/Android
native code (the separate arm64 kernel is a platform bring-up), per-CPU
process scheduling (APs start, take IPIs and run queued work; processes
still run on the bootstrap CPU), a real Wi-Fi radio driver, audio, a bootloader
installer/OS-update path, upstream IPv6 routing and DHCPv6, a graphics stack (GPU acceleration and mode setting
beyond Bochs VBE), and a capability-based security model. None of these are
claimed today.
