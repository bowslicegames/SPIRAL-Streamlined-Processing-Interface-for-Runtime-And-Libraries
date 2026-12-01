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
| iOS | Mach-O 64 **ARM64** | — | **inspects** (no ARM64 execution) |
| Android | APK / DEX (Dalvik) | `android-dex` | **runs** (DEX VM subset) |
| Samsung (phones) | Android APK | `android-dex` | **runs** via the APK path |
| Samsung (Tizen) | TPK / WGT | `tizen-container` | **inspects** |
| Debian/Ubuntu | `.deb` | `package` | **inspects** (ar + control) |
| Fedora/RHEL/SUSE | `.rpm` | `package` | **inspects** (header) |
| Generic | ZIP | `none` | **inspects** |

## Linux

**Runs:** static `ET_EXEC` ELF64 for `EM_X86_64`, no interpreter.
Programs keep their link-time addresses (`0x400000`, stack near `0x80000000`),
so ordinary `-static -no-pie` binaries work unmodified.

Implemented system calls (Linux x86_64 numbers):

```
read write open openat close lseek fstat newfstatat mmap mprotect munmap brk
ioctl writev access nanosleep sched_yield getpid getppid gettid exit exit_group
uname getcwd chdir getuid geteuid getgid getegid arch_prctl set_tid_address
clock_gettime getrandom futex rseq prlimit64 rt_sigaction rt_sigprocmask
```

Notes:

* `fork`/`clone` are **not** implemented; there is one process at a time and no
  scheduler.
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

**Not supported:** 32-bit ELF, ARM64 ELF, shared libraries, threads, signals
with handlers, `io_uring`, `epoll`, networking sockets.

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

## iOS

iOS application binaries are **ARM64** Mach-O images that depend on UIKit, dyld
and the iOS security model. Spiral has no ARM64 execution mode, no iOS
frameworks and no code-signing support, so iOS binaries are **inspected and
classified, not run**. Saying otherwise would be false.

What does work: an x86_64 Mach-O built against the BSD syscall subset runs
through the Darwin personality (the same path as macOS).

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

## Packages

`.deb` and `.rpm` files are identified by magic and described (archive/header
type, payload hints). They are **not installed**: Spiral's filesystem is an
in-memory ramfs populated from the initrd, with no block device or package
database.

## What will not work (and why)

| You might try | Result |
|---|---|
| `chrome`, `firefox`, `photoshop.exe` | rejected: needs DLLs/GUI/network stack |
| a dynamically linked Linux binary | rejected: no dynamic linker |
| `app.ipa` / an ARM64 iOS app | inspected: no ARM64 mode, no UIKit |
| a Google Play APK with native libs | rejected: no JNI/native execution |
| `apt install`, `rpm -i` | not supported: no disk, no package manager |
| Docker containers | not supported: no namespaces/cgroups |

The value here is architectural: a single small kernel that can host several
foreign ABIs in ring 3, with honest reporting of the boundary.
