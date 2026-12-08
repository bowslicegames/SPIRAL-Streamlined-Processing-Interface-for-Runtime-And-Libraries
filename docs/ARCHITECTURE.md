# Spiral OS architecture

This document describes how the **x86_64** machine gets from a Multiboot
handoff to a ring-3 process running a Linux, Windows, Darwin or Android binary,
and back. The independent aarch64 kernel is not part of this boot chain; see
[ARM64.md](ARM64.md).

## 1. Boot chain

### Stage 1: `kernel/boot32.S` (32-bit, Multiboot 1 + 2)

Multiboot loaders (QEMU's `-kernel`, GRUB BIOS and GRUB UEFI) require a
32-bit entry, while the kernel is 64-bit. The image carries both Multiboot 1
and Multiboot 2 headers, so either family of loader can start it. The build
therefore produces a two-stage image:

1. `build/spiral.elf` is a 32-bit ELF linked at `0x00100000` containing
   `boot32.o` plus the 64-bit kernel as an embedded binary blob
   (`kernel64.bin`, linked at `0x01000000`).
2. `boot32.S` passes the Multiboot handoff registers through (`kmain` accepts
   `0x2BADB002` and `0x36D76289`), copies the blob to `0x01000000`,
   zeroes the bootstrap page tables, builds four-level page tables, sets
   `CR4.PAE`, `EFER.LME`/`EFER.NXE`, enables paging, loads a GDT with a 64-bit
   code segment, and far-jumps into long mode.

Page tables built here:

| Range | Mapping | Flags |
|---|---|---|
| `0x00000000`–`0x00400000` | identity, two 2 MiB pages | present, writable (VGA/BIOS) |
| `0x01000000`–`0x04000000` | identity, 2 MiB pages | present, writable (the 32-bit stores leave NX clear) |
| PML4[0] / PDPT[0] | `P`\|`RW`\|`US` | the user bit must be present at **every** level for ring-3 leaves |

The user bit on the intermediate tables is deliberate: x86-64 checks `U/S` at
each level, so a supervisor-only PML4 entry makes every leaf below it
supervisor-only no matter what the PTE says.

### Stage 2: `kernel/boot64.S`

Sets a 128 KiB stack, loads the GDT/TSS through `arch_load_gdt`, clears the BSS
(`__bss_start`..`__bss_end`), and calls `kmain`.

### `kmain` initialisation order

```
serial + console -> arch (GDT, IDT, PIC, PIT 1 kHz) -> mm (heap, frames)
-> proc (syscall MSRs, process table) -> fs (ramfs) -> initrd unpack
-> storage (ATA, snapshot load, /apps scan) -> input -> compat -> shell
```

Then either the self-test (`SPIRAL_SELFTEST`) or the `conch` prompt.

### Build target

The kernel and user binaries are compiled with `-march=x86-64 -mtune=generic`,
independent of the host CPU, and `scripts/check-isa.sh` (run by `make test` and
`make test-smp`) disassembles `kernel64.elf` and every user binary and rejects
the known non-baseline families a higher `-march` can introduce (BMI, ABM,
POPCNT, MOVBE, AVX, AMX, ...). It is a denylist, not a proof; `rdrand` and
`rdseed` are allowed because `arch.c` probes CPUID before using either. This
is part of the compatibility claim, not a tuning choice: a gcc that defaults
to x86-64-v3 must not silently produce an image that raises #UD on a baseline
x86-64 CPU (which is exactly what a CI run with gcc 15 did before the pin).

## 2. Memory

* **Kernel window.** The kernel is linked at `0x01000000`; the bootstrap
  identity map covers 16–64 MiB, which includes `.text`, `.data`, `.bss`, the
  4 MiB heap and the 8 MiB frame arena.
* **Frames.** `page_alloc`/`page_free` manage 2048 frames of 4 KiB (8 MiB) from
  a static arena with a bitmap. `page_alloc` zeroes frames; `page_free` panics
  on invalid or double frees.
* **Heap.** A 4 MiB first-fit allocator with coalescing, split, `kmalloc`,
  `kzalloc`, `krealloc`, `kfree`, plus `heap_selfcheck()`.
* **User address space.** Each process gets its own PML4, PDPT and low page
  directories; `user_space_create()` copies only the supervisor-only kernel
  identity and device windows, then loads a fresh CR3. `user_ensure(va, len,
  prot)` walks/creates the private levels, allocates frames, and records
  `(va, pa)` in `umaps[]`. `user_reset()` switches back to the kernel CR3,
  clears every recorded PTE, frees the frames, and releases the private page
  tables. No user mapping is inherited by the next process, and PTEs are
  compared with `PTE_ADDR_MASK` (`bits 12..51`) so the NX bit and permission
  flags are never mistaken for part of the frame address. User mappings are
  W^X: a request for write+execute is mapped read+execute.
* **Native addresses.** Programs keep the addresses they were linked for:
  `0x400000` for ELF/PE images, `0x7FFE0000`–`0x80000000` for the stack,
  `0x50000000` for `mmap`, `0x800000` for Win32 thunks. This is why unmodified
  static binaries work without relocation.

## 3. Interrupts and exceptions

* 256 IDT vectors. Vectors 0–31 are CPU exceptions, 32–47 the remapped PIC
  IRQs, 0x80 the legacy `int 0x80` syscall gate.
* Each stub pushes a normalised `(vector, error_code)` pair, then `isr_common`
  saves `rax..r15` into `regs_t`. IRQ handlers acknowledge the PIC; IRQ0 bumps
  the tick counter.
* Exceptions from ring 0 panic with a register dump. Exceptions from ring 3 are
  routed to `proc_user_fault`, which prints the persona, PID, signal-like cause,
  RIP and CR2, then returns to the shell with status 139 (SIGSEGV), 136
  (SIGFPE), 132 (SIGILL) or 131 (SIGTRAP).
* PIT runs at 1000 Hz; `arch_ticks_ms`, `arch_sleep_ms`, `date` and `uptime`
  use it.

## 4. System calls

`syscall_setup()` programs:

| MSR | Value |
|---|---|
| `STAR` | kernel CS `0x08`, kernel SS `0x10`, user CS `0x20`, user SS `0x18` |
| `LSTAR` | `syscall_entry` |
| `SFMASK` | `IF` and `DF` cleared on entry |
| `EFER.SCE` | enabled |

`syscall_entry` saves the user stack pointer, switches to a dedicated 16 KiB
kernel stack, and builds the same `regs_t` frame as an interrupt. `int 0x80`
uses its own stub and lands in the same `syscall_exec` dispatcher, so both
entry paths share one ABI implementation. `sysretq` returns to ring 3 with the
saved user stack and flags.

Dispatch is by persona:

```
proc_t.persona == PERSONA_LINUX   -> linux_syscall(frame)
                == PERSONA_DARWIN -> darwin_syscall(frame)
                == PERSONA_WINDOWS-> win32_syscall(id, args...)
                == PERSONA_ANDROID-> not applicable (DEX VM runs in-kernel)
```

## 5. Processes

```
proc_run(file, argc, argv, ...)
   identify_file() -> persona + loader
   proc_reset(); proc_alloc()            /* fresh address space in a free slot */
   loader maps the image, stack, thunks, cmdline; sets entry/user_rsp
   proc_t.tf = { rip=entry, rsp=user_rsp, cs/ss, rflags=IF }
   cpu_saveland(&kernel_return)         /* shell resumes here after the last exit */
   arch_resume(&tf) -> iretq -> ring 3
   ... IRQ0 at a ring-3 boundary ...
   proc_timer_tick(frame)
        save frame in current->tf; pick next READY; CR3 + TSS stack;
        return through next->tf
   ... another process runs ...
   fork: clone every user page, child tf.rax=0, child resumes after syscall
   wait4: save the parent's kernel continuation, run the child, wake
        the parent, reap the zombie and return its status
   proc_exit() / proc_user_fault()
        mark ZOMBIE; resume next READY, or cpu_longland(&kernel_return)
   proc_reset(); return the first process's exit code
```

Each process has a private 16 KiB kernel stack and saved `regs_t` frame. The
1 kHz timer switches only when it interrupted ring 3; a syscall keeps its own
kernel context until it returns. `fork` copies the current address space
page by page and gives the child a trap frame with `rax = 0`. Process exit or
fault releases that process's address space as soon as the next ready
process is active; the final process's space is released by `proc_reset()`
when the shell resumes.

There are 16 slots. Scheduling is priority-aware round-robin. Every AP in the
MADT is started through a real-mode trampoline that enters long mode, loads a
per-CPU GDT/TSS/stack, enables its local APIC and takes vector 0xF0 IPIs; the
APs then run jobs queued with `smp_queue_work` in their idle loop (an IPI wakes them from `hlt`), and every process still runs on the bootstrap CPU. `wait4` blocks (or returns 0 with
`WNOHANG`);
`ps` reports the process
table and the current process.

## 6. Personalities

### Linux ELF64 (`kernel/elf.c`)

* Validates `EI_CLASS == ELFCLASS64`, `EM_X86_64`, `ET_EXEC` (static PIE is
  rejected with a specific message).
* Rejects `PT_INTERP`: there is no dynamic linker yet, and pretending otherwise
  would fail later in confusing ways.
* Maps every `PT_LOAD` with `user_ensure`, copies `p_filesz`, zeroes `p_memsz`,
  applies R/W/X with NX for non-executable segments.
* Builds an `argc/argv/envp/auxv` layout on the user stack (SysV ABI), sets
  `brk` after the last segment, `mmap_next = 0x50000000`.
* Runs in ring 3; `syscall` and `int 0x80` are handled by `linux_syscall`.

### Windows PE32+ (`kernel/pe.c` + `kernel/win32.c`)

* Validates `MZ`, `PE\0\0`, machine `0x8664`, optional-header magic `0x20B`.
* Maps `SizeOfImage`, copies headers and sections, applies section
  characteristics.
* `rva_to_off()` translates every RVA through the section table (an RVA is not a
  file offset; getting this wrong was a real bug).
* Parses the import directory, resolves each name against the Win32 table, and
  writes a pointer to a **user-mode thunk** into the IAT.
* Thunks live at `0x800000`, one 32-byte stub per API:

  ```
  push rdi; mov rdi,rcx; mov rsi,rdx; mov rdx,r8; mov r10,r9
  mov eax,<api id>; syscall; pop rdi; ret
  ```

  so the kernel sees a normal `syscall` frame; `syscall_exec` routes it to
  `win32_syscall`.
* Implemented APIs: `ExitProcess`, `GetStdHandle`, `WriteFile`,
  `WriteConsoleA`, `GetCommandLineA`, `Sleep`, `GetTickCount64`, `GetLastError`,
  `SetLastError`, `VirtualAlloc`, `GetModuleHandleA`, `GetProcAddress`,
  `lstrlenA`.

### macOS / iOS Mach-O (`kernel/macho.c`)

* Validates `MH_MAGIC_64` / `CPU_TYPE_X86_64`, walks `LC_SEGMENT_64` and
  `LC_MAIN`.
* Maps segments at their `vmaddr`, zero-fills `vmsize > filesize`, applies
  protections.
* A minimal "dyld" sets up the stack and jumps to the entry; Darwin BSD
  syscalls (`exit`, `read`, `write`, `close`, `chdir`, `getpid`, `getuid`,
  `geteuid`, `getgid`, `getegid`, `access`) are dispatched by
  `darwin_syscall`.
* No Objective-C runtime, no dylibs, no Cocoa, and no ARM64 application
  execution. (The separate arm64 kernel is a platform bring-up, not a Mach-O
  runner; see [ARM64.md](ARM64.md).)

### Android DEX (`kernel/dex.c`)

Two layers:

1. **Container.** `find_classes_dex` accepts a bare `.dex` or scans a ZIP's
   local file headers for `classes.dex`. Only stored (method 0) entries are
   supported; a deflated entry produces a clear error instead of garbage.
2. **DEX VM.** Validates the `dex\n035\0` header (`header_size 0x70`,
   `endian_tag 0x12345678`, table bounds), walks `class_defs -> class_data` to
   map `method_idx -> code_off`, then interprets Dalvik bytecode:
   moves, const/4/16/high16, const-string(+jumbo), check-cast, monitor,
   goto/16/32, if-eq/ne/lt/ge/gt/le and if-*z, sget/sget-object, invoke-virtual/
   super/direct/static/interface (+`/range`), add/sub/mul/div/rem/and/or/xor/
   shl/shr/ushr in 3-address, 2-address, `/lit16` and `/lit8` forms, move-result,
   and returns.
   Registers are tagged (`int`, `string@index`, `System.out`); every register
   access is bounds-checked, calls are depth-limited, and a step budget stops
   runaway loops. `PrintStream.print/println` render strings and integers.

The `DEX` runner completes synchronously, so `proc_run` returns its exit code
without entering ring 3. This is documented rather than hidden: the VM *is* the
sandbox for this persona.

## 7. Filesystem and streams

* The initrd is a ustar archive embedded in the kernel image
  (`_binary_initrd_tar_start/_end`) and unpacked into a ramfs tree at boot.
* `fs_node` supports files and directories, create/unlink/truncate/read/write,
  path resolution relative to `cwd`, and a change counter used by autosave.
* `stream_t` abstracts files, pipes (64 KiB to start, growing to 4 MiB), the console, and null
  sinks. Builtins and processes write through streams, which is what makes
  `cmd > file`, `cmd | cmd` and captures in the self-test work uniformly.
* **Persistent store.** `block.c` gives the store one 512-byte-sector
  interface over whichever disk probed: `ata.c` (polled PIO, LBA28/LBA48),
  `ahci.c` (polled SATA with PRDT DMA) or `nvme.c` (polled queue pairs with
  PRP1 transfers and 4K-namespace read-modify-write). `block_primary()` picks
  the first usable disk, so the store does not assume a controller.
  `fwcfg.c` reads an optional host-published tar (QEMU's fw_cfg, when the
  test harness provides one) into `/home/user/import`; it is compiled only
  into an `APPS_TAR` build, and the normal boot never requires it.
  `store.c` keeps a 512-byte
  `SPIRALFS` superblock in sectors 0/1 and two independent snapshot slots from
  sector 16, each a stream of `RECR` records (type, path, length, bytes) ended
  by `END!`. A commit serialises the ramfs, writes the inactive slot, flushes,
  reads it back, checks the payload CRC32 and publishes a header with a new
  generation; boot validates both slots, builds the newest valid one in a
  detached tree and swaps it in only after every record succeeds. Later
  storage restarts apply in place and prune unseen nodes. `store_sync()` is
  called by `sync`, `Ctrl+S` in the editor and
  `app install`; the desktop autosaves 2.5 s after `fs_changes()` moves. A
  file over 4 MiB or a path beyond the snapshot limit makes the commit fail
  rather than publish an incomplete snapshot; capacity is capped at 4 GiB.
* **Apps.** `apps.c` scans `/apps/*/app.conf` at boot. `app install FILE`
  identifies the binary, copies it to `/apps/<slug>/`, writes the manifest and
  commits; `app run` hands the payload to `proc_run`, so the normal personality
  dispatch applies. `app import` applies the same path to files in
  `/home/user/import`. The registry holds 32 packages; there is no dependency
  or signature model.
* **Installer.** `installer.c` implements `install N yes` and
  `install N dual yes`. Both write the partitions (GPT for a whole disk, two
  appended MBR entries for dual boot), a spiralfs root, `/etc/install.conf`,
  and a complete boot chain in a raw boot partition: `bootmbr.S` (446 bytes,
  reads the header and loads stage 2), `bootmenu.S` (menu, unreal-mode chunked
  loader with per-segment checksums, and the chainload path that replays the
  saved MBR with the current table), `bootshim.S` (page tables, PAE, long
  mode) and the kernel image read from the running kernel's own memory, so the
  build cannot depend on its own output. The layout contract is
  `kernel/include/bootdisk.h`. The installer verifies the header, both segment
  descriptors and a clean spiralfs mount before it reports `install: bootable`,
  and `installer_selftest` runs whole-disk, dual-MBR and dual-GPT paths on RAM
  disks. `subsys.c` mounts the installed volume at boot when the live store
  cannot own a partitioned disk, and `install N ...` detaches the live store
  first (`store_detach`) so installing to the boot disk is not a dead end.
  `store_init` still refuses a disk that carries an MBR/GPT, so the live
  store's raw snapshot sectors can never overwrite an installed table.

## 8. Shell (`kernel/shell.c`)

Tokenizer (quotes, escapes, `$VAR`, `${VAR}`, `$?`, `$PWD`, `$0`, `$$`),
glob expansion (`*`, `?`) against the ramfs, pipeline construction, redirection
(`>`, `>>`, `<`), `;` / `&&` / `||` lists, aliases (recursion-limited), history
and line editing with completion. 55 builtins plus external execution through
`proc_run`. See [SHELL.md](SHELL.md).

## 9. Self-test

`kernel/selftest.c` runs 97 checks on one CPU (98 with application processors) in-kernel: heap integrity (48 allocations
with split/coalesce), frame allocator zeroing, initrd unpacking, per-process
address spaces and W^X, a ring-3 kernel read and RWX write that must fault,
shell echo, pipeline, redirection, globbing, `&&`, `||`, variables, each of
the four personalities, input redirection, fault isolation, binary
identification, the compatibility matrix, the help index, the app registry
(built-in manifests, inspect-only iOS, install/run/remove of a temporary
package), the store (header/payload CRC and generation), the soft-reboot
registry (single restart, rolling restart, shell survival through a restart),
the network stack's parsers and socket table, the desktop and its window
state, the desktop's own framebuffer/taskbar/Files/editor/launcher/on-screen-
keyboard checks, a preemptive fork pair that must interleave, a per-process
FS-base check, fork descriptor inheritance, SIMD-register switching, blocking
`wait4` with exit status, kernel W^X page permissions, SMEP, entropy quality,
`munmap`/address-space reclamation, kernel-thread slot reuse and wait-queue
join ordering, kernel stack canaries (a seeded global guard read by every
protected frame), process kernel-stack bottom guards, descriptor
offsets/`O_APPEND`/`getrandom` through `run /bin/fsio`, IPv6 loopback/
link-local/global SLAAC + external ND/echo/UDP6, 802.11 scan/associate/data
frames, USB HID translation/enumeration (report delivery when scripted
input is present), SHA-2/HMAC/HKDF/AES-GCM/ChaCha20-Poly1305/X25519/ECDSA/RSA
known-answer vectors, X.509 chain and hostname validation (positive and
negative cases), TLS 1.3/1.2 record and key-schedule tests, the HTML tree
builder, the CSS parser/cascade, page layout (block/inline/flex/grid/table,
images, forms, reflow), URL parsing/resolution, image decoders, browser tabs,
find, zoom and coding, window-manager geometry (edges, minimum size, screen
clamp, title buttons, snap tiles, settings parsing), a synthetic
Settings-touch-toggle click, and a final heap consistency check. `scripts/test.sh` builds with `-DSPIRAL_SELFTEST`, runs spiral-vm with
its test-exit port and `--usb-keys`, and checks for a `SELFTEST: PASS` line.

## 10. Display, input and restartable sections

### Framebuffer and compositor

`gfx_init` asks the Multiboot loader for a linear framebuffer and, if there is
none, programs Bochs VBE through the DISPI ports (the legacy VGA interface
QEMU's stdvga also implements); no VBE real-mode call is needed. The mode is 1024x768x32 and the framebuffer is
reached through the kernel's 2 MiB pages. `gfx.c` provides clipped fills,
lines, rounded frames, 8x8 text from `font8x8.c`, and save/restore of the
small rectangle under the pointer.

`desktop.c` owns the screen: a 40 px bottom taskbar, eight windows
(Terminal, Files, Editor, System, Sections, Network, Browser, Settings), a
searchable launcher, title-bar dragging, resizing from all eight edges and
corners with a visible grip and per-window minimums, edge snapping,
minimise/maximise/close, focus, toasts, an on-screen keyboard, the manual
touch switch and the pointer. Window content is clipped to its own frame, and
a resize repaints the old and new rectangles rather than the whole screen.
There is no back buffer and no timer-driven repaint: every change marks dirty
rectangles, `desktop_present` returns immediately when none are pending, and
windows outside the damaged rectangle are skipped. The terminal window is a
`STREAM_WINDOW` stream that also mirrors its output to COM1, so a headless
serial session sees the same lines.

### Input

`input.c` turns PS/2 scancodes, 4-byte IntelliMouse packets, USB HID boot
reports (through `xhci.c`) and the COM2 touch protocol into one `in_event`
queue plus a pointer queue. IRQ1 and IRQ12 both run the same 8042
dispatcher, which routes each byte by status bit 5 (auxiliary data) instead
of trusting the interrupt number; the 1 kHz timer polls the controller as
well, so a queued byte is always consumed. USB boot reports carry only
changes, so the timer repeats a held HID key, and Caps Lock/Num Lock change
the translated character exactly like the 8042 path. Taps,
drags and long presses are synthesised from the touch stream and fed to the
same pointer path as the mouse.

### Restartable sections

`subsys.c` holds the section table: id, description, `start()`, optional
`quiesce()`, and a `core` flag. Restarting a section detaches the old state
and replays the same `start()` the boot used. `softboot <id>`, the Sections
window and `softboot rolling` all go through `subsys_restart`, which records
the duration (TSC), the restart count and the last result per section.
`softboot rolling` pumps input and the compositor for 50 ms three times
between sections, so the machine keeps serving while the restart walks the
table. `core` (paging, heap, PIC/PIT) has no start path and is reported as
not restartable rather than pretended. See [DESKTOP.md](DESKTOP.md).

## 11. Networking, IPv6, WiFi and kernel threads

IPv6 lives in `net6.c`: it parses and formats 128-bit addresses, derives a
link-local address from the NIC MAC, answers neighbour solicitation, and
implements ICMPv6 echo, router solicitation/advertisements/SLAAC and UDP6.
`::1` is a real
internal loopback path. `make test-net` drives RS/RA/SLAAC and pings through
QEMU's user-network IPv6 router; the self-test also drives ND, echo and UDP6
against a synthetic external L2 peer. TCP over IPv6 is client-only (no
listen/accept); DHCPv6 and a real LAN/Internet upstream router are not
implemented.

`firewall.c` holds the packet filter. Rules are first-match, carry a
direction, allow/deny, protocol, port range and optional IPv4 source/dest
prefix; `fw_check4`/`fw_check6` are called from `net_ip_send` and `ip_input`
and from `net6`'s emit/receive paths, and default policies apply when no rule
matches.  ICMP and ICMPv6 are exempt from the direction defaults: the stack
enforces the ICMP echo switch where the message type is known, and neighbour
discovery/router advertisements always pass; explicit rules still win.  An
allowed outbound TCP/UDP packet records its tuple in a 32-entry
reverse-flow table with a 120 s TTL; an inbound packet with no matching rule is
admitted when it answers such a flow, so DNS/HTTP/DHCP replies survive an
inbound default drop.  A broadcast destination (the DHCP request) is recorded
as a wildcard address so the server's unicast reply matches; IPv6 flows carry
no address, a recorded limitation.  Explicit rules always win over that exception.
`net_set_firewall`/`net_set_firewall_out` map the old UI flags onto the engine
defaults and the ICMP switch, the socket layer no longer keeps its own policy,
and `fw`/`ip fw` both edit the engine.  The self-test proves a real IPv6
loopback datagram is dropped while a matching rule is present and delivered
after it is removed, and that return traffic is admitted only when it matches
the recorded flow.  There is no general connection tracking or NAT.

Kernel threads live in `kthread.c`: each has its own 16 KiB kernel stack and a
saved `kernel_ctx_t`, and switches only at an explicit `kthread_yield()` or
exit. The process timer does not preempt them while they hold kernel state.

WiFi is an 802.11 MAC in `wifi.c` with a frame codec in `wifi80211.c`:
probe/auth/association/data frames are built and parsed with FCS. QEMU has no
802.11 NIC, so `wifi_pci.c` uses its `ivshmem-plain` PCI BAR as a test radio
transport to `tools/wifi-peer.py`; without that peer the module falls back to a
deterministic in-kernel radio. There is no hardware Wi-Fi driver, WPA2
handshake or IP-over-WiFi data path.

`net.c`, `net_sock.c` and `net_http.c` are one IPv4 stack behind either an
e1000 (Intel 82540EM, MMIO BAR) or an RTL8139 (Realtek, I/O BAR) driver;
`nic_probe` picks whichever PCI function is present and both feed the same
`eth_input`/`net_link_send` path. The e1000's MMIO BAR is mapped through a PML4 window at
`0xFFFF900000000000`; RX/TX descriptor rings live in the identity-mapped
kernel area and the NIC is polled, never interrupt-driven.

* **Link and network layers.** ARP with a small cache, IPv4 send/receive with
  header checksum verification, ICMP echo (the `ping` builtin and window),
  UDP and a stop-and-wait TCP (one 1400-byte segment in flight, 4 KiB
  windows). TCP states are closed, syn-sent, syn-received, established,
  fin-wait, close-wait, last-ack and listen; retransmission is timer-driven
  with six attempts.
* **Configuration.** DHCP starts asynchronously at boot: `net_init` probes the
  NIC and broadcasts DISCOVER, and every `net_poll` advances the lease. Static
  addressing, gateway, resolver and the three firewall switches are runtime
  settings shared by the shell, the Network window and the syscall layer.
* **Sockets.** A bounded table of 12 sockets with per-socket RX buffers, a UDP
  queue, stable ids and blocking send/receive calls that pump `net_poll`.
* **DNS and HTTP.** A minimal A-record resolver reads up to 253 characters,
  encodes labels, and parses compressed replies. `http_fetch` accepts `http://`
  URLs, sends GET with Host/Connection, parses status, headers, Content-Length
  and chunked bodies, and caps the body at its caller's buffer. The HTTP server
  accepts on one port, serves files under `/home/user/www` with MIME types,
  directory `index.html`, `404`, `405` and connection-close semantics, one
  request at a time.
* **Without a NIC.** `net_ready()` is false, sockets refuse allocation, the
  Network window says so, and the rest of the machine works unchanged. The
  self-test runs under `-nic none` and checks that path as well.

Everything that waits occupies the same cooperative context: the shell's
`input_get`, `desktop_tick` and the blocking socket calls all call `net_poll`,
so DHCP completes at the prompt and the HTTP server answers while no command is
running. There is no separate network thread.

## 12. Browser engine, images and TLS

The Browser is split so each layer can be tested without a network or a
framebuffer:

* `dom.c` tokenizes HTML and builds a tree with implied end tags, entity
  decoding, raw-text elements (`script`, `style`) and bounded node/attribute/
  arena limits; `css.c` parses stylesheets (including the user-agent sheet),
  matches type/class/id/attribute selectors with descendant and child
  combinators, computes specificity, handles `!important`, inheritance,
  em/percent lengths and `@media` width queries, and produces a `css_style`.
* `layout.c` turns the styled tree into a box tree: block and inline flow with
  word wrapping, inline-block, flex rows/columns, a basic grid, tables, forms,
  images, borders/margins/padding, `position` offsets, list markers, painting,
  hit-testing, find and reflow at a new viewport width or zoom.
* `url.c` parses and resolves absolute/relative references; `image.c` decodes
  PNG/GIF/BMP/baseline JPEG and inflates zlib/gzip; `browser.c` owns tabs,
  history, bookmarks, cookies, redirects, the HTTP/HTTPS fetch, subresources,
  find, zoom, downloads and state persistence.
* `tls.c` implements the TLS 1.3 client (X25519/P-256 ECDHE, AES-GCM and
  ChaCha20-Poly1305, the RFC 8448 key schedule) and a TLS 1.2 ECDHE fallback;
  `x509.c` validates RSA/P-256/P-384 chains and hostnames against
  `roots.c`, 120 roots generated from the system CA bundle by
  `tools/mkroots.py`. `crypto.c` supplies the primitives. Verification is
  fail-closed; revocation (OCSP/CRL) is not implemented.

Limits are fixed at compile time (document arena, three tabs, 64 history
entries, 32 bookmarks, bounded image dimensions and decoded size). A small
JavaScript engine exists in the kernel, but the browser does not run page
scripts; HTTP/2, POST, proxies and web fonts are not implemented and pages
that depend on them degrade accordingly.
