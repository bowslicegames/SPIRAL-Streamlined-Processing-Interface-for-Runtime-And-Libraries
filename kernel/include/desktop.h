/* Spiral - desktop environment (window manager, taskbar, terminal, touch OSK) */
#ifndef SPIRAL_DESKTOP_H
#define SPIRAL_DESKTOP_H

#include "kernel.h"
#include "fs.h"

void desktop_restart(void);
void desktop_repaint(void);
void desktop_sections_changed(void);
void desktop_clear(void);
bool desktop_active(void);
void desktop_tick(void);
void desktop_loop(void) __attribute__((noreturn));
uint64_t desktop_frames(void);
uint64_t desktop_pixels(void);
void desktop_stream_write(void *ctx, const char *buf, size_t len);
stream_t *desktop_terminal_stream(void);
void desktop_status(stream_t *out);
int  desktop_command(int argc, char **argv, stream_t *out);
int  desktop_selftest(stream_t *out);
bool desktop_resize_selftest(void);

#endif /* SPIRAL_DESKTOP_H */
