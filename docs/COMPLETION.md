# Spiral completion checklist

This is the persistent, requirement-by-requirement record for the "complete the
operating system" mission.  It is deliberately conservative: a status describes
**evidence**, not whether source code exists.

| Status | Meaning |
|---|---|
| NOT STARTED | No implementation, or only an unrelated hook. |
| IN PROGRESS | Some code exists, but requirements or tests are missing. |
| IMPLEMENTED | The code exists and builds; it has not been exercised. |
| TESTED | Exercised reproducibly in the host harness, spiral-vm or QEMU. |
| VERIFIED | TESTED plus an independent reproducible gate (CI job, hardware run, or a committed test whose output is recorded here). |
| BLOCKED | An external resource is missing; everything implementable without it is done, the exact missing resource is named, and what stays unverified is stated. |

Evidence commands are reproducible from a clean checkout:

```sh
make test                 # in-kernel suite (spiral-vm/KVM preferred)
make test-smp             # the suite on 4 CPUs; every AP online and IPI-tested
make test-iso             # BIOS + UEFI/OVMF boot of the hybrid ISO
make test-storage         # AHCI/NVMe persistence across two boots
make test-net             # e1000: DHCP, ping, HTTP, sockets, inbound HTTP
make test-net-rtl         # the same suite on RTL8139
make test-wifi            # 802.11 frames over the PCI test radio
make test-fwcfg           # the APPS_TAR host inbox
```

## Recorded evidence

* `2026-12-07`, commit `69f25b7`: all three branch checks are green (runs
  `47802696259` `smp`, `47802696285` `Release ISO`, `47802696391` Docker).
  The gate skips the PE/Mach-O fixtures by magic, fails on an unreadable ELF
  or when given no inputs, and knows the KEYLOCKER encoders; the parked-tag
  notice distinguishes a draft release.
* `2026-12-07`, commit `a815780`: all three branch checks are green (runs
  `47800856155` `smp`, `47800856300` `Release ISO`, `47800856260` Docker).
  The fault annotation takes the panic dump's `rip=` from the ANSI-stripped
  log (a process kill also logs `at rip=`), resolves it with `addr2line` and
  emits the log tail; the ISA gate covers every user binary, skips the PE and
  Mach-O fixtures by magic, fails on an ELF it cannot disassemble or when
  given no inputs, and adds the AMX/WAITPKG/KEYLOCKER/GFNI families.
* `2026-12-07`, commit `b18e533`: all three branch checks are green (runs
  `47797648343` `smp`, `47797648082` `Release ISO`, `47797648216` Docker).
  The Release ISO lookup now fails the job when `origin` cannot be read
  instead of treating that as "no tag", and a tag parked on another commit
  without a release is skipped with a notice naming that state; the run's
  notice reads `v1.1.4 is already published from 5c31331...`. The ISA gate
  moved to `scripts/check-isa.sh`, derives the mnemonic from `objdump`
  instead of a hand-written list, rejects every VEX/EVEX form and `movbe` as
  well, and runs in the gcc 15 `smp` job too; a local `-march=x86-64-v3`
  image is rejected with `andn bzhi lzcnt movbe mulx rorx sarx shlx shrx`.
* `2026-12-07`, commit `30b1782`: all three branch checks are green. Run
  `47794780638` (`smp`) passed; `scripts/smp-test.sh` only exits 0 after
  `smp: 4 of 4 CPUs online` and `SELFTEST: PASS`, so the image booted four
  vCPUs under QEMU TCG with the runner's gcc 15 and passed the suite. Runs
  `47794011307` and `47794780627` (`Release ISO`) are green on main pushes
  whose `SPIRAL_VERSION` was already released: they built and boot-tested the
  ISO and skipped the upload with the notice that `v1.1.4` is published from
  `5c3133111eda`; the release's `updated_at` stayed `2026-12-06T12:05:33Z`.
  Run `47794780614` (Docker image) passed.
