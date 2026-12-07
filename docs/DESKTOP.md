# The Spiral desktop, input devices and soft reboot

Spiral boots to one of two surfaces: the text console when no linear
framebuffer is available, or the desktop when there is one. This document
covers the desktop, its input paths, persistent storage and the restartable
sections behind the Sections window.

## What is on screen

```
+------------------------------------------------------------------+
| [T] Terminal                                     _  []  x        |
|  Spiral OS 1.1.4 desktop                                         |
|  conch:/ _                                    +----------------+  |
|                                               | Files          |  |
|                                               | Up Home New    |  |
|                                               | welcome.txt    |  |
|                                               +----------------+  |
|                                               | System         |  |
|                                               | heap, disk ... |  |
+------------------------------------------------------------------+
| APPS  Terminal  Files  System  KBD  SET  7M DISK  13:46 |
+------------------------------------------------------------------+
```

* **Taskbar** (40 px, bottom): the `APPS` button, a pill per open window while
  they fit (the focused window keeps one when space runs short), `KBD`, `SET`,
  the disk indicator and the CMOS clock and date. Clicking the
  active pill minimises that window; clicking a dimmed pill restores it.
  Clicking the disk indicator opens System; `SET` opens Settings; `KBD`
  toggles the on-screen keyboard. The right cluster (`KBD`, `SET`, disk and
  clock) is reserved before any window pill, and the pills shrink to icons on
  narrow frames. The taskbar is laid out down to around 410 px; below that it
  cannot fit all of its controls. When the pills would not fit, the focused
  window keeps its pill.
* **Windows**: Terminal, Files, Editor, System, Sections, Network, Browser and
  Settings. Each has a title bar with the app icon and three 20x20 buttons:
  yellow minimises, green toggles maximise, red closes; the button under the
  pointer is highlighted. Drag the title bar to move a window; double-click it
  to maximise or restore. A maximised window fills the work area above the
  taskbar, and dragging or resizing it restores the previous size first: a
  title drag puts the pointer back on the same part of the title bar, and an
  edge drag continues from the restored window's nearest edge.
* **Resizing**: every window resizes from its four edges and four corners. The
  grab band is 8 px inside the frame (plus the 2 px outside), and the
  bottom-right corner has a visible three-line grip that brightens under the
  pointer. Windows keep a per-app minimum size and clamp to the work area; the
  cursor changes to the matching horizontal, vertical or diagonal arrow.
  Content is clipped to the window frame, so a short window never paints text
  over the desktop or its neighbour, and a drag repaints only the old and new
  rectangles instead of the whole screen.
* **Snapping**: while a title is dragged, the top edge previews a full-work-area
  tile and the left/right edges preview half-screen tiles. Release to apply.
  Snapping can be turned off in Settings.
* **Open positioning**: the initial layout puts the terminal on the left, Files
  top right and System under it; Editor, Sections, Network, Browser and
  Settings open centred on first use. Settings can restore the opening layout
  without closing any window.
* **Pointer**: an arrow saved and restored from the framebuffer, so moving it
  does not repaint the window underneath.

