/*
 * astc.h - decoding ASTC textures (a compressed texture format) on the CPU, for GPUs that can't read them.
 */
#ifndef ASTC_H
#define ASTC_H

#include <stddef.h>
#include <stdint.h>

/* One 16-byte block, which holds bw x bh pixels, decoded to 8-bit RGBA at out (rows `stride` bytes apart).
 * srgb: the texture's colours are stored in sRGB; they stay that way here (the GPU converts them when it reads). */
void astc_decode_block(const uint8_t blk[16], int bw, int bh, int srgb, uint8_t *out, int stride);

/* A whole image: rows of blocks `row_stride` bytes apart, decoded to width x height 8-bit RGBA pixels. */
void astc_decode(const uint8_t *blocks, size_t row_stride, uint32_t width, uint32_t height, int bw, int bh, int srgb,
                 uint8_t *rgba, size_t out_stride);

#endif
