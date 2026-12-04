/* Spiral - image decoding for the browser
 *
 * Decoders are self-contained: a PNG needs only zlib inflate, a GIF needs
 * LZW, a baseline JPEG needs its Huffman tables.  Every decoder validates
 * its input and returns false rather than reading past the buffer, and every
 * decoder is bounded by IMAGE_MAX_DIM so a hostile page cannot exhaust the
 * kernel heap with a "decompression bomb".
 *
 * Decoded pixels are 0xAARRGGBB, straight (non-premultiplied) alpha, tightly
 * packed, top row first.
 */
#ifndef SPIRAL_IMAGE_H
#define SPIRAL_IMAGE_H

#include "kernel.h"

#define IMAGE_MAX_DIM    1024
#define IMAGE_MAX_PIXELS (IMAGE_MAX_DIM * IMAGE_MAX_DIM)

typedef struct {
    int       w, h;
    uint32_t *pixels;      /* IMAGE_MAX_DIM^2 maximum */
    bool      owns;        /* free() the pixel block (kmalloc) */
} image_t;

typedef enum {
    IMAGE_OK = 0,
    IMAGE_ERR_FORMAT,      /* not a format we know */
    IMAGE_ERR_CORRUPT,     /* signature ok, data broken */
    IMAGE_ERR_UNSUPPORTED, /* known format, feature not implemented */
    IMAGE_ERR_TOO_BIG,     /* exceeds IMAGE_MAX_DIM */
    IMAGE_ERR_MEMORY,
} image_status;

/* Sniff the format from the bytes and decode.  `pixels` is allocated with
 * kmalloc; call image_free() when done. */
image_status image_decode(const uint8_t *data, size_t len, image_t *out);
void         image_free(image_t *img);

/* General-purpose DEFLATE decompression (also used for HTTP content coding). */
bool image_inflate_zlib(const uint8_t *in, size_t inlen,
                        uint8_t *out, size_t outcap, size_t *outlen);
bool image_inflate_gzip(const uint8_t *in, size_t inlen,
                        uint8_t *out, size_t outcap, size_t *outlen);
const char  *image_status_text(image_status st);

/* Format name for the status line ("png", "jpeg", ...), NULL if unknown. */
const char *image_sniff(const uint8_t *data, size_t len);

/* Bilinear scale into a 32-bit destination with alpha blended over `bg`
 * (0xAARRGGBB).  Clipped to [dx, dx+dw) x [dy, dy+dh). */
void image_blit_scaled(const image_t *img, int dx, int dy, int dw, int dh,
                       uint32_t *dst, int dst_w, int dst_h, int dst_pitch,
                       uint32_t bg);

/* Decoder self-tests: generated fixtures for PNG (all filter types), GIF
 * (LZW + transparency), BMP and JPEG, plus malformed inputs that must be
 * rejected without reading past the buffer. */
int image_selftest(char *detail, size_t cap);

#endif /* SPIRAL_IMAGE_H */
