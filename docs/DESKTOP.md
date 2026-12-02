# The Spiral desktop, input devices and soft reboot

Spiral boots to one of two surfaces: the text console when no linear
framebuffer is available, or the desktop when there is one. This document
covers the desktop, its three input paths, and the restartable sections behind
the Sections window.

## What is on screen

```
+------------------------------------------------------------------+
| SPIRAL   [Terminal] [System] [Sections] [Kbd]          up 7s 18:02 |
+------------------------------------------------------------------+
| conch - spiral shell                                    [x]       |
|   Spiral OS 0.1.0 desktop ...                                     |
|   conch:/ _                                                       |
|                                                                   |
|                                    +--------------------------+   |
|                                    | system               [x] |   |
|                                    | mode 1024x768x32         |   |
|                                    | ptr  ps2-mouse 512,384   |   |
|                                    | heap 62 used, 4032 free  |   |
|                                    +--------------------------+   |
|                                    | sections             [x] |   |
|                                    | console up      x0       |   |
|                                    | ...                      |   |
|                                    | [ Rolling restart ]      |   |
+------------------------------------------------------------------+
```

* **Panel**: the product name, four buttons (Terminal, System, Sections,
  Kbd), the uptime and the CMOS clock. Every button focuses or toggles its
  target.
* **Terminal**: the conch shell in a window. It is a normal stream window, so
  `>`, `|` and every builtin behave exactly as on the serial console (conch
  has no command substitution); the same bytes are mirrored to COM1.
* **System**: mode, pointer source and position, heap use, uptime, drawn frame
  and pixel counters, and the state of every section.
* **Sections**: one row per restartable section with its restart count, plus
  the Rolling restart button. Clicking a row restarts that section.
* **Pointer**: drawn as an arrow, saved and restored from the framebuffer.

## Keyboard

| Key | Action |
|---|---|
| `F1` | toggle the on-screen keyboard |
| `F2` | focus the terminal |
| `F3` | focus the sections window |
| `F4` | focus the system window |
| `Esc` | close the on-screen keyboard |
| any other key | goes to the terminal, whichever window was clicked last |

The terminal keeps shell history, tab completion and line editing; the desktop
does not consume printable keys.

## Mouse

PS/2 mouse on IRQ12, IntelliMouse 4-byte packets when the device reports id 3,
middle-button wheel data is decoded but currently unused.

* Click a title bar to focus and start a drag; release to drop.
* Click `x` to close a window; the window can be reopened from the panel or
  with `desktop open term|system|sections`.
* Click a section row to restart it.
* Click an on-screen keyboard key to type it.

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
* **Long press** — held still for more than 700 ms: one right-button click,
  sent without disturbing the drag state. No desktop widget consumes it yet
  (there is no context menu).

The parser runs from the timer, so long presses fire even when no further
reports arrive.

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

## Efficiency

* **No back buffer.** The compositor writes directly into the linear
  framebuffer.
* **Only on change.** Every operation marks dirty rectangles and
  `desktop_present` returns immediately when the list is empty. The only
  periodic painting is the clock (1 Hz), the system window (2 Hz) and the
  terminal cursor blink (2 Hz); a moving pointer costs one small
  save/restore.
* **Row-level text updates.** A keystroke or a line of terminal output marks
  that text row (not the 696x710 window). Measured during a rolling restart:
  the console section repainted 483,768 px in its single frame and the desktop
  section 2,933,325 px, so a restart costs at most one full screen rather than
  a repaint per output line.
* **Pointer.** The rectangle under the pointer is saved before the pointer is
  drawn and restored when it moves, instead of repainting the window below it.
* **Bulk output is coalesced:** during a command, output presents at most one
  frame per 16 ms instead of one per write (a 48-line `help` no longer means
  48 frames).
* **Measured on this build:** about 7 frames in 3 seconds while idle (clock and
  status text only), and 62 KiB of kernel heap in use for the entire kernel,
  desktop and terminal buffer included (`desktop status`).
* **Bounded memory.** The terminal keeps a fixed grid, the dirty list is a
  fixed array that falls back to a full repaint when it overflows, and the
  desktop has no allocation in its draw path.
