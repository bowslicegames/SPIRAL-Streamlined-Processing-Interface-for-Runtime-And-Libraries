# Compatibility

Three words are used precisely here:

* **runs** — the loader maps it and the CPU executes it (ring 3), using the
  implemented ABI subset.
* **inspects** — Spiral identifies the format, prints what it is, and says it
  cannot execute it. No pretending.
* **rejected** — a loader exists but refuses this variant with a specific error.

`file` and `compat` in the shell report the same information at runtime.

## Summary

| Platform | Format | Runner | Status |
|---|---|---|---|
| Linux | ELF64 x86_64, static | `linux-elf` | **runs** (syscall subset) |
| Windows | PE32+ x86_64 | `windows-pe` | **runs** (Win32 subset) |
| macOS | Mach-O 64 x86_64 | `darwin-macho` | **runs** (BSD syscall subset) |
| iOS / iPadOS | Mach-O 64 **ARM64** | — | **inspects** (no ARM64 application loader) |
| Android | APK / DEX (Dalvik) | `android-dex` | **runs** (DEX VM subset) |
| Samsung (phones) | Android APK | `android-dex` | **runs** via the APK path |
| Samsung (Tizen) | TPK / WGT | `tizen-container` | **inspects** |
| Debian/Ubuntu | `.deb` | `package` | **inspects** (ar + control) |
| Fedora/RHEL/SUSE | `.rpm` | `package` | **inspects** (header) |
| Spiral package | manifest + binary under `/apps` | `app install` | **runs** if the payload is a runnable format |
| Generic | ZIP | `none` | **inspects** |

The separate aarch64 kernel in `arm64/` is a platform bring-up (see
[ARM64.md](ARM64.md)); it does not load or execute any of the application
formats below. "No ARM64 execution" in this document means no ARM64
**application** execution, not that Spiral cannot run on an ARM64 CPU.

## Linux

**Runs:** static `ET_EXEC` ELF64 for `EM_X86_64`, no interpreter.
Programs keep their link-time addresses (`0x400000`, stack near `0x80000000`),
so ordinary `-static -no-pie` binaries work unmodified.

Implemented system calls (Linux x86_64 numbers):

```
read write open openat close lseek fstat newfstatat mmap mprotect munmap brk fork wait4
ioctl writev access nanosleep sched_yield getpid getppid gettid exit exit_group
uname getcwd chdir getuid geteuid getgid getegid arch_prctl set_tid_address
clock_gettime getrandom futex rseq prlimit64 rt_sigaction rt_sigprocmask
```

Notes:

* `fork` is implemented with a page-by-page address-space copy and a 16-slot
  round-robin timer scheduler. `wait4` blocks and reaps a zombie child with a
  POSIX `(status & 0xff) << 8` wait status; `WNOHANG` is supported. `clone` with
  shared memory and threads are **not** implemented.
* Dynamic executables (`PT_INTERP`) are **rejected** with
  `dynamic linker (PT_INTERP) is not supported`, because there is no ld.so.
  This is a deliberate fail-fast, not a silent mis-load.
* `syscall` and `int 0x80` both reach the same dispatcher and use the same
  64-bit ABI (`rax` number, `rdi/rsi/rdx/r10/r8/r9` arguments). The i386
  `ebx/ecx/edx/esi/edi/ebp` convention and 32-bit syscall numbers are not
  provided.
* `futex`, `rseq` and `rt_sig*` are accepted as no-ops/subset behaviour so that
  simple programs that probe them do not abort. They do not provide real
  threading or signal delivery.
* `/bin/hello` and `/bin/fault` are genuine static ELF64 programs built from
  `user/hello.c` and `user/fault.c` with no libc.