* `2026-12-07`, the preceding runs diagnosed why the `smp` job had never
  passed: `smp.yml` uses `ubuntu-latest`, whose gcc 15 defaults to
  x86-64-v3, so the kernel carried BMI2 `shlx`. QEMU's baseline `qemu64`
  raised #UD during boot; the panic handler halted, so the step ran into its
  180 s timeout. A local `-march=x86-64-v3` build reproduced the same fault
  bytes (`c4 e2 f9 f7 d6`). The build now pins `-march=x86-64
  -mtune=generic` for the kernel and user binaries, `scripts/check-isa.sh`
  (run by `make test` and `make test-smp`) disassembles the kernel and every
  user binary and rejects known non-baseline families (BMI/ABM/POPCNT/MOVBE/
  AVX/AMX ...), and a panic
  in a self-test build exits through the test-exit port instead of halting.
  The Release ISO tag lookup now fails closed when `origin` cannot be read,
  and a tag parked on another commit without a release is skipped with a
  truthful notice.
* `2026-12-06`, this tree: the installer is bootable. `make test` prints
  `SELFTEST: PASS 97/97` (the installer check now covers whole-disk, dual-MBR
  and dual-GPT images). `make test-install` prints
  `INSTALL: PASS (whole disk and dual boot install, boot and chainload)`:
  a blank 64 MiB disk installed with `install 0 yes` boots by itself and
  reaches `conch shell ready`; a 64 MiB disk carrying a fake previous
  bootloader and one partition, installed with `install 0 dual yes`, keeps that
  entry and its data, boots Spiral with no key and prints
  `PREVIOUS-BOOTLOADER` when `2` is typed at the menu. The same images were
  booted under QEMU 8.2 with SeaBIOS (`-drive if=ide`, 512 MiB): the serial log
  shows `Spiral boot menu`, `boot: segment loaded` twice,
  `boot: entering the kernel`, `installed volume /dev/hda2: root filesystem
  loaded from the disk` and `conch shell ready`, and 511 MiB is reported as
  the machine size. Both disk boots were also run with `spiral-vm
  --boot-disk`, which starts in real mode and emulates the BIOS interrupts the
  chain uses. Not verified: physical hardware, USB media, and the ISO's GRUB
  paths (no QEMU/xorriso/GRUB in this environment at the time of writing; a
  first-party ISO boot is not claimed).

* `2026-12-05`, this tree: `make test` printed `SELFTEST: PASS 97/97`
  (single CPU; the AP work check only runs when a second CPU exists).
  `make test-smp` printed `smp: 4 of 4 CPUs online, APIC id 0, IPI f0`,
  `PASS  SMP: AP startup and IPIs`, `PASS  SMP: work on application
  processors` and `SELFTEST: PASS 98/98`; a direct `build/spiral-vm -smp 4`
  run printed the same, and a direct `-smp 2` run printed `2 of 2` and 98/98.
  A fresh 32 MiB disk attached to spiral-vm also printed 97/97, including the
  installer check.  The suite includes the firewall rule engine with a real
  IPv6 loopback drop, and the installer's GPT + spiralfs round-trip on a RAM
  disk.  The `install 0 yes` shell path refuses the live store disk with
  `-EBUSY` (verified through the serial console).  `make test-smp`
  rebuilds the image, so the result is not a stale-binary artefact.  The four-CPU run is KVM on the development host;
  `.github/workflows/smp.yml` runs the same target under QEMU TCG; it now
  passes (run `47794780638`, see the 2026-12-07 entry).
* `2026-12-05`, commit `45c6692`, GitHub Actions run `47537165871`
  (`Release ISO`): the base self-test, 802.11 self-test, IPv6/network
  self-test, hybrid ISO build, and BIOS + UEFI/OVMF boots all succeeded (the
  base step runs `scripts/test.sh`, which exits non-zero unless the suite
  prints PASS; the local run of the same commit printed `SELFTEST: PASS
  87/87`).  Steps 1-13 succeeded; the only failure is step 14, the pre-existing
  "Publish the GitHub release" tag guard, because 1.1.2 is already published
  and the version was not bumped.
* `2026-12-05`, commit `45c6692`, run `47537165819` (`Publish Docker image`):
  the workflow completed and GHCR publishes `sha-45c6692715a3` alongside
  `latest` and `1.1.2` (anonymous registry query).