* **Small panel.** The panel is 28 px high; windows are drawn straight into
  the framebuffer with a 1 px border and a 4x5 px shadow.

## Soft reboot

The kernel is a set of sections. Each one owns some state and a `start()`
function that rebuilds it; the boot runs exactly the same functions, so a
restart exercises the boot path rather than a separate code path.

| Section | What a restart does | What survives |
|---|---|---|
| `console` | reinitialises VGA text + COM1 and repaints | other sections, processes |
| `fs` | re-imports the boot initrd over the live ramfs (there is no update package format yet, so runtime edits are reverted) | open files and cwd (nodes keep identity) |
| `input` | re-runs 8042/PS-2 setup; keys already queued survive, an in-flight pointer gesture is dropped | the rest of the system |
| `graphics` | keeps the mode, forces a full repaint, re-centers the pointer | windows and their content |
| `shell` | resets cwd, variables, aliases and history | the desktop and processes |
| `desktop` | recreates windows and the panel | the shell session |
| `personas` | drops process state and user mappings | the kernel and shell |
| `core` | **not restartable** (paging, heap, PIC/PIT) | — |

Commands:

```
softboot list          # every section with state, restart count, last time
softboot input         # restart one section
softboot rolling       # restart all seven, one at a time, keeping the UI alive
softboot selftest      # restart each one and verify the system after it
```

The Sections window is the same engine with a mouse: each row restarts that
section, and `Rolling restart` walks the table. `softboot rolling` pumps input
and the compositor for 50 ms three times between sections, so the machine is
never unresponsive for longer than one section's start.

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

The measurement is a TSC delta scaled by a one-time calibration against the
PIT, not an assumed cycle rate, so the numbers are meaningful on KVM and on
real hardware too. The spread within a section is real: serial output and
cache state move it.

## Running it

```sh
make gui                                  # window with QEMU's default display
make gui GUIARGS="-display vnc=127.0.0.1:5"   # or a specific backend
make gui TOUCH=/tmp/spiral-touch.sock    # plus a COM2 digitizer socket
make run                                  # headless: serial console on stdio
```

With `make run` the desktop still owns the screen, but the window terminal
mirrors its prompt, echoed keystrokes and command output to COM1, so the
serial session stays a usable shell. A machine without a linear framebuffer
boots straight into the text console.

## What was verified, and how

On QEMU 8.2.2 with `-display vnc=127.0.0.1:5`, a VNC client for keyboard and
relative pointer events, a socket on COM2 for touch, and the serial console
for output:

1. The desktop renders at 1024x768x32 with the panel, three windows, the
   pointer and the clock.
2. VNC keyboard input types commands; `desktop status` reports
   `kbd N irqs, mouse M irqs, touch K reports`.
3. VNC pointer movement moves the pointer; clicking the `input` row of the
   Sections window printed `softboot: input restarted in 312 us (1
   restarts)`, the row's counter showed `x1`, and keyboard and mouse kept
   working afterwards.
4. `softboot rolling` printed one line per section with its duration and the
   frames and pixels drawn between restarts, and finished with
   `softboot: all sections back up, no machine reset`.
5. `F1` showed the on-screen keyboard; a COM2 tap on `q` typed `q` into the
   terminal and a tap on `Enter` submitted the line
   (`conch: q: command not found`).
6. `make test` reports `SELFTEST: PASS 34/34`, including the section registry,
   a single restart, a rolling restart, shell survival, and the desktop's
   framebuffer, panel hit-test and on-screen-keyboard checks.

Not verified, and not claimed: real touchscreen hardware, USB input, a real
GPU or mode setting outside Bochs VBE, multi-touch, gestures beyond tap/drag/
long-press, sound, and restarting `core`.

## Limitations

* One window can be dragged but not resized; there is no overlap raise order,
  no clipboard and no scrollback beyond the terminal grid.
* The desktop is cooperative: it runs in the kernel's main loop, so a long
  shell command blocks painting until it returns (the rolling restart pumps
  the UI between sections for exactly this reason).
* Touch is single-point; the protocol has no contact id.
* The framebuffer path needs either a Multiboot framebuffer or QEMU stdvga's
  Bochs VBE interface; there is no native GPU driver and no UEFI GOP path.
