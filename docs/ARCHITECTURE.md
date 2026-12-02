# Spiral OS architecture

This document describes how the machine gets from a Multiboot handoff to a
ring-3 process running a Linux, Windows, Darwin or Android binary, and back.

## 1. Boot chain

### Stage 1: `kernel/boot32.S` (32-bit, Multiboot1)

QEMU's `-kernel` loader and GRUB both require a 32-bit entry for a Multiboot1
image, while the kernel is 64-bit. The build therefore produces a two-stage
image:

1. `build/spiral.elf` is a 32-bit ELF linked at `0x00100000` containing
   `boot32.o` plus the 64-bit kernel as an embedded binary blob
   (`kernel64.bin`, linked at `0x01000000`).
2. `boot32.S` passes the Multiboot handoff registers through (`kmain` warns on
   any magic other than `0x2BADB002`), copies the blob to `0x01000000`,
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
-> input -> compat -> shell
```

Then either the self-test (`SPIRAL_SELFTEST`) or the `conch` prompt.

## 2. Memory

* **Kernel window.** The kernel is linked at `0x01000000`; the bootstrap
  identity map covers 16–64 MiB, which includes `.text`, `.data`, `.bss`, the
  4 MiB heap and the 8 MiB frame arena.
* **Frames.** `page_alloc`/`page_free` manage 2048 frames of 4 KiB (8 MiB) from
  a static arena with a bitmap. `page_alloc` zeroes frames; `page_free` panics
  on invalid or double frees.
* **Heap.** A 4 MiB first-fit allocator with coalescing, split, `kmalloc`,
  `kzalloc`, `krealloc`, `kfree`, plus `heap_selfcheck()`.
* **User address space.** One kernel page table is shared by all processes
  (single CR3). `user_ensure(va, len, prot)` walks/creates the four levels,
  allocates frames, and records `(va, pa)` in `umaps[]`. `user_reset()` clears
  every recorded PTE, frees the frames, and releases empty page tables.
  PTEs are compared with `PTE_ADDR_MASK` (`bits 12..51`) so the NX bit and
  permission flags are never mistaken for part of the frame address.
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
   loader maps the image, stack, thunks, cmdline; sets entry/user_rsp
   cpu_saveland(&kernel_return)      /* records RIP, RSP, callee-saved regs */
   arch_enter_user(entry, user_rsp, kernel_stack_top)
        iretq -> ring 3
   ... program runs; syscalls and IRQs re-enter the kernel ...
   proc_exit() / proc_user_fault()
   cpu_longland(&kernel_return)      /* jumps back to proc_run, rax = 1 */
   user_reset(); return exit_code
```

`cpu_saveland` stores the resume RIP **inside the context**, not only on the
stack, because the subsequent `call arch_enter_user` would otherwise overwrite
the return-address slot. `arch_enter_user` switches to its own kernel stack for
the same reason.

There is no scheduler: exactly one foreign process runs at a time, cooperatively,
while the shell waits. `ps` reports the shell (ring 0) and the current process.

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
* No Objective-C runtime, no dylibs, no Cocoa, no ARM64.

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
  path resolution relative to `cwd`.
* `stream_t` abstracts files, pipes (64 KiB to start, growing to 4 MiB), the console, and null
  sinks. Builtins and processes write through streams, which is what makes
  `cmd > file`, `cmd | cmd` and captures in the self-test work uniformly.

## 8. Shell (`kernel/shell.c`)

Tokenizer (quotes, escapes, `$VAR`, `${VAR}`, `$?`, `$PWD`, `$0`, `$$`),
glob expansion (`*`, `?`) against the ramfs, pipeline construction, redirection
(`>`, `>>`, `<`), `;` / `&&` / `||` lists, aliases (recursion-limited), history
and line editing with completion. 48 builtins plus external execution through
`proc_run`. See [SHELL.md](SHELL.md).

## 9. Self-test

`kernel/selftest.c` runs 34 checks in-kernel: heap integrity (48 allocations
with split/coalesce), frame allocator zeroing, initrd unpacking, shell echo,
pipeline, redirection, globbing, `&&`, `||`, variables, each of the four
personalities, input redirection, fault isolation, binary identification, the compatibility matrix,
the help index, the soft-reboot registry (single restart, rolling restart,
shell survival through a restart), the desktop and its window state, the
desktop's own framebuffer/panel/on-screen-keyboard checks, and a final heap
consistency check. `scripts/test.sh` builds with
`-DSPIRAL_SELFTEST`, runs QEMU with `isa-debug-exit`, and checks for
`SELFTEST: PASS`.

## 10. Display, input and restartable sections

### Framebuffer and compositor

`gfx_init` asks the Multiboot loader for a linear framebuffer and, if there is
none, programs Bochs VBE through the DISPI ports (QEMU stdvga); no VBE
real-mode call is needed. The mode is 1024x768x32 and the framebuffer is
reached through the kernel's 2 MiB pages. `gfx.c` provides clipped fills,
lines, rounded frames, 8x8 text from `font8x8.c`, and save/restore of the
small rectangle under the pointer.

`desktop.c` owns the screen: a 28 px panel, three windows (terminal, system,
sections), title-bar dragging, focus, an on-screen keyboard and the pointer.
There is no back buffer and no timer-driven repaint: every change marks
dirty rectangles, and `desktop_present` returns immediately when none are
pending. The terminal window is a `STREAM_WINDOW` stream that also mirrors
its output to COM1, so a headless serial session sees the same lines.

### Input

`input.c` turns PS/2 scancodes, 4-byte IntelliMouse packets and the COM2
touch protocol into one `in_event` queue plus a pointer queue. IRQ1 and IRQ12
both run the same 8042 dispatcher, which routes each byte by status bit 5
(auxiliary data) instead of trusting the interrupt number; the 1 kHz timer
polls the controller as well, so a queued byte is always consumed. Taps,
drags and long presses are synthesised from the touch stream and fed to the
same pointer path as the mouse.

### Restartable sections

`subsys.c` holds the section table: id, description, `start()`, optional
`quiesce()`, and a `core` flag. Restarting a section detaches the old state
and replays the same `start()` the boot used. `softboot <id>`, the sections
window and `softboot rolling` all go through `subsys_restart`, which records
the duration (TSC), the restart count and the last result per section.
`softboot rolling` pumps input and the compositor for 50 ms three times
between sections, so the machine keeps serving while the restart walks the
table. `core` (paging, heap, PIC/PIT) has no start path and is reported as
not restartable rather than pretended. See [DESKTOP.md](DESKTOP.md).