* Local KVM run after the join-context fix: `make test` reports
  `SELFTEST: PASS 87/87`; the gate printed `stack canaries: 299 kernel call
  sites, 2 in /bin/hello`.  A control build with `-fno-stack-protector` kept
  the symbol but produced **0** kernel call sites, so the gate's call-site
  threshold fails closed.

## 1. Baseline and project inspection

| Requirement | Status | Evidence / gap |
|---|---|---|
| Read README, build rules and every subsystem | VERIFIED | This tree; `docs/ARCHITECTURE.md`, `docs/IMPROVEMENTS.md`. |
| Reproducible v1.1.2 baseline | VERIFIED | CI run `47537165871`'s base step passed; the local run of the same commit printed `SELFTEST: PASS 87/87` (80/80 at v1.1.2), ~200 ms. |
| x86-64 baseline ISA | VERIFIED | `-march=x86-64 -mtune=generic` is pinned; `scripts/check-isa.sh` rejects known non-baseline families (BMI/ABM/POPCNT/MOVBE/AVX/AMX ...) in `kernel64.elf` and every user binary; runs `47794780638`, `47797648343`, `47800856155` and `47802696259` booted four vCPUs on QEMU's baseline `qemu64`. |
| Existing tests and CI inspected | VERIFIED | `scripts/test.sh`, `scripts/iso-test.sh`, `.github/workflows/release-iso.yml`. |
| Working subsystems preserved | VERIFIED | The 80 pre-existing checks still pass; no test was removed or weakened. |
| Placeholders identified | IN PROGRESS | Listed below as NOT STARTED / IN PROGRESS; no claim that the list is exhaustive. |

## 2. Kernel and process architecture

| Requirement | Status | Evidence / gap |
|---|---|---|
| Boot and kernel initialisation | VERIFIED | Multiboot 1+2, long mode, ISO BIOS+UEFI CI test. |
| CPU privilege separation | TESTED | ring-3 `/bin/kaccess` cannot read kernel memory. |
| Stable system-call interface | TESTED | Linux + Darwin + Win32 dispatch in `kernel/syscall.c`; `fsio` exercises offsets, `O_APPEND`, `getrandom`. |
| Independent address spaces | TESTED | `user_space_selftest`, per-process CR3. |
| Process creation, termination, reaping | TESTED | `forkdemo`, `waitdemo`, frame-reclamation check. |
| `fork` | TESTED | `forkdemo`, `forkfd`, `fpu`, `tls`. |
| `exec` | TESTED | `execve` (Linux 59) replaces the image in place; `proc_exec_selftest` keeps the pid, runs the new argv and leaves the caller alive on ENOENT. |
| `wait` | TESTED | blocking and `WNOHANG` cases. |
| Preemptive scheduling | TESTED | PIT tick switches `forkdemo` parent/child. |
| Priority-aware scheduling | TESTED | `nice`/`setpriority`/`getpriority`; `sched_priority_selftest` checks ordering without starvation. |
| Kernel threads | VERIFIED | create/yield/exit/join, resume-context and stack guards; CI run `47537165871` passed the base suite. |
| Thread join correctness | VERIFIED | `kthread_completion_selftest`: join may only return after the body's last store; reaped id rejected; CI run `47537165871`. |
| Threads joining threads | VERIFIED | `kthread_wait_selftest`: joiner blocks, target exit wakes it, self-join returns `EDEADLK`; CI run `47537165871`. |
| Several waiters on one target | VERIFIED | `kthread_multi_wait_selftest`: two joiners, slot survives the first finish and is reaped by the last; CI run `47537165871`. |
| Host + thread join on one target | VERIFIED | `kthread_mixed_wait_selftest`: the host finish leaves the target to the thread waiter, which drains it; unreaped count visible; body-entry counters require one run. |
| Per-CPU process scheduling | NOT STARTED | APs come online with their own GDT/TSS/stack, take IPIs and run queued jobs; no per-CPU run queue or process migration. |
| SMP AP startup and IPIs | TESTED | `make test-smp`: 4 of 4 CPUs online, vector 0xF0 IPI round-trip on every AP. |
| AP work execution | TESTED | `PASS SMP: work on application processors`: eight jobs queued by the BSP complete on the APs, woken by IPI. The check runs only with 2+ CPUs; `make test` is therefore 97/97. |
| Interrupt and timer handling | TESTED | IDT, PIT at 1 kHz, IRQ paths. |
| Deferred work queues | TESTED | `smp_queue_work` runs jobs on the APs with a ticket-locked ring; there is no general timer-driven workqueue API. |
| Deadlock prevention / debugging | IN PROGRESS | Self-join and blocked-target joins return `EDEADLK`; no lock dependency tracker. |
| Kernel panic diagnostics | TESTED | `kpanic()` serial report; stack-canary failure uses it. |
| Recovery from process failure | TESTED | `/bin/fault` returns 139 and the shell survives. |