The window manager is a z-ordered list. Clicking any part of a window raises
and focuses it, and the keyboard follows that focus. There is no compositing
or back buffer: see [Efficiency](#efficiency).

## Launcher

`APPS` opens a modal launcher card with:

* one tile for each built-in app (Terminal, Files, Editor, System, Sections,
  Network, Browser) and one for every installed package under `/apps` (the
  registry holds 32);
* a search field: typing filters by name or slug;
* a four-column grid at 1024 px (three below 900 px) showing at most 16 tiles;
  arrow keys move and scroll through every entry, and the footer shows the
  visible range (`5-18 of 18`) when there is more than one page; the mouse
  wheel pages it too. `Enter` launches and `Esc` closes;
* a badge per tile: `APP` for built-ins, `RUN` for a package Spiral can
  execute, `INFO` for a package it can only catalogue.

Clicking a package tile runs `app run <slug>` through the shell and shows a
toast. In an `APPS_TAR` build, a host tar published with
`-fw_cfg name=opt/spiral/apps,file=apps.tar` is unpacked into
`/home/user/import`, and its executable files are installed at boot. Registry
and package details are in [COMPATIBILITY.md](COMPATIBILITY.md).

## Files

Files starts in `/home/user` and shows directories first, then files, sorted
case-insensitively. Each row has an icon and, for files, its size. The first
toolbar row has `Up`, `Home` and `New` with the path; the second has
`New folder`, `Rename`, `Delete` and `Install` for the selected item, and the
third has `Copy`, `Cut` and `Paste`. Inside `/apps/<name>` the Install button
becomes `Uninstall`.

* Click a directory to enter it, or a file to open it.
* A runnable binary starts through its personality; a text file opens in the
  editor; anything else gets a toast naming its format.
* Keys: arrows select, `Enter` opens, `Delete` removes, `Backspace` goes up.
* The wheel scrolls the list.
* `New folder` creates `folder` (or `folder-N`) here; `Delete` removes the
  selected file or empty folder (the non-empty and system folders are refused).
* `Rename` turns the action row into a name field pre-filled with the selected
  file's name; `Enter` commits, `Esc` cancels. Files are copied to the new name
  and the old name is removed; empty folders can be renamed too.
* `Copy`/`Cut` remember the selected file, then `Paste` writes it into the
  folder currently open (`Cut` removes the original after a successful copy).
  Folders are not copied yet.
* `Install` runs the same package install as `app install` on the selected
  folder or file, so a bundle dropped in `/home/user` can be installed without
  the shell. Browsing into an installed app changes the button to `Uninstall`,
  which removes that package the way `app remove` does.
* `New` creates `untitled.txt` (or `untitled-N.txt`) in the current directory
  and opens it in the editor.
* The footer shows the item count and `auto-save on` when a disk store is
  active and the last write succeeded, `save failed` after a failed commit,
  or `RAM only` when the machine booted without a disk.

## Editor

The editor loads files up to 16 KiB. `F6`, the launcher tile, or opening a text
file in Files shows `/home/user/welcome.txt` rather than an empty buffer.

* Type to insert; arrows, `Home`, `End`, `Backspace` and `Delete` edit.
* `Ctrl+S` or the `Save` button writes the file and immediately commits the
  whole filesystem to the disk store (when one is attached). A toast reports
  `Saved to disk`, `Saved in RAM (disk write failed)` or
  `Saved in RAM (no disk attached)`.
* `New` creates a file in `/home/user` and loads it.
* Opening another file or closing the editor first saves a modified buffer. If
  that save fails, the editor stays open instead of discarding the text.
* The status bar shows the byte count and `modified` / `saved`, and
  `Ctrl+S saves`.
* There is no syntax highlighting, word wrap or undo. The buffer is a fixed
  16 KiB array; a larger file is refused with a toast.

## Network

Network is the graphical form of every `ip`, `ping`, `http` and `netstat`
operation. It shows the e1000 model, MAC, link state and IRQ, the address with
prefix and DHCP state, gateway, resolver and lease, and packet/byte counters.

* **Configuration**: the three fields are address/prefix, gateway and DNS.
  Click one, type and press `Enter` (or `Apply`) to install a static address;
  `Renew DHCP` asks for a lease and refreshes the fields.
* **Firewall**: `Inbound: open/blocked` applies the inbound default and rules
  to all inbound packets.  Replies to an allowed outbound TCP/UDP flow (DNS,
  HTTP, DHCP) are admitted by a 32-entry reverse-flow table for 120 s unless an
  explicit inbound drop rule matches; unsolicited inbound packets follow the
  rules and the default.  `Outbound: open/blocked` is the outbound default, so
  it blocks DHCP too unless a rule allows it.  `ICMP: allowed/blocked` covers
  IPv4 echo and IPv6 echo requests; ICMP errors, IPv6 neighbour discovery and
  router advertisements are exempt from the direction defaults, while explicit
  `fw` rules still drop them.  The same policies are available as
  `ip fw` and the full rule table as `fw`; both go through the same engine.
* **Ping**: a host or literal address, three echo requests, and the reply
  count with an average round-trip time in the window.
* **Web server**: `Start`/`Stop` serves the root field on the port field
  (both editable; default `/home/user/www` and 8080); `Set` applies a new root,
  and the window shows the listening state, hit count and root.
* **Connections**: every open socket that fits (the table holds 12) with type,
  local port, peer and TCP state; `Open Browser` opens the browser window.
* **Loopback**: `localhost`, `127.0.0.1` and the machine's own address reach
  local services, so the Browser can open the built-in server.

The window refreshes its counters once a second while open. None of these
controls needs the terminal; the same settings are available as shell
builtins for scripts and headless use.

## Browser

The Browser is a graphical page engine. The tab strip holds three tabs, the
toolbar has back, forward, reload, stop, `Home` and a star, the address field
loads on `Go` or `Enter`, and a find bar highlights matches. The status line
reports `HTTP <status> - <bytes> - <content type>`, the TLS version/cipher for
`https://`, or the failure. Pages are laid out at the viewport width and
painted with the built-in 8x8 font; the wheel, arrow keys, `Page Up`/`Page
Down`, `Home`/`End` and the scrollbar scroll. `Ctrl+F` finds and `Enter`/`Next`
cycles through every match (the current line is outlined), `Ctrl+L` focuses
the address bar, `Ctrl+T` opens a tab, `Ctrl+W` closes it, `Ctrl+R` or `F5`
(when the Browser has focus) reloads and `Ctrl+D` bookmarks. The star and the
bookmarks strip open saved pages; downloads are written under
`/home/user/Downloads` and the `DL` toolbar button lists them. There is no
cancel button: the polled network stack completes a fetch before the UI runs
again, so a stop button would be cosmetic.
`about:start` is the built-in start page.

HTML is parsed into a real DOM (`kernel/dom.c`). CSS (`kernel/css.c`) supports
type, class, id and attribute selectors, descendant and child combinators,
specificity/importance ordering, inheritance, the common length units, and
wide/narrow media queries; the user-agent stylesheet is parsed by the same
engine. Layout (`kernel/layout.c`) implements block and inline flow with word
wrapping, inline-block, flex rows/columns, a basic grid, tables, form controls,
images, margins/padding/borders, `position` offsets, list markers, painting,
hit-testing and find. PNG, GIF, BMP and baseline JPEG images decode through
`kernel/image.c`; gzip/deflate content codings are inflated by the same module.
`https://` uses the kernel TLS 1.3 client (TLS 1.2 fallback), verifies the
chain and hostname against 120 bundled roots, and fails closed. Up to five
redirects are followed; same-origin stylesheets and images are fetched.

Deliberately not implemented, and reported rather than faked: JavaScript
(scripts are ignored), HTTP/2, POST forms, proxies, web fonts, video/audio,
OCSP/CRL revocation, and DOM APIs. A page is limited to a fixed document arena,
so very large pages are truncated; the UI blocks while a page is fetched
because the network stack is polled. HTTPS itself could not be exercised from
this kernel in the test VM (no network adapter); the TLS/X.509 code has host
harness coverage against live sites and in-kernel known-answer tests, but no
end-to-end in-OS HTTPS check is claimed.

## System and Sections

System reports the CPU, the display mode and source, heap use and peak, frames
and pixels drawn, the ATA model and capacity, snapshot size and generation,
auto-save state, package count, uptime and frame-arena use. `Restart` and
`Power off` at the bottom do what the shell's `reboot` and `poweroff` do, so
the machine can be stopped without a terminal. While it is open it refreshes
twice a second, and only its own rectangle is repainted.

Sections lists every restartable section with a state dot, its restart count and
the last restart duration. Clicking a row restarts that section; `Rolling
restart` walks the whole table. Rows are only clickable for restartable
sections; `core` explains that it has no restart path.

## Settings

`SET`, the launcher tile or `F9` opens Settings. Changes apply immediately and
are written to `/home/user/.config/desktop.conf` in the ramfs. They survive a
desktop or section restart, and a reboot once the ramfs snapshot lives on an
attached disk; with no disk, System reports `/home` as volatile and the next
boot starts from the defaults again.

* **Touchscreen** — `On`/`Off` for the COM2 digitizer. Off mutes touch reports
  at the input layer (they are drained, not queued) while the mouse and
  keyboard keep working; on resumes from the next clean report. This is a
  manual preference, independent of whether a panel is detected; the window
  shows the touch report count and the last pointer source so an absent panel
  is visible.
* **On-screen keyboard** — same switch as `F1`, `KBD` and `desktop kbd`.
* **Snap to screen edges** — enables or disables the tile preview above.
* **Window layout / Reset** — returns the currently open windows to their
  opening positions and sizes.

The same switches are scriptable: `desktop touch on|off|toggle`,
`desktop snap on|off|toggle`, `desktop kbd`, `desktop settings`. A missing or
unreadable settings file leaves the defaults (touch on, snapping on, keyboard
hidden).

## Keyboard

| Key | Action |
|---|---|
| `F1` | toggle the on-screen keyboard |
| `F2` | open/focus Terminal |
| `F3` | open/focus Sections |
| `F4` | open/focus System |
| `F5` | open/focus Files |
| `F6` | open/focus Editor (welcome.txt when empty) |
| `F7` | open/focus Network |
| `F8` | open/focus Browser |
| `F9` | open/focus Settings |
| `Esc` | close the on-screen keyboard or the launcher |
| any other key | goes to the focused window: Terminal, Editor, Files, Network or Browser |

The terminal keeps shell history, tab completion and line editing. The editor
and Files consume keys only while focused.

## Mouse

PS/2 mouse on IRQ12; IntelliMouse 4-byte packets when the device reports id 3.
The wheel scrolls the Files list and the Browser page.

* Click a title bar to focus and drag; release to drop. Dragging to within
  10 px of the left or right edge (or 6 px of the top) shows a snap preview.
* Drag any edge or corner to resize; the bottom-right grip is the easiest
  target, and the pointer changes shape over every edge.
* Click the yellow dot to minimise, green to maximise/restore, red to close.
* Click a section row to restart it, or a launcher tile to launch it. The wheel
  pages the launcher and scrolls Files.
* Click an on-screen keyboard key to type it, or a Settings pill to toggle a
  preference.

## Touchscreen protocol

The digitizer is expected on COM2 (`0x2F8`, 115200 8N1) and speaks one
line-oriented command per report:

```
T <x> <y> <state> [pressure]\n
R\n
```

* `x`, `y` — absolute position scaled `0..32767` across the screen; the kernel
  maps them to `0..width-1` / `0..height-1`. Sending a report also moves the
  pointer, so the desktop pointer follows a finger.
* `state` — `1` touch down, `0` touch up, `2` move while down.
* `pressure` — optional `0..255`; parsed and then discarded, not used for
  gestures.
* `R` — reset the digitizer state (for example after a lost touch-up).

Gestures are synthesised in `input.c`:

* **Tap** — down and up with less than 8 px of movement: a left click.
* **Drag** — movement beyond 8 px while down: the pointer moves with the
  finger.
* **Long press** — held still for more than 700 ms: one right-button click.
  No desktop widget consumes it yet (there is no context menu).

The parser runs from the timer, so long presses fire even when no further
reports arrive. Touch can be muted in Settings (or with `desktop touch off`);
while muted the UART is still drained so a re-enable starts on a clean line,
and a gesture that was in flight is reset instead of leaving a button held.

Example, tapping the on-screen `q` key at (354, 649) on a 1024x768 screen:

```
T 11338 27726 1
T 11338 27726 0
```

### On-screen keyboard

`F1` or the `Kbd` button shows a QWERTY panel at the bottom centre of the
screen: 396x156 px at 1024x768, keys 32x26 with a 3 px gap, and a bottom row
of `Shift`, `space`, `Del` and `Enter`. `Shift` applies to the next character
only. Keys are routed through the same input queue as the PS/2 keyboard, so
they work in every context the physical keyboard does.

## Persistent storage

The kernel drives the primary-master ATA disk with polled PIO. IDENTIFY chooses
LBA48 when the device advertises it, with LBA28 as the fallback; the address
field is 32-bit, so disks up to 2 TiB are addressable. The store is a two-slot,
whole-tree snapshot of the ramfs:

* sector 0/1 hold a `SPIRALFS` superblock with a magic, version, generation,
  record count, payload size, header CRC and payload CRC;
* sectors 16 onwards hold two independent record streams (`RECR` type, path,
  size, data), each ending with `END!`;
* a sync writes the inactive slot, flushes the disk, reads it back and checks
  the payload CRC before publishing the new header, then bumps the generation;
* on boot both slots are validated and the newest valid one is built in a
  detached tree and swapped in only after every record is applied. A torn,
  corrupt or unreadable snapshot therefore leaves the initrd tree intact and
  falls back to the previous valid slot instead of mounting half a tree. A
  failed apply also blocks further store writes until reboot, so a partial
  live tree can never be published over a good slot;
* the snapshot is authoritative: files absent from it are not restored, so
  `rm` and `app remove` stay deleted across reboots; storage restarts also
  prune initrd nodes that are absent from the snapshot;
* files larger than 4 MiB (or paths beyond the snapshot path limit) make the
  commit fail loudly rather than publishing a snapshot that silently omits
  them; the store caps its addressable capacity at 4 GiB even on a larger disk.

The desktop commits automatically 2.5 seconds after the last filesystem change
(`fs_changes()`); the editor's `Ctrl+S` and `app install` commit immediately.
`sync` in the shell performs the same commit. A 16 MiB or 32 MiB disk is ample:
the stock tree plus seven packages is about 52 KiB. The snapshot replaces the
initrd tree, so it also wins over files baked into a newer kernel image; remove the disk image to start from the new initrd defaults. A later
`softboot storage` applies in place to preserve open node identities. Desktop autosave
runs from the desktop loop; a text-console-only session should run `sync`
before shutting down.

### Attaching a disk

```sh
make disk                 # spiral-disk.img, 32 MiB, created once
make gui-disk             # graphical desktop with that disk attached
make run-disk             # serial-only machine with that disk attached
make test-storage         # reboot test: deep path persists, removal stays
make test-restore         # failed apply leaves the initrd tree intact
```

The disk lives at the repository root, not under `build/`, so `make clean`
cannot delete user data. It is ignored by Git.

or pass it to QEMU directly:

```sh
qemu-system-x86_64 -kernel build/spiral.elf \
  -drive file=spiral-disk.img,format=raw,if=ide -m 256M
```

There is no partitioning, no multiple disks and no journal. The store is a
snapshot, not a log: a power loss can discard up to the last 2.5 seconds of
writes (or more in a text-console session), and a snapshot rewrites every
record each time. Restarting the
`storage` section re-reads the last snapshot, so unsaved RAM changes are
discarded, just as `softboot fs` re-imports the initrd. With no disk the
desktop still works, the taskbar says `NO DISK`, Files says `RAM only`, and
everything is volatile.

## Efficiency

* **No back buffer.** The compositor writes directly into the linear
  framebuffer.
* **Only on change.** Every operation marks dirty rectangles and
  `desktop_present` returns immediately when the list is empty. 1000 idle
  presents produce **0 frames**, measured with `desktop perf`.
* **Clipped repaint.** A partial repaint draws every window but clips it to the
  dirty rectangle, and windows that do not intersect the rectangle are skipped
  entirely. Each window is also clipped to its own frame, so resizing cannot
  leak content outside it. A resize repaints the union of the old and new
  window rectangles rather than the full screen. The terminal updates one text
  row at a time and the pointer saves and restores the rectangle under it.
* **Measured on this build (QEMU 8.2.2 TCG, 1024x768x32):** with the
  terminal, Files, System, Sections and Editor open, a full repaint is
  **23.1 ms (7.59 M pixels)**; a 180x60 dirty
  rectangle in that layout costs **1.18 ms (162 k pixels)**; 1000 idle presents
  cost 0 frames. With the stock three-window layout a full repaint is about
  13.4 ms and the same partial rectangle about 0.6 ms.
* **Measured memory:** the whole kernel, shell, desktop, terminal grid and
  editor buffer use **85 KiB of kernel heap** with every window open (88 KiB
  peak), and 2 of 2048 frames. The allocators are fixed: a 4 MiB heap and an
  8 MiB frame arena, so the kernel cannot grow without bound. The framebuffer
  is about 3 MiB. This is the number behind the "under 1.5 GB" target: the
  machine's footprint is around 16 MiB, not 1.5 GiB.
* **Bounded state.** The terminal grid, dirty list, window table, Files list
  and editor buffer are fixed arrays; drawing allocates nothing.
* **Coalesced output.** During a command, output presents at most one frame per
  16 ms instead of one per write, so a 48-line `help` is a few frames.

## Soft reboot

The kernel is a set of sections. Each one owns state and a `start()` function
that rebuilds it; the boot runs exactly the same functions, so a restart
exercises the boot path rather than a separate code path.

| Section | What a restart does | What survives |
|---|---|---|
| `console` | reinitialises VGA text + COM1 and repaints | other sections, processes |
| `fs` | re-imports the boot initrd over the live ramfs, reverting runtime edits | open files and cwd (nodes keep identity) |
| `storage` | re-reads the ATA snapshot over the ramfs and rescans `/apps`; unsaved changes are discarded | the rest of the system |
| `input` | re-runs 8042/PS-2 setup; queued keys survive, an in-flight gesture is dropped | the rest of the system |
| `graphics` | keeps the mode, forces a full repaint, re-centres the pointer | windows and content |
| `shell` | resets cwd, variables, aliases and history | the desktop and processes |
| `desktop` | recreates windows and the taskbar | the shell session |
| `personas` | drops process state and user mappings | the kernel and shell |
| `core` | **not restartable** (paging, heap, PIC/PIT) | — |

Commands:

```
softboot list          # every section with state, restart count, last time
softboot input         # restart one section
softboot rolling       # restart all eight, one at a time, keeping the UI alive
softboot selftest      # restart each one and verify the system after it
```

Measured restart durations on QEMU 8.2.2 (TSC-derived, from
`softboot: <id> restarted in N us`):

| Section | Duration (one sample set) |
|---|---|
| `desktop` | 2 µs |
| `personas` | 22 µs |
| `shell` | 30 µs |
| `fs` | 0.18 ms |
| `input` | 0.31 ms |
| `console` | 0.50 ms (includes flushing the progress line to COM1) |
| `graphics` | 9.2 ms (full-screen repaint) |
| `storage` | 14.3 ms (ATA read, CRC check, apply, app rescan) |

The measurement is a TSC delta scaled by a one-time calibration against the
PIT, not an assumed cycle rate. The spread within a section is real: serial
output, disk and cache state move it.

## Running it

```sh
make gui                                  # window with QEMU's default display
make gui GUIARGS="-display vnc=127.0.0.1:5"   # or a specific backend
make gui TOUCH=/tmp/spiral-touch.sock    # plus a COM2 digitizer socket
make gui-disk                             # same, with spiral-disk.img
make run                                  # headless: serial console on stdio
```

With `make run` the desktop still owns the screen, but the window terminal
mirrors its prompt, echoed keystrokes and command output to COM1, so the
serial session stays a usable shell. A machine without a linear framebuffer
boots straight into the text console.

## What was verified, and how

On QEMU 8.2.2, with the framebuffer captured through the monitor
(`screendump`) and serial commands driving the shell:

1. The desktop renders at 1024x768x32 with the taskbar, three windows, the
   pointer, the disk indicator and the clock.
2.    `make test` reports `SELFTEST: PASS 97/97`, including the framebuffer
   write/read, taskbar hit test, Files listing, editor load, launcher entry
   count, launcher tile click, on-screen keyboard, window-manager geometry
   (edges, minimum size, screen clamp, title buttons, snap tiles, settings
   parser) and a synthetic Settings > Touchscreen click that flips the input
   layer and restores it (`settings touch toggle ok`).
   `make test-storage` boots a fresh disk twice and checks `/a/.../i/file.txt` and
   an `app remove` across the reboot. `make test-restore` writes a snapshot that
   passes CRC/shape validation but cannot be applied (a file followed by a child
   under it) and verifies the failed apply leaves `/tmp` untouched.
3. With a 16 MiB ATA disk, files written under `/home/user` survive a reboot:
   the boot log reports `snapshot gen N`, and `cat` reads the value back after
   restarting QEMU. The editor saved `EDITOR-SAVED-LINE` with `Ctrl+S` and the
   toast said `Saved to disk`.
4. `app install /bin/hello.exe` copied the PE binary to `/apps/hello`, the
   desktop launcher showed it with a `RUN` badge, `app run hello` printed the
   Windows message, and the same package was still listed and runnable after a
   reboot. The ARM64 iOS sample installs with an `INFO` badge and a toast that
   says it cannot be executed.
5. Tapping the terminal's yellow title button minimised it (the window
   disappeared, its taskbar pill dimmed); tapping the pill restored it.
