# Installing Spiral

`install` turns a disk into a machine that boots Spiral on its own. It writes
the partition table, the root filesystem, and the whole boot chain, then reads
the result back and proves it is bootable before it returns. The live
environment is never needed again after the first reboot.

Two layouts are supported:

| Command | What happens |
|---|---|
| `install N yes` | Erase disk `N` and use the whole disk for Spiral. |
| `install N dual yes` | Keep the disk's existing partitions and MBR, and add Spiral at the end of the disk. The boot menu then offers both. |

Run `install` with no arguments to see the disks and the two forms of the
command. The second word after the disk name is the confirmation: nothing is
written until `yes` is present, so `install 0` only prints what it would erase.

```
conch:/ install
block: hda ide SPIRAL VIRTUAL DISK, 64 MiB (131072 sectors), 512-byte sectors
usage: install N yes       - erase disk N and install a bootable system
       install N dual yes  - keep what is on disk N and add Spiral
```

## What gets written

The layout is two partitions and no filesystem driver in the boot path:

```
LBA 0            stage 1 (446 bytes): reads the boot header, loads stage 2
boot partition   +0     boot header (magic "SPBOOT01", segment table, CRC)
                 +1     stage 2, 16 sectors: menu, unreal-mode loader
                 +17    the disk's original MBR, saved verbatim
                 +32    stage 3 shim, 16 sectors: page tables, long mode
                 +48    the kernel image, read from the running kernel's memory
root partition   spiralfs: the live VFS tree, /etc/install.conf, 128 files
```

The whole-disk form writes a GPT with a 4 MiB boot partition and a spiralfs
root that takes the rest of the disk up to 256 MiB; what is left over stays
unpartitioned. The dual-boot form keeps what is on the disk:

* the existing partition entries are never moved or renumbered (the installer
  maps up to 16 entries, and dual boot must leave two of them free, because
  the end of the table decides where the new partitions go and the boot scan
  has to be able to map the result);
* the original MBR is saved and replayed from the menu, so a disk that booted
  another system keeps booting it;
* Spiral's two partitions are appended after the highest used LBA, aligned to
  2048 sectors.

In dual mode the data in the existing partitions is never written. What does
change is the table itself (LBA 0 on an MBR disk, or the protective MBR plus
the primary and backup GPT headers and entry arrays on a GPT disk), the saved
copy of the old MBR, and the two new partitions. A four-slot MBR with three or
four entries in use has no room for two more, so dual boot is refused with the
free-slot count and nothing is written; `install N yes` remains.

## The boot menu

Stage 2 prints a five-second menu on the screen and on COM1 at 115200 8N1:

```
Spiral boot menu

Spiral OS 1.1.5
  1) Boot the installed Spiral OS
  2) Previous bootloader (the disk's old MBR)

Select 1 or 2; entry 1 boots automatically.
```

`1` (or no key) boots Spiral. `2`, offered only when a previous bootloader was
saved, hands control to the disk's old MBR with the current partition table, so
the system that was installed before keeps working. The menu accepts the key at
any point during the countdown; the length is stored in the boot header
(`menu_ticks`), and 0 means the default of 91 BIOS ticks (5 s).

If a boot fails, the reason is printed on both the screen and COM1:
`boot: disk read failed`, `boot: kernel image checksum mismatch`,
`boot: kernel copy did not reach its load address`, `boot: no valid Spiral boot
header`, `boot: stopped`.

## Booting the installed disk

Stage 1 checks its own patch field (`SPBT`, so a copy that the installer never
patched stops with a message instead of reading LBA 1), loads stage 2 and jumps
to it. Stage 2 checks the header's magic, version, segment count and CRC-32,
then for each segment in the header reads the image in 64 KiB chunks,
checksums it while copying it to its load address, and compares the total
against the header. Stage 1 and stage 2 both print to the screen and to COM1. The high copies use unreal mode:
the data-segment limits are raised in protected mode and the CPU returns to
real mode, so 32-bit offsets reach above 1 MiB while `int 13h` still does the
disk I/O. Stage 3 builds the same page tables the ISO's stage 1 builds (0–2 MiB
for itself, 16–64 MiB for the kernel), enables PAE, long mode and NX, and jumps
to the kernel at 16 MiB with the Multiboot registers set.

The kernel then finds the installed root filesystem by walking the partition
table, mounts it read-write and reports:

```
[ ok ] installed volume /dev/hda2: root filesystem loaded from the disk
```

The number is the partition's index in the table, so a whole-disk install
reports `hda2` (boot, root) and a dual-boot install `hda3` (the previous
system's partition, boot, root). `sync`, `app install` and the desktop
autosave then write to that volume instead of the snapshot store, and `mount`,
`df` and `store` report it as the root filesystem.

## Verification performed by `install`

Before printing `install: bootable`, the installer reads the result back from
the disk and compares it with what it meant to write: the header (magic,
version, CRC, segment LBAs and checksums), every sector of the stage-2 menu
against the blob, both segments (checksummed as they are read back), the saved
previous MBR byte for byte when one was kept, and stage 1 with this install's
boot LBA patched in. It then re-mounts the spiralfs volume from scratch and
reads `/etc/install.conf`. A short write anywhere fails the install instead of
reporting a bootable disk. `make test-install` goes further and boots the
disk: see below.

## Testing the installer

```
make test-install
```

builds an image, installs onto a blank 64 MiB disk, boots that disk and checks
for the menu, both segment loads, the installed-volume line and the shell. It
then fills a second disk with a fake previous bootloader and one partition,
installs with `dual`, verifies that the first partition entry and its data are
untouched, boots the disk twice — once with no key and once typing `2` — and
checks that the first run reaches the shell while the second prints the fake
bootloader's banner; the booted system also has to report its root volume from
`mount`, `df` and `store`. The disk runs under `spiral-vm --boot-disk`, which
starts in real mode like firmware and answers `int 10h/13h/15h/16h/1Ah`; that
VMM needs `/dev/kvm`, so the test prints a skip and exits 2 on a host without
it. It is not part of the `Release ISO` workflow, which has no KVM and does not
boot disks.

A BIOS boot of the same image under QEMU with SeaBIOS was also used during
development; the serial log showed the menu, both segment checksums, the kernel
banner, `installed volume /dev/hda2` and `conch shell ready`.

## Limits

* The boot partition reserves 8 KiB for stage 2 and 8 KiB for stage 3; the
  build fails if either grows past it.
* The kernel must fit between the shim and the end of the boot partition
  (currently about 4 MiB).
* Only one disk is installed at a time, and only whole-disk or append-style
  dual boot is offered; there is no shrinking of existing partitions.
* Dual boot needs an existing table and two free slots in it: it refuses a
  disk without a readable table, a GPT with more than 14 used entries (16
  entries minus Spiral's two), and an MBR with fewer than two empty slots, in
  every case before writing anything and with the reason and the alternative
  printed.
* The installed system boots through BIOS `int 13h`; UEFI machines need the
  ISO's UEFI path (`make iso`), not `install`.
* `install` writes the live tree as it is; reboot first if the tree should
  start from the fresh image.