## 3. Memory management and security

| Requirement | Status | Evidence / gap |
|---|---|---|
| Physical memory discovery | VERIFIED | Multiboot memory map, `baseline` memory target. |
| Page allocator | TESTED | zeroed frames, alloc/free cycle, double-free panic. |
| Virtual memory manager | TESTED | per-process PML4, W^X, `munmap` returns frames. |
| Per-process page tables | TESTED | `user_space_selftest` reads a fresh CR3 back. |
| Demand allocation | NOT STARTED | Mappings are populated eagerly. |
| `mmap` / `munmap` | TESTED | `/bin/fsio` and `user_unmap_selftest`. |
| Shared memory | NOT STARTED | No `MAP_SHARED` between processes. |
| Copy-on-write | NOT STARTED | Fork copies every page eagerly. |
| Guard pages | IN PROGRESS | Compiler canaries plus stack-bottom guard words; no unmapped guard *page* yet. |
| Kernel/user separation | TESTED | SMEP on; ring-3 kernel read faults. |
| W^X and NX | VERIFIED | Real PTE checks for text/rodata/data, user RWX request faults. |
| SMEP | TESTED | CR4.SMEP read back in the self-test when offered. |
| SMAP | NOT STARTED | Deliberately off until every user copy has STAC/CLAC. |
| ASLR | NOT STARTED | Fixed user base and stack top. |
| Stack protection | VERIFIED | `-fstack-protector-strong` + global canary seeded at the top of `kmain()`; `scripts/test.sh` asserts 299 kernel and 2 user call sites; per-proc/thread bottom guards; CI run `47537165871`. |
| Kernel canary panic path | IMPLEMENTED (unexercised) | `__stack_chk_fail()` calls `kpanic()`; deliberately corrupting a kernel frame would halt the suite, so only the user half (`/bin/smash`) is exercised end to end. |
| Canary failure path | VERIFIED | `/bin/smash` deliberately overruns a 16-byte buffer: the user epilogue reports `stack smashing detected` and exits 139; run by `make test`. |
| Page-fault handling | TESTED | User faults are isolated; kernel faults panic. |
| Allocation-failure handling | IN PROGRESS | Checked in the main paths; not fault-injected everywhere. |
| No process-teardown leaks | TESTED | frame count before/after `waitdemo`. |
| Page-table reclamation | TESTED | `munmap` + reap tests. |
| Safe DMA memory / IOMMU | NOT STARTED | Physical buffers are used directly; no IOMMU. |
| System-call pointer validation | IN PROGRESS | `user_range_ok`/copy helpers on the main paths; no exhaustive audit. |
| Permission model for users/files/devices | TESTED | `cred_selftest`: uid/gid credentials, mode bits and root bypass are enforced. |
| Security regression tests | IN PROGRESS | kernel read, RWX, invalid pointers; no fuzzing. |

## 4. Boot, firmware and hardware discovery

| Requirement | Status | Evidence / gap |
|---|---|---|
| BIOS boot | VERIFIED | hybrid ISO booted by `make test-iso` in CI (i440fx). |
| UEFI boot | VERIFIED | the same ISO under OVMF (q35) in CI. |
| ACPI discovery | TESTED | RSDP/XSDT/FADT/MADT/MCFG/HPET. |
| ACPI power management | TESTED | `_S5_` poweroff; reset fallback. |
| MADT CPU discovery | TESTED | processor count/APIC id in boot line and self-test. |
| PCI/PCIe discovery | TESTED | legacy configuration space and ECAM. |
| MSI/MSI-X | NOT STARTED | All drivers poll. |
| APIC / I/O APIC | IN PROGRESS | LAPIC id is read; the PIC/PIT path is what runs. |
| HPET / RTC | IN PROGRESS | HPET table parsed; PIT is the clock source. |
| CPU feature detection | TESTED | NX, SMEP, RDRAND, RDSEED, brand. |
| Memory map handling | TESTED | lower/upper memory and full map. |
| Reliable shutdown/reboot | TESTED | `halt`/`reboot` paths. |
| Unsupported-hardware diagnostics | TESTED | `platform`, `baseline`, boot `[ .. ]` lines. |