6. Screenshots were reviewed for layout: clock clipping, the Files footer, the
   launcher's platform column and banded wallpaper discs were fixed.
7. With 18 packages the launcher showed `1-16 of 18`; arrow keys scrolled to
   `5-18` and selected the 17th tile. A deleted package stayed deleted after a
   reboot, confirming that the snapshot prunes files absent from it.
8. A two-file tar published as `-fw_cfg name=opt/spiral/apps,file=apps.tar`
   appeared in `/home/user/import`, its PE and ELF files were installed at
   boot, and `app run hostdemo` printed the Windows message.

Network and Browser were checked under QEMU user networking: DHCP at boot,
ping, outbound HTTP (a host server and example.com), the Linux socket test,
the inbound HTTP server through `hostfwd`, and mouse clicks on the Network and
Browser controls. The graphical browser, TLS client and window resizing were
verified by in-kernel self-tests and host harnesses, not against a live network
from inside the kernel. Not verified, and not claimed: real VNC pointer/keyboard
input (the tests used monitor `sendkey`, mouse moves and synthetic taps), real
touchscreen hardware, real ATA hardware, power-loss behaviour, physical USB
controllers (the xHCI model is tested), a
GPU, multi-touch, gestures beyond tap/drag/long-press, sound, restarting
`core`, real Ethernet hardware, IPv6 routing to an external peer, end-to-end
HTTPS from the guest, and simultaneous inbound connections (the server accepts one at a time). The release workflow builds
the ISO and boot-tests it under QEMU from CD-ROM on both BIOS and UEFI/OVMF; the local desktop
tests use QEMU's `-kernel` path.