**Networking:** the socket ABI is implemented on top of the same stack the
Network window uses: `socket` (AF_INET, SOCK_STREAM/SOCK_DGRAM), `connect`,
`accept`, `bind`, `listen`, `sendto`, `recvfrom`, `shutdown`, `getsockname`,
`getpeername` and `setsockopt`/`getsockopt` (accepted, no options modelled).
Sockets are blocking; `poll`, `select`, `epoll` and non-blocking mode are not
implemented, and there is no `getaddrinfo`/resolver library, so a program must
resolve names itself (or connect to a literal address). A timed-out blocking
`read`/`write` returns `-EAGAIN`; `shutdown` sends FIN and keeps the descriptor
open (the read half is not closed separately). Connections to `127.0.0.1` or
the machine's own address are delivered locally. IPv6 provides link-local and
SLAAC global addresses, loopback, ICMPv6 echo, neighbour discovery, router
solicitation/advertisements and UDP6; QEMU's user-network router is tested in
`make test-net`. IPv6 TCP, DHCPv6 and real LAN/Internet upstream routing are
absent.
No raw sockets,
`sendmsg`/`recvmsg` scatter-gather or `socketpair`.

**Not supported:** 32-bit ELF, ARM64 ELF (the arm64 bring-up has no user mode),
shared libraries, user threads,
signals with handlers, `io_uring`, `epoll`, `poll`/`select`, non-blocking
sockets, IPv6 TCP/DHCPv6/upstream routing, raw sockets and TLS.

## Windows

**Runs:** PE32+ (`0x20B`) for machine `0x8664`, console subsystem, importing
only the implemented kernel32 entry points. Imports are bound to user-mode
thunks at `0x800000`; the thunk traps into the Win32 persona.

| API | Behaviour |
|---|---|
| `ExitProcess` | ends the process with the given status |
| `GetStdHandle` | returns 1 (stdout) or 2 (stderr) |
| `WriteFile`, `WriteConsoleA` | writes the buffer to the process stream |
| `GetCommandLineA` | pointer to the command line at `0x801000` |
| `Sleep` | PIT-backed sleep |
| `GetTickCount64` | milliseconds since boot |
| `GetLastError`, `SetLastError` | per-process error slot |
| `VirtualAlloc` | anonymous user pages from `mmap_next` |
| `GetModuleHandleA` | image base (`NULL` name) |
| `GetProcAddress` | resolves the same Win32 table |
| `lstrlenA` | string length |

`build/root/bin/hello.exe` is a hand-built PE32+ image with a real import
directory, IAT and ILT (`tools/mkpe.py`), not a fake.

**Not supported:** DLL loading, the NT native API, SEH, TLS callbacks, the
registry, COM, GUI (`user32`/`gdi32`), ARM64 or 32-bit PE.

## macOS

**Runs:** Mach-O 64-bit x86_64 with `LC_SEGMENT_64`/`LC_MAIN`, using raw BSD
syscalls (`exit`, `read`, `write`, `close`, `chdir`, `getpid`, `getuid`,
`geteuid`, `getgid`, `getegid`, `access`). A minimal loader sets up the stack
and jumps to the entry; there is no dyld.

`build/root/bin/hello.macho` is a real Mach-O 64 image (`tools/mkmacho.py`).

**Not supported:** dyld/dylibs, Objective-C runtime, Cocoa/AppKit, code
signing, ARM64, universal ("fat") binaries beyond classification.

## iOS and iPadOS

iOS and iPadOS application binaries are **ARM64** Mach-O images that depend on
UIKit, dyld and the platform security model. Spiral now runs a small aarch64
kernel on QEMU virt (see [ARM64.md](ARM64.md)), but it has no ARM64 application
loader, no iOS frameworks and no code-signing support, so app binaries are
**inspected and classified, not run**. Saying otherwise would be false.

What does work: an x86_64 Mach-O built against the BSD syscall subset runs
through the Darwin personality (the same path as macOS). An ARM64 iOS binary
can be installed with `app install`; it is catalogued and listed in the
launcher with an `INFO` badge and a note that it cannot be executed.

## Android

**Runs:** an APK whose `classes.dex` is a stored ZIP entry, or a bare `.dex`
file with magic `dex\n035\0` (036–039 headers are accepted for parsing).

The in-kernel DEX VM parses the header, string/type/proto/field/method tables,
`class_data`, and `code_item`s, then interprets:

* moves (`move`, `/from16`, `/16`, wide/object variants, `move-result*`)
* constants (`const/4`, `/16`, `/high16`, `const-string`, `/jumbo`)
* branches (`goto`, `/16`, `/32`, `if-eq/ne/lt/ge/gt/le`, `if-*z`)
* comparisons and integer arithmetic in 3-address, 2-address, `/lit16` and
  `/lit8` forms (`add`, `sub`, `mul`, `div`, `rem`, `and`, `or`, `xor`, `shl`,
  `shr`, `ushr`)
* field access for `System.out` (`sget-object`)
* calls: `invoke-virtual/super/direct/static/interface` and `/range`
* `return`, `return-void`, `check-cast`, `monitor-enter/exit` (no-ops)

`java.io.PrintStream.print/println` is implemented for strings and integers, so
console-style apps produce output.

**Not supported:** ART/AOT, JNI, native `.so` libraries, the Android framework
(activities, views, Binder, `android.*` APIs), resources, deflated APK entries
(the reader requires stored entries), multi-dex.

The demo APK (`tools/mkdex.py`) contains a genuine `classes.dex` with a SHA-1
signature, Adler-32 checksum, sorted string/type/proto/method tables, a map
list, and a `main()` that prints a string, loops 1..5, and prints `15`.

## Samsung

Samsung Galaxy phones run Android, so the Android APK path above applies.
Tizen packages (`.tpk`, `.wgt`) are recognised, their metadata is reported, and
they are **not executed** — there is no Tizen runtime (EFL, Web app framework).

## Installing and running packages

`app install FILE` is Spiral's native package path. It identifies the binary,
copies it to `/apps/<slug>/`, writes an `app.conf` manifest (name, platform,
runner, runnable flag) and commits the filesystem to the disk store:

```
conch:/ app install /bin/hello.exe
installed Hello: PE32+ (Windows (x86_64)) -> /apps/hello/hello.exe
  saved to disk
conch:/ app run hello
hello from a Windows PE32+ binary (imports bound by Spiral)
```

`app list`, `app info NAME` and `app remove NAME` manage the registry; the
desktop launcher shows each package with a `RUN` or `INFO` badge. Installation
persists when an ATA disk is attached; without one, `/apps` is RAM-only. The
registry holds up to 32 packages, each binary up to 4 MiB.

To bring a file from the host, build with `APPS_TAR` and publish a tar through
the test machine's fw_cfg device (the normal boot does not require it):

```sh
tar -C /path/to/apps -cf /tmp/apps.tar hello.exe tool.elf
make run-disk APPS_TAR=/tmp/apps.tar
conch:/ app run tool
```

The boot copies `opt/spiral/apps` into `/home/user/import` (2 MiB blob limit)
and installs its executable top-level files; `app import` re-scans them. This is a host-to-guest transfer,
not a Windows/macOS filesystem driver.

The installer copies one self-contained binary. It does not resolve
dependencies, run install scripts, unpack `.deb`/`.rpm` payloads, check
signatures or update packages.

Those distro packages are identified by magic and described (archive/header
type, payload hints) but **not installed**: Spiral has no dpkg/rpm database,
no shell script sandbox, no dynamic linker and no distro libraries. Installing
one would produce a binary that could not run.

## What will not work (and why)

| You might try | Result |
|---|---|
| `chrome`, `firefox`, `photoshop.exe` | rejected: needs DLLs, a GUI stack and TLS |
| a dynamically linked Linux binary | rejected: no dynamic linker |
| `app.ipa` / an ARM64 iOS app | inspected: no ARM64 application loader, no UIKit |
| a Google Play APK with native libs | rejected: no JNI/native execution |
| `apt install`, `rpm -i` | not supported: no distro package format, dependencies or dynamic linker |
| `app install ./tool.exe` | supported if it imports only Spiral's Win32 subset |
| Docker containers | not supported: no namespaces/cgroups |

The value here is architectural: a single small kernel that can host several
foreign ABIs in ring 3, with honest reporting of the boundary.