## 5. Storage, filesystems and installation

| Requirement | Status | Evidence / gap |
|---|---|---|
| AHCI SATA | TESTED | QEMU `make test-storage`. |
| NVMe | TESTED | QEMU `make test-storage`. |
| USB mass storage | NOT STARTED | xHCI supports HID only. |
| Partition tables (MBR/GPT) | TESTED | `part_selftest` writes, re-reads and rejects corrupt MBR and GPT headers. |
| Filesystem mounting | IN PROGRESS | ramfs root; no mount of foreign filesystems. |
| Filesystem creation | IN PROGRESS | ramfs only, in memory. |
| Directories, permissions, metadata | TESTED | create/rename/unlink, mode preservation. |
| Symbolic links | NOT STARTED | |
| File locking | NOT STARTED | |
| Buffered I/O, caching, flush | IN PROGRESS | ramfs plus whole-image snapshots. |
| Crash recovery / journalling | TESTED | `spiralfs_selftest`: committed journal replay and torn transaction dropped. |
| Large files / long names / indexing | IN PROGRESS | Name lengths are bounded; no directory index. |
| Writable native filesystem on a partition | TESTED | `spiralfs` journals and replays; the installer writes it to a partition and verifies a clean remount. The live root/`/home` still use disk snapshots. |
| Installer | TESTED | `install N yes` writes the partitions, a spiralfs root and the whole boot chain (stage 1 MBR, stage-2 menu, stage-3 shim, kernel), then reads the header, every menu sector, both segments and the saved MBR back from the disk and reports `install: bootable`; `install N dual yes` keeps the existing partition entries (two free entries in the 16 the boot scan maps are required, so at most 14 used; a fuller table is refused, `install: the disk's table has 16 used entries and dual boot adds 2; this kernel maps 16, so the installed root would not be found at boot`) and the disk's MBR, and appends Spiral's two partitions. `installer_selftest` covers whole-disk, dual-MBR, dual-GPT, a 15-, 16- and 32-entry table (all refused, disk unchanged) and a full MBR (refused, table unchanged) on RAM disks, and `make test-install` installs on a blank disk, boots it (menu, both segment checksums, `installed volume /dev/hda2`, `conch shell ready`), then installs beside a fake previous bootloader and checks that entry 1 boots Spiral while entry 2 runs the old MBR and not Spiral. The same image also booted under QEMU/SeaBIOS. On the booted system `mount`, `df` and `store` name the installed partition by its index (`spiralfs on / type spiralfs (hda2, installed volume, read-write)`). Live store detaches before an install to the boot disk. Limits: BIOS `int 13h` only, no shrinking of existing partitions, one previous-bootloader entry. Dual boot refuses a GPT with more than 14 used entries, an MBR with fewer than two free slots, and a disk with no table, and prints the reason in each case. |

## 6. USB and peripherals

| Requirement | Status | Evidence / gap |
|---|---|---|
| xHCI | TESTED | enumeration and HID reports on spiral-vm (scripted keys). |
| EHCI | NOT STARTED | |
| Hubs | NOT STARTED | Root ports only. |
| USB mass storage | NOT STARTED | |
| USB HID keyboard/mouse | TESTED | `usb hid` checks. |
| Touchscreen | TESTED | serial digitizer path, absolute pointer; manual on/off in Settings and `desktop touch`, persisted to `/home/user/.config/desktop.conf`. |
| Game controllers | NOT STARTED | |
| Hotplug and removal | NOT STARTED | Enumerated once at boot. |
| Transfer error handling / endpoint management | IN PROGRESS | Event-ring re-arm; no reset/recovery policy. |
| Unified input subsystem | TESTED | `input_poll_event` for PS/2, USB HID and touch. |

