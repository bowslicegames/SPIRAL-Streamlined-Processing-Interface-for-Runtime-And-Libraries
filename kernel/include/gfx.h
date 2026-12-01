/* Spiral - linear framebuffer graphics (Bochs VBE / Multiboot) */
#ifndef SPIRAL_GFX_H
#define SPIRAL_GFX_H

#include "kernel.h"

#define GFX_MAX_WIDTH   1280
#define GFX_MAX_HEIGHT  1024
#define GFX_MAX_BYTES   (8u * 1024u * 1024u)
#define GFX_USER_WINDOW 0x60000000ULL   /* where the LFB is mapped for ring 3 */

/* 2 MiB-page window used to reach a framebuffer that lives above 1 GiB. */
#define GFX_KERNEL_WINDOW 0xFFFF800000000000ULL

typedef struct {
    bool      ready;
    const char *source;         /* "bochs-vbe", "multiboot" or "none" */
    uint32_t  width, height;    /* pixels */
    uint32_t  pitch;            /* pixels per scanline */
    uint32_t  bpp;              /* bits per pixel (32 or 24) */
    uint32_t  bytes;            /* mapped bytes */
    uint64_t  fb_phys;
    volatile uint8_t *fb;       /* kernel window (NULL when not ready) */
    uint64_t  frames;           /* flushes since boot */
    uint64_t  pixels;           /* pixels written since boot */
} gfx_info_t;

/* Colour helpers: 0x00RRGGBB */
#define GFX_RGB(r, g, b) ((uint32_t)(((r) << 16) | ((g) << 8) | (b)))

bool  gfx_init(uint32_t multiboot_info);
bool  gfx_probe(void);              /* re-detect a mode, keeping the old one on failure */
bool  gfx_ready(void);
const gfx_info_t *gfx_info(void);
void  gfx_flush(void);              /* count a presented frame */

void  gfx_clear(uint32_t color);
void  gfx_put(int x, int y, uint32_t color);
void  gfx_fill(int x, int y, int w, int h, uint32_t color);
void  gfx_hline(int x, int y, int w, uint32_t color);
void  gfx_vline(int x, int y, int h, uint32_t color);
void  gfx_rect(int x, int y, int w, int h, uint32_t color);
void  gfx_frame(int x, int y, int w, int h, uint32_t color);
void  gfx_round_frame(int x, int y, int w, int h, uint32_t color);

int   gfx_text(int x, int y, const char *s, uint32_t color, int scale);
int   gfx_text_1x(int x, int y, const char *s, uint32_t color);
int   gfx_text_width(const char *s, int scale);
void  gfx_set_clip(int x0, int y0, int x1, int y1);
void  gfx_clear_clip(void);

void  gfx_save_rect(void *dst, int x, int y, int w, int h);
void  gfx_restore_rect(const void *src, int x, int y, int w, int h);

extern const uint8_t spiral_font8x8[96][8];

#endif /* SPIRAL_GFX_H */
