/*
 * bc.h - decoding BC textures (compressed texture formats) on the CPU, for GPUs that can't read them.
 */
#ifndef BC_H
#define BC_H

#include <stddef.h>
#include <stdint.h>

/* The formats we decode. After each: what a decoded pixel is.
 * (BC6H, which holds brighter-than-white colours, isn't here: the game has no textures in it.) */
typedef enum {
    BC1_RGB,            /* 4 bytes, RGBA: always opaque */
    BC1_RGBA,           /* 4 bytes, RGBA: a pixel is opaque or fully see-through */
    BC2, BC3, BC7,      /* 4 bytes, RGBA */
    BC4_U, BC4_S,       /* 1 byte: one channel, without or with a sign */
    BC5_U, BC5_S,       /* 2 bytes: two channels */
} BcFormat;

int bc_pixel_bytes(BcFormat f);

/* A whole image: rows of 4x4-pixel blocks `row_stride` bytes apart, decoded to width x height pixels in rows
 * `out_stride` bytes apart. sRGB colours stay sRGB (the GPU converts them when it reads). */
void bc_decode(BcFormat f, const uint8_t *blocks, size_t row_stride, uint32_t width, uint32_t height,
               uint8_t *out, size_t out_stride);

#endif