## 7. Networking and Wi-Fi

| Requirement | Status | Evidence / gap |
|---|---|---|
| Real Wi-Fi hardware driver | NOT STARTED | The 802.11 code is a PCI test transport plus a software fallback. |
| Scanning / authentication / association | TESTED (test radio) | 802.11 management frames; not hardware. |
| WPA2 / WPA3 | NOT STARTED | No 4-way handshake, no CCMP. |
| Ethernet | TESTED | e1000 and RTL8139 via QEMU. |
| ARP / IPv4 / ICMP / UDP / TCP | TESTED | `make test-net`. |
| DHCPv4 / DNS | TESTED | `make test-net`. |
| IPv6 / ND / SLAAC / UDP6 | TESTED | in-kernel suite plus `test-net` against QEMU's IPv6 router. |
| DHCPv6 | NOT STARTED | |
| TCP over IPv6 | TESTED (client) | `net6_tcp_selftest`: handshake, in-order data, close, refused and reset. No listen/accept or congestion control. |
| Routing / multiple interfaces | IN PROGRESS | One active link. |
| Socket API | TESTED | `socktest`. |
| Packet firewall | TESTED | First-match rule table for IPv4/IPv6, per-direction defaults, port/protocol/prefix matching, `fw` and `ip fw` through one engine, and a 32-entry reverse-flow table so replies to allowed outbound TCP/UDP survive an inbound drop. ICMP/ND are exempt from the direction defaults and echo obeys the ICMP switch. The self-test drops a real IPv6 loopback datagram, checks the flow and broadcast-DHCP exceptions and ICMP exemption; the serial console verified `fw default in drop` + `fw icmp drop/allow` against `ping6 ::1`. |
| Connection tracking / NAT | NOT STARTED | The firewall is stateless. |
| Congestion control / window scaling / retransmission | IN PROGRESS | Basic TCP; no modern CC. |
| Fragmentation / MTU / PMTUD | IN PROGRESS | Basic path, not all cases tested. |
| Network diagnostics | TESTED | `ping`, `nslookup`, `netstat`, `http`. |

## 8. TLS and network security

| Requirement | Status | Evidence / gap |
|---|---|---|
| TLS 1.3 and 1.2 | TESTED | record/key-schedule vectors; live HTTPS pages. |
| Chain and hostname validation | TESTED | positive and negative X.509 tests. |
| Expiry checking | TESTED | X.509 negative cases. |
| Trust store | TESTED | built-in roots; no update mechanism. |
| Secure random | TESTED | RDSEED/RDRAND mixed; TSC fallback is reported as not a CSPRNG. |
| Cipher-suite selection | TESTED | AEAD suites only. |
| Revocation (CRL/OCSP) | NOT STARTED | |
| Certificate updates | NOT STARTED | |
| No certificate bypass | TESTED | invalid chains fail the connection. |

## 9. Desktop and graphics

| Requirement | Status | Evidence / gap |
|---|---|---|
| Window manager / compositor | TESTED | framebuffer compositor, dirty rectangles. |
| Hardware-accelerated graphics | NOT STARTED | Software rendering only. |
| Double buffering / damage tracking | TESTED | `docs/DESKTOP.md` measurements. |
| Focus / stacking / z-order | TESTED | desktop self-test. |
| Dragging | TESTED | title drag; a maximised window restores under the pointer; edge-snap preview. |
| Resizing from all edges/corners | TESTED | 8 px edges/corners with a visible grip, per-window clip and min-size/screen clamp; geometry self-test in `make test`. |
| Min/max, maximise/restore, minimise | TESTED | taskbar restore tested; resizing a maximised window restores first. |
| Full-screen / workspaces | IN PROGRESS | Snap to half/whole; no virtual desktops. |
| Taskbar / launcher / notifications | TESTED (partial) | pills for open windows, focused kept when space is short; `KBD`/`SET` are reserved before the pills (640 px layout covered by the geometry test); notifications are toasts, not a service. |
| Context menus / clipboard / drag-and-drop | IN PROGRESS | Editor copy/paste; no system clipboard service. |
| File dialogs / settings / display config | TESTED (subset) | Settings window: touchscreen on/off, on-screen keyboard, snapping, layout reset, persisted; `desktop touch`; no display-mode setting. |
| HiDPI / multi-monitor / accessibility | NOT STARTED | One framebuffer, 1× scaling. |
| GOP / VESA framebuffer | TESTED | Multiboot framebuffer and Bochs VBE fallback. |
| Intel / AMD / NVIDIA drivers | NOT STARTED | |
| GPU memory / command submission / VSync | NOT STARTED | |