## Limitations

* Windows resize from every edge and corner but their contents do not reflow:
  below the per-app minimum some long labels are clipped. There is no
  clipboard service and no terminal scrollback beyond the fixed grid.
* Snapping offers halves and the full work area; there are no virtual
  desktops, tiling layouts or per-monitor placement.
* The desktop is cooperative: it runs in the kernel's main loop, so a long
  shell command blocks painting until it returns.
* Touch is single-point; the protocol has no contact id.
* The framebuffer path needs either a Multiboot framebuffer or QEMU stdvga's
  Bochs VBE interface; there is no native GPU driver and no UEFI GOP path.
* Storage is one ATA PIO disk, one snapshot filesystem, no partitions, no
  journal and no TRIM; see the failure model above.
* Networking is IPv4 over one e1000, polled with no receive interrupt, and one
  inbound HTTP request at a time; IPv6 is link-local/global-SLAAC with RS/RA,
  ICMPv6 and UDP6, tested against QEMU's user-network IPv6 router and a
  synthetic external-peer self-test (no real LAN/Internet upstream, IPv6 TCP or
  DHCPv6). There is no DHCP server, TLS, packet filter language or NAT.
  WiFi is an 802.11 frame MAC over the ivshmem test radio (spiral-vm
  `--ivshmem`, or QEMU's `ivshmem-plain`) or the deterministic fallback, not a
  hardware 802.11 driver and not WPA2.
