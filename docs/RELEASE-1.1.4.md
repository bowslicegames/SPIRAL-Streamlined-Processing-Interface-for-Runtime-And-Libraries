# Spiral OS 1.1.4

A bootable installer, with a dual-boot option.

## New

- **Bootable installer.** `install N yes` now writes a complete boot chain
  instead of only a data volume, and `install N dual yes` installs beside
  whatever is already on the disk. Three 16-bit/32-bit stages live in a raw
  boot partition, so no GRUB and no filesystem driver is needed to boot:
  `bootmbr.S` (446 bytes) reads a CRC-checked header, `bootmenu.S` validates
  it, offers the menu, loads each segment in 64 KiB chunks with a per-segment
  checksum through unreal mode, and `bootshim.S` builds the same page tables
  the ISO's stage 1 builds before entering long mode at 16 MiB. The layout is
  documented in `kernel/include/bootdisk.h` and `docs/INSTALL.md`.
- **Dual boot.** The dual form keeps the existing partition entries, saves the
  disk's MBR verbatim, and appends Spiral's boot and root partitions after the
  highest used LBA. It needs two free entries in the 16 the boot scan maps, so
  a fuller table is refused rather than guessed at. The menu offers `1) Boot the installed Spiral OS` and
  `2) Previous bootloader`, which replays the saved MBR with the current
  partition table, so the system that was there keeps booting. The original
  table entry and its data are untouched (the install test checks both).
- **Serial console in the boot loader.** The menu and every failure message
  are printed to COM1 as well as the screen, which is how the boot path is
  tested end to end and how a machine with no working display can be
  diagnosed. `boot: segment loaded` / `boot: entering the kernel` mark the
  stages.
- **Installed volume at boot.** When a partitioned disk is present the live
  store stands down and `subsys.c` mounts the installed root read-write, so
  `sync`, `app install` and the desktop autosave persist to the disk the
  machine booted from. `mount`, `df` and `store` name that partition by its
  entry in the table (`/dev/hda2` whole-disk, `/dev/hda3` dual), and installing
  over the running disk detaches the volume the way it detaches the store. If
  the table later grows past what the kernel maps, the boot says so instead of
  running from the ramfs without a reason. `install N ...` detaches the live store before writing,
  so installing to the boot disk is no longer refused.
- **`spiral-vm --boot-disk FILE`.** The first-party VMM can now start in real
  mode at 0000:7C00 and answer `int 10h/13h/15h/16h/1Ah`, so the boot chain is
  exercised without QEMU. Its `int 15h E801` answer reports the configured RAM
  instead of a constant, and BIOS teletype output is no longer mirrored to
  COM1 (the loader writes serial itself; `SPIRAL_VM_BIOS_SERIAL=1` restores
  the mirror for a sector without its own serial driver).
- **`make test-install`.** Installs on a blank disk, boots it, checks the menu,
  both segment checksums, the installed volume and the shell; then installs on
  a disk with a fake previous bootloader and one partition, boots both menu
  entries and checks that entry 2 runs the old MBR and does *not* boot Spiral.

## Tests

`make test` on spiral-vm (KVM): `SELFTEST: PASS 97/97`, including the
installer's whole-disk, dual-MBR and dual-GPT paths on RAM disks.
`make test-install`: `INSTALL: PASS (whole disk and dual boot install, boot and
chainload)`. The same 64 MiB image was booted under QEMU 8.2 with SeaBIOS, in
addition to `spiral-vm --boot-disk`; both printed the menu, both segment
checksums, the kernel banner, `installed volume /dev/hda2` and
`conch shell ready`.

## Fixes

- The installer's `verified` line now means what it says: every byte of the
  menu, both segments and the saved MBR is read back from the disk and
  compared, so a short write of the only component that draws the menu fails
  the install instead of passing it.
- Every dual-install refusal names its reason: a table with more than 14 used
  entries (16 minus Spiral's two, so the result can still be mapped at boot
  and its root found), a disk with no readable table, an MBR with fewer than
  two free slots (`install: hda uses a four-slot MBR and 1 slot(s) are free;
  dual boot needs 2`), or a disk too small for the layout. None of them writes
  anything, and `install` adds a one-line reason to the errno it prints.
- A dual install onto a table with more used entries than the planner can see
  is refused with a message and writes nothing; before, the planner believed
  the table ended at the sixteenth entry and could overwrite partitions and
  produce an invalid GPT — and with 15 or 16 entries it could "succeed" and
  then boot from the ramfs because its own root sat past the map.
- Stage 2 checks the header's CRC-32, so a header corrupted on the disk is
  reported instead of used.
- Stage 1 now reports to COM1 as well, and refuses to run if its patch field
  is not the installer's `SPBT` signature, so a stray copy of the sector says
  so rather than jumping into LBA 1.

- The unreal-mode trampoline used a data descriptor with a 64 KiB limit and a
  code descriptor with the wrong default operand size, so the first high copy
  faulted; both descriptors now describe a 4 GiB 16-bit code segment and a
  4 GiB data segment.
- A BIOS call may return with `DS` pointing at its own data (SeaBIOS leaves
  `DS=0x0010` after `int 10h`). The loader reloads `DS=0000` after every BIOS
  call and no longer restores `DS` from a real-mode selector, which had shifted
  every later variable access by 0x100.
- The boot menu now verifies that each chunk copy really reached its load
  address (`boot: kernel copy did not reach its load address`), which is what
  caught the descriptor bug.

## Limits

- The installed system boots through BIOS `int 13h`; UEFI machines still need
  the ISO's UEFI path, and `install` does not create an EFI system partition.
- Dual boot appends partitions; it does not shrink an existing one, it needs
  two free entries in the 16 the boot scan maps (so at most 14 used), and it
  offers one previous bootloader entry rather than a full menu of foreign
  systems.
- The kernel image must fit in the 4 MiB boot partition, and stage 2 and stage
  3 are capped at 8 KiB each by the build.