## 10. Audio

| Requirement | Status | Evidence / gap |
|---|---|---|
| Intel HDA, codecs, USB audio | NOT STARTED | No audio subsystem at all. |
| Playback/input, mixing, volume, device selection | NOT STARTED | |
| Audio settings application | NOT STARTED | |

## 11. Browser

| Requirement | Status | Evidence / gap |
|---|---|---|
| JavaScript engine | TESTED (engine) | `js_selftest`: lexer, parser, closures, arrays, strings, exceptions; the browser does not run page scripts yet. |
| HTML parsing / DOM / forms / tables | TESTED (subset) | `dom_selftest`, layout tests. |
| CSS cascade, flex, grid, positioning | TESTED (subset) | `css_selftest`, `layout_selftest`. |
| CSS variables/transitions/animations | IN PROGRESS | Some properties; no animation engine. |
| PNG / JPEG / GIF / BMP | TESTED | `image_selftest`. |
| WebP / SVG | NOT STARTED | |
| Web fonts / fallback | NOT STARTED | Built-in bitmap font only. |
| HTTP/1.1, redirects, POST, cookies, cache | TESTED (subset) | `net_http`, browser tests. |
| HTTP/2 | NOT STARTED | |
| Downloads / uploads / range requests | IN PROGRESS | Download path tested; uploads limited. |
| CORS / same-origin policy | IN PROGRESS | Origin checks exist; not a complete SOP implementation. |
| Tabs, back/forward, reload, find, zoom | TESTED | `browser_selftest`. |
| Bookmarks, history, downloads UI | IN PROGRESS | Per-tab downloads; history/bookmarks not persisted. |
| JS-dependent real websites | NOT STARTED | Cannot work without a JS engine. |
| Compatibility test suite | IN PROGRESS | Parser/layout fixtures; no real-site matrix. |

## 12. User space and applications

| Requirement | Status | Evidence / gap |
|---|---|---|
| System-call ABI | TESTED | Linux ELF64, Darwin, Win32 shims. |
| Standard C library | NOT STARTED | User programs are freestanding with raw syscalls. |
| File/process/thread/socket/time APIs | IN PROGRESS | Syscalls exist; no libc wrappers, no `pthread`. |
| Signals | IN PROGRESS | Fault signals only; no `sigaction` delivery. |
| Pipes / pseudoterminals | IN PROGRESS | Shell pipes work; no pty. |
| IPC / shared memory | NOT STARTED | |
| Users / groups / permissions | NOT STARTED | Single root context. |
| Dynamic linking / shared libraries | NOT STARTED | Static ELF only. |
| Environment variables | NOT STARTED | Shell variables only. |
| Linux ELF64 compatibility | TESTED (static) | `/bin/hello` and test payloads. |
| Windows PE32+ / Mach-O / DEX | TESTED (toy payloads) | Import shims and a small DEX VM; no real applications. |
| Package manager | IN PROGRESS | `app install/remove`, no dependencies, signatures, updates or rollback. |
| Built-in apps independent of the shell | TESTED (subset) | Desktop apps run in the compositor; terminal is one app. |

## 13. Reliability, performance and validation

