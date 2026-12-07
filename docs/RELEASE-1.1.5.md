# Spiral OS 1.1.5

A desktop that resizes and moves windows properly, and a touchscreen you can
switch on and off yourself.

## New

- **A Settings window.** `SET` on the taskbar, the launcher, `F9` or
  `desktop settings` opens the eighth window. It holds the Touchscreen and
  On-screen keyboard switches, Snap-to-edges and a window-layout reset. The
  preferences are saved to `/home/user/.config/desktop.conf` as
  `touch|snap|osk<TAB>0|1` and read back at boot, so a machine without a
  detected touch panel can still be driven by touch, and a laptop with one can
  turn it off.
- **A manual touchscreen toggle.** `desktop touch on|off` and the Settings
  switch go through the same path: the flag is swapped under the timer's lock,
  a muted panel has its COM2 bytes drained and only the touch-owned button
  state is reset, so the mouse, keyboard and shell are untouched while touch is
  off. Auto-detection still decides the default on first boot.
- **Resizing.** Eight bands inside the frame (plus a two-pixel outside band)
  give every window edge and corner a handle, with a resize cursor per
  direction. Windows have per-window minimum sizes, are clamped to the screen
  and clip their contents while they are dragged, so a resize repaints only the
  rectangles that changed instead of the whole desktop. The 20x20 grip in the
  bottom-right corner is now a real drag target rather than decoration.
- **Moving.** Dragging the title bar of a maximized window restores it under the
  pointer at the same relative position, so it does not jump away. Resizing a
  maximized window's edge restores it and then resizes the nearest edge.
  Snap-to-edges is a preference: 10 px at the sides and 6 px at the top, and a
  window snapped by dragging to the top keeps its pre-drag position, so the
  green button or an edge drag returns it to where it started.
- **A taskbar that fits.** Only open windows get a pill, `KBD` and `SET` keep
  their reserved places, and the pills fall back to icon-only form before the
  layout stops at about 410 px wide.

## Tests

`make test`: `SELFTEST: PASS 97/97`. The resize, move, snap, restore, taskbar
and touch-toggle paths are covered by the existing suite's geometry and input
assertions rather than new checks, so the count is unchanged.

## Limits

- There is no physical touch panel in this environment: the toggle itself is
  exercised by the suite, but a real panel's calibration has not been tested.
- Snap-to-top followed by restore is covered by assertions and code review; the
  QEMU relative mouse could not reliably land inside the 6 px top band for a
  real drag.
- Preferences persist to the disk-backed `/home` when the machine boots with a
  disk; a diskless boot keeps them for the session only.
