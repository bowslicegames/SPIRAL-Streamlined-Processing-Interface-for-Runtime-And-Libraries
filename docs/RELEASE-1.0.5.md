# Spiral OS 1.0.5

This release hardens the part of the kernel that a user program touches
most: its own page permissions, its address space, the syscalls that manage
it, and the kernel threads that use it. It is a patch on 1.0.4, not 1.1.0.

## Kernel W^X instead of one RWX segment

1.0.4 loaded the kernel's text, rodata and data in a single RWX LOAD
segment, so NX never applied to the kernel itself. Now:

- `kernel/linker64.ld` emits three segments (`text PT_LOAD FLAGS(5)`,
  `rodata FLAGS(4)`, `data FLAGS(6)`); `readelf -lW build/kernel64.elf`
  shows `R E` / `R` / `RW`.
- `paging_protect_kernel()` splits the bootstrap 2 MiB identity pages over
  the kernel window into 4 KiB pages and sets text R-X, rodata R+NX and
  data/bss RW+NX, `CR0.WP` stays 1 so even ring 0 cannot write text.
- `paging_protect_kernel()` builds and fills each 4 KiB table while the
  2 MiB mapping it replaces is still installed, then swaps the page-directory
  entry and flushes that page, so no CPU can ever walk a half-built table
  (the first version zeroed the table into place and flushed at the end). It
  now returns a status; if a split cannot be allocated, boot prints
  `[warn] W^X: kernel page split incomplete` instead of `[ ok ]`.
- the boot line prints the resulting permissions and the self-test reads
  them back from the real page tables (`paging_query`).
- this immediately exposed a real bug: `kernel/isr.S` had been assembled
  into `.rodata` after the stub table, so with NX on, the first interrupt
  faulted with `vector 14` and a `cpu_saveland` RIP. It now starts with
  `.section .text`.
- it also exposed a latent double free: with kernel page tables now writable
  and owned by the kernel, `user_release_tables()` must not free the
  kernel-owned PD entries. `kernel_pd_owned[512]` records them, `pt_for()`
  refuses them and teardown frees only user frames.
- `CR4.SMEP` is enabled when CPUID offers it (`arch_smep_enabled()`);
  the self-test and the baseline check the real CR4 bit.

## Address spaces and resource ownership

- `munmap` (syscall 11) now releases the mapped frames instead of being a
  no-op.  Addresses outside the user window are refused with `-EINVAL`, and
  pages the kernel owns are left alone: only this process's own mappings are
  released.
- reaping a child used to `memset` its slot without touching its address
  space, so every `fork`/`exit`/`wait4` leaked its page tables and pages.
  The slot now destroys its address space and the self-test measures the
  frame count across a full fork/wait cycle.
- `syscall_yield()` turns the syscall frame into a saved process frame and
  runs another process; `sched_yield` (syscall 24) uses it instead of
  pretending to return success, and the result is delivered in `rax` when the
  process resumes.

## Syscall semantics

- `write` honours each descriptor's own offset, and `O_APPEND` only appends
  when the descriptor was opened with it (`write_fd`), `writev` uses the same
  rule per descriptor.
- `getrandom` returns the requested number of bytes from the arch generator
  (RDRAND/RDSEED mixed with SplitMix64, TSC only as a fallback) through the
  user-copy checks, instead of a TSC hash.
- `open`/`openat` keep the append flag, `fstat` reports character-device
  stat for fds 0-2, `access` checks the execute bit for X_OK, and
  `rt_sigaction`/`rt_sigprocmask`, `futex`, `rseq` and `prlimit64` return
  `-ENOSYS` instead of faking success, because signals and futexes are not
  implemented. `setsockopt`/`getsockopt` return `-EOPNOTSUPP` rather than a
  silent 0.
- `fork` preserves `rdi/rsi/rdx/r8/r9/r10` so the child returns 0 the way
  Linux does.

## Kernel threads

- `kthread_join()` reaps the slot; sequential create/join cycles used to
  exhaust the 8-slot table for the rest of the boot.

## Tests and hardware

`make test` now runs 68 in-kernel checks (from 61): kernel page
permissions, SMEP, entropy quality, `munmap` frames, address-space
reclamation, kernel-thread slot reuse and `sched_yield` were added, plus
a native `user/fsio.c` program that exercises descriptor offsets,
`O_APPEND`, `munmap`, `getrandom` and `access` through the Linux ABI, and
`user/yielddemo.c`, which forks, yields in the child and checks the POSIX
status the parent reaps.

```
SELFTEST: PASS 68/68
selftest: PASS
```

All of this runs in `spiral-vm` on KVM and is a virtual-model test: it
verifies the kernel's real code paths against the CPU's real instructions,
not physical hardware. The W^X and SMEP behaviour depends only on x86-64
architecture and is expected to behave the same on real hardware, but no
physical machine was available for this release; the remaining physical
validation is the same as 1.0.4 (boot, storage, USB, network, firmware).