| Requirement | Status | Evidence / gap |
|---|---|---|
| Boot time / memory / repaint measurements | TESTED | `docs/BASELINE.md`, `docs/DESKTOP.md`. |
| Context-switch, filesystem, network throughput | NOT STARTED | Not measured. |
| Resource limits | NOT STARTED | |
| Crash recovery / diagnostics | TESTED (subset) | process faults, stack canaries, restartable sections. |
| Physical hardware validation programme | BLOCKED | No physical x86-64 machine, USB stick, radio or audio device is available to this environment. Automated KVM/QEMU runs exist and [HARDWARE-VALIDATION.md](HARDWARE-VALIDATION.md) gives the record fields and boot/USB/network/graphics procedure; no physical result is claimed. |
| BIOS and UEFI CI | VERIFIED | Run `47537165871` builds the hybrid ISO and boots it under BIOS and UEFI/OVMF. |
| Multiple memory sizes / SMP VMs | VERIFIED | Run `47794780638` booted 4 vCPUs (`SMP_CPUS` overrides) under QEMU TCG and passed; spiral-vm/KVM also passes, and a 2-vCPU run passes. Memory sizes in `docs/BASELINE.md`. |
| Sanitizers / static analysis | IN PROGRESS | host DOM test has an ASAN build; the kernel is not sanitised. |
| Negative/fault-injection/concurrency suites | IN PROGRESS | Invalid-pointer and RWX tests; no fault injection. |

## 14. Documentation and release quality

| Requirement | Status | Evidence / gap |
|---|---|---|
| README / build / install / compatibility docs | TESTED | Keep in sync with this file; the installer, its two layouts, the boot chain, its verification and the test procedure are documented in [INSTALL.md](INSTALL.md). |
| Architecture / syscall / driver / browser docs | TESTED | `docs/ARCHITECTURE.md` and per-subsystem pages. |
| Security documentation | IN PROGRESS | This file and `docs/IMPROVEMENTS.md` record limits; no threat model page yet. |
| Reproducible builds and checksums | VERIFIED | static toolchain build, `SHA256SUMS` in the release workflow. |
| Release gated on passing tests | VERIFIED | `Release ISO` runs the suites before publishing. |
| Current release | v1.1.5 | Desktop window resizing, moving and snapping, and a Settings window with a manual touchscreen switch, are 1.1.5; [RELEASE-1.1.5.md](RELEASE-1.1.5.md) records what changed. 1.1.4 (the bootable installer and dual boot) and 1.1.3 (networking policy, AP work queue) are published. |

## 15. Audits

Independent AI audits are run with the repository's auditor and stored under
`docs/audits/`. Scores are not targets: a category stays below 10/10 while a
gap above remains. The latest stored report is
[audit 3](audits/2026-12-05-audit-3.md); [audit 1](audits/2026-12-05-audit-1.md)
and [audit 2](audits/2026-12-05-audit-2.md) are also in the tree. Scores below
are from audit 3; it found no new correctness defect in the join-context fix
and explicitly said another correctness pass on this increment was not
worthwhile.

| Category | Latest score | Main reason |
|---|---|---|
| Kernel architecture | 6 / 10 | SMP bring-up and execve; still monolithic |
| Scheduling/concurrency | 5 / 10 | Priority scheduling on the BSP; APs idle |
| Memory/isolation | 4 / 10 | No COW, no ASLR, eager allocation |
| Security | 5 / 10 | SMAP off, no user/group model, no IOMMU |
| Boot/firmware | 7 / 10 | No MSI, PIC/PIT rather than APIC/HPET |
| Drivers | 4 / 10 | USB HID only, no mass storage, no GPU |
| USB | 3 / 10 | No EHCI/hubs/hotplug |
| Storage/filesystems | 6 / 10 | MBR/GPT, journalled spiralfs and an installer; root is still ramfs |
| Networking | 6 / 10 | Client TCP over IPv6 and a stateless firewall; no real Wi-Fi, DHCPv6 or NAT |
| Browser | 3 / 10 | No JavaScript, no WebP/SVG, subset CSS |
| Graphics/desktop | 4 / 10 | Software rendering, one display |
| Audio | 0 / 10 | Not implemented |
| User space | 2 / 10 | No libc, no dynamic linking, no users |
| Reliability | 4 / 10 | No fault injection, limited recovery |
| Performance | 2 / 10 | Most numbers unmeasured |
| Testing | 6 / 10 | 98 in-kernel checks, four vCPUs boot and run AP work; no fuzzing |
| Documentation | 6 / 10 | Accurate but incomplete |
| Completeness | 2 / 10 | Many NOT STARTED items above |

## How this file is updated

Every change that implements or verifies a requirement updates its row in the
same commit and names the command or CI job that proves it. A row moves to
VERIFIED only when that evidence is committed and reproducible; a row is never
marked VERIFIED because the code compiles.
