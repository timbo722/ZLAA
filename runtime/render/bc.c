/*
 * bc.c - decoding BC textures (a family of compressed texture formats) on the CPU.
 *
 * Most of the game's textures are BC. The Thor's GPU reads them directly, but some phone GPUs can't: image.c then
 * decodes them here while copying them to the GPU. The picture is the same; it takes more memory and loading time.
 *
 * Every format cuts the image into blocks of 4x4 pixels. A block holds a few end colours and, for each pixel, a small
 * number that says where between two of them the pixel's colour lies:
 *   BC1  8 bytes: two colours, 2 bits per pixel
 *   BC2  16 bytes: 4 bits of alpha per pixel, then a BC1 block
 *   BC3  16 bytes: a BC4 block for alpha, then a BC1 block
 *   BC4  8 bytes: one channel: two end values, 3 bits per pixel
 *   BC5  16 bytes: two BC4 blocks, for two channels (normal maps)
 *   BC7  16 bytes: eight modes; a block can be split into up to three parts with end colours of their own
 *
 * tests/test_bc.py compares all of them with another decoder.
 */
#include "bc.h"
#include <string.h>

int bc_pixel_bytes(BcFormat f) {
    return f == BC4_U || f == BC4_S ? 1 : f == BC5_U || f == BC5_S ? 2 : 4;
}

static uint32_t read32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- BC1's colours. four: always four colours (BC2, BC3), else the order of the two ends can choose three
 * colours + black; that black is see-through when clear_black is set ---- */
static void colour_block(const uint8_t *b, int four, int clear_black, uint8_t out[16][4]) {
    uint32_t e[2] = { b[0] | (uint32_t)b[1] << 8, b[2] | (uint32_t)b[3] << 8 };
    int c[4][4];
    for (int i = 0; i < 2; i++) {                    /* 5, 6 and 5 bits -> 8, the top bits repeated below */
        int r = e[i] >> 11, g = e[i] >> 5 & 63, bl = e[i] & 31;
        c[i][0] = r << 3 | r >> 2;
        c[i][1] = g << 2 | g >> 4;
        c[i][2] = bl << 3 | bl >> 2;
    }
    int three = !four && e[0] <= e[1];
    for (int k = 0; k < 3; k++) {
        c[2][k] = three ? (c[0][k] + c[1][k]) / 2 : (2 * c[0][k] + c[1][k]) / 3;
        c[3][k] = three ? 0 : (c[0][k] + 2 * c[1][k]) / 3;
    }
    c[0][3] = c[1][3] = c[2][3] = 255;
    c[3][3] = three && clear_black ? 0 : 255;
    uint32_t bits = read32(b + 4);
    for (int i = 0; i < 16; i++, bits >>= 2)
        for (int k = 0; k < 4; k++) out[i][k] = (uint8_t)c[bits & 3][k];
}

/* ---- BC4's one channel ---- */
static void channel_block(const uint8_t *b, int is_signed, uint8_t out[16]) {
    int v[8];
    v[0] = is_signed ? (int8_t)b[0] : b[0];
    v[1] = is_signed ? (int8_t)b[1] : b[1];
    int more = v[0] > v[1];                          /* (the order chooses: 6 steps between, or 4 + the two extremes) */
    if (is_signed) for (int i = 0; i < 2; i++) if (v[i] < -127) v[i] = -127;   /* (-128 and -127 both mean -1.0) */
    if (more) {
        for (int i = 1; i < 7; i++) v[i + 1] = ((7 - i) * v[0] + i * v[1]) / 7;
    } else {
        for (int i = 1; i < 5; i++) v[i + 1] = ((5 - i) * v[0] + i * v[1]) / 5;
        v[6] = is_signed ? -127 : 0;
        v[7] = is_signed ? 127 : 255;
    }
    uint64_t bits = read32(b + 2) | (uint64_t)(b[6] | b[7] << 8) << 32;
    for (int i = 0; i < 16; i++, bits >>= 3) out[i] = (uint8_t)v[bits & 7];
}

/* ---- BC7 ---- */

/* How a block is split in two / in three: 2 bits per pixel, its part (pixel 0 in the lowest bits) */
static const uint32_t split2[64] = {
    0x50505050, 0x40404040, 0x54545454, 0x54505040, 0x50404000, 0x55545450, 0x55545040, 0x54504000,
    0x50400000, 0x55555450, 0x55544000, 0x54400000, 0x55555440, 0x55550000, 0x55555500, 0x55000000,
    0x55150100, 0x00004054, 0x15010000, 0x00405054, 0x00004050, 0x15050100, 0x05010000, 0x40505054,
    0x00404050, 0x05010100, 0x14141414, 0x05141450, 0x01155440, 0x00555500, 0x15014054, 0x05414150,
    0x44444444, 0x55005500, 0x11441144, 0x05055050, 0x05500550, 0x11114444, 0x41144114, 0x44111144,
    0x15055054, 0x01055040, 0x05041050, 0x05455150, 0x14414114, 0x50050550, 0x41411414, 0x00141400,
    0x00041504, 0x00105410, 0x10541000, 0x04150400, 0x50410514, 0x41051450, 0x05415014, 0x14054150,
    0x41050514, 0x41505014, 0x40011554, 0x54150140, 0x50505500, 0x00555050, 0x15151010, 0x54540404,
};
static const uint32_t split3[64] = {
    0xAA685050, 0x6A5A5040, 0x5A5A4200, 0x5450A0A8, 0xA5A50000, 0xA0A05050, 0x5555A0A0, 0x5A5A5050,
    0xAA550000, 0xAA555500, 0xAAAA5500, 0x90909090, 0x94949494, 0xA4A4A4A4, 0xA9A59450, 0x2A0A4250,
    0xA5945040, 0x0A425054, 0xA5A5A500, 0x55A0A0A0, 0xA8A85454, 0x6A6A4040, 0xA4A45000, 0x1A1A0500,
    0x0050A4A4, 0xAAA59090, 0x14696914, 0x69691400, 0xA08585A0, 0xAA821414, 0x50A4A450, 0x6A5A0200,
    0xA9A58000, 0x5090A0A8, 0xA8A09050, 0x24242424, 0x00AA5500, 0x24924924, 0x24499224, 0x50A50A50,
    0x500AA550, 0xAAAA4444, 0x66660000, 0xA5A0A5A0, 0x50A050A0, 0x69286928, 0x44AAAA44, 0x66666600,
    0xAA444444, 0x54A854A8, 0x95809580, 0x96969600, 0xA85454A8, 0x80959580, 0xAA141414, 0x96960000,
    0xAAAA1414, 0xA05050A0, 0xA0A5A5A0, 0x96000000, 0x40804080, 0xA9A8A9A8, 0xAAAAAA44, 0x2A4A5254,
};
/* The pixel in each part (after the first, where it is pixel 0) whose number is stored one bit shorter */
static const uint8_t short2[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15,
};
static const uint8_t short3a[64] = {
    3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
    8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3,
};
static const uint8_t short3b[64] = {
    15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
    15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8,
};
static const uint8_t weights[5][16] = {              /* by the bits per pixel: how much of the second end (of 64) */
    { 0 }, { 0 }, { 0, 21, 43, 64 }, { 0, 9, 18, 27, 37, 46, 55, 64 },
    { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 },
};
/* The eight modes: parts, bits that choose the split, bits that choose a swapped channel, bit that swaps the two sets
 * of numbers, bits per colour channel, per alpha, an extra lowest bit per end / per part, bits per pixel (two sets) */
static const struct { uint8_t parts, split, rotation, swap, colour, alpha, end_bit, part_bit, bits, bits2; } modes[8] = {
    { 3, 4, 0, 0, 4, 0, 1, 0, 3, 0 }, { 2, 6, 0, 0, 6, 0, 0, 1, 3, 0 }, { 3, 6, 0, 0, 5, 0, 0, 0, 2, 0 },
    { 2, 6, 0, 0, 7, 0, 1, 0, 2, 0 }, { 1, 0, 2, 1, 5, 6, 0, 0, 2, 3 }, { 1, 0, 2, 0, 7, 8, 0, 0, 2, 2 },
    { 1, 0, 0, 0, 7, 7, 1, 0, 4, 0 }, { 2, 6, 0, 0, 5, 5, 1, 0, 2, 0 },
};

typedef struct { const uint8_t *b; int at; } BitReader;
static int take(BitReader *r, int n) {
    int v = 0;
    for (int i = 0; i < n; i++, r->at++) v |= (r->b[r->at >> 3] >> (r->at & 7) & 1) << i;
    return v;
}

static void bc7_block(const uint8_t *b, uint8_t out[16][4]) {
    int mode = 0;
    while (mode < 8 && !(b[0] >> mode & 1)) mode++;
    if (mode == 8) { memset(out, 0, 64); return; }   /* (no such mode: the format says all zeros) */
    const typeof(modes[0]) *m = &modes[mode];
    BitReader r = { b, mode + 1 };
    int split = take(&r, m->split), rotation = take(&r, m->rotation), swap = take(&r, m->swap);
    int ends = m->parts * 2, e[6][4];
    for (int k = 0; k < 4; k++)
        for (int i = 0; i < ends; i++) e[i][k] = k < 3 ? take(&r, m->colour) : m->alpha ? take(&r, m->alpha) : 255;
    int low[6] = { 0 }, has_low = m->end_bit || m->part_bit;
    if (m->end_bit) for (int i = 0; i < ends; i++) low[i] = take(&r, 1);
    if (m->part_bit) for (int i = 0; i < ends; i += 2) low[i] = low[i + 1] = take(&r, 1);
    for (int i = 0; i < ends; i++)
        for (int k = 0; k < (m->alpha ? 4 : 3); k++) {
            int n = (k < 3 ? m->colour : m->alpha) + has_low, v = has_low ? e[i][k] << 1 | low[i] : e[i][k];
            v <<= 8 - n;
            e[i][k] = v | v >> n;
        }
    uint32_t parts = m->parts == 2 ? split2[split] : m->parts == 3 ? split3[split] : 0;
    int first[16], second[16];
    for (int i = 0; i < 16; i++) {
        int is_short = i == 0 || (m->parts == 2 && i == short2[split]) || (m->parts == 3 && (i == short3a[split] || i == short3b[split]));
        first[i] = take(&r, m->bits - is_short);
    }
    for (int i = 0; m->bits2 && i < 16; i++) second[i] = take(&r, m->bits2 - (i == 0));
    for (int i = 0; i < 16; i++) {
        const int *a = e[2 * (parts >> 2 * i & 3)], *z = a + 4;
        int wc = weights[m->bits][first[i]], wa = m->bits2 ? weights[m->bits2][second[i]] : wc;
        if (swap) { int t = wc; wc = wa; wa = t; }
        for (int k = 0; k < 4; k++) {
            int w = k < 3 ? wc : wa;
            out[i][k] = (uint8_t)((a[k] * (64 - w) + z[k] * w + 32) >> 6);
        }
        if (rotation) { uint8_t t = out[i][3]; out[i][3] = out[i][rotation - 1]; out[i][rotation - 1] = t; }
    }
}

void bc_decode(BcFormat f, const uint8_t *blocks, size_t row_stride, uint32_t width, uint32_t height,
               uint8_t *out, size_t out_stride) {
    size_t block_bytes = f == BC1_RGB || f == BC1_RGBA || f == BC4_U || f == BC4_S ? 8 : 16, px = (size_t)bc_pixel_bytes(f);
    for (uint32_t y = 0; y < height; y += 4)
        for (uint32_t x = 0; x < width; x += 4) {
            const uint8_t *b = blocks + (size_t)(y / 4) * row_stride + (size_t)(x / 4) * block_bytes;
            uint8_t rgba[16][4], one[2][16], pixels[64];
            switch (f) {
            case BC1_RGB: case BC1_RGBA: colour_block(b, 0, f == BC1_RGBA, rgba); break;
            case BC2:
                colour_block(b + 8, 1, 0, rgba);
                for (int i = 0; i < 16; i++) rgba[i][3] = (uint8_t)((b[i / 2] >> (i % 2 * 4) & 15) * 17);
                break;
            case BC3:
                colour_block(b + 8, 1, 0, rgba);
                channel_block(b, 0, one[0]);
                for (int i = 0; i < 16; i++) rgba[i][3] = one[0][i];
                break;
            case BC7: bc7_block(b, rgba); break;
            case BC4_U: case BC4_S: channel_block(b, f == BC4_S, pixels); break;
            case BC5_U: case BC5_S:
                channel_block(b, f == BC5_S, one[0]);
                channel_block(b + 8, f == BC5_S, one[1]);
                for (int i = 0; i < 16; i++) { pixels[2 * i] = one[0][i]; pixels[2 * i + 1] = one[1][i]; }
                break;
            }
            const uint8_t *from = px == 4 ? rgba[0] : pixels;
            uint32_t w = width - x < 4 ? width - x : 4, h = height - y < 4 ? height - y : 4;   /* (the image may end inside) */
            for (uint32_t j = 0; j < h; j++) memcpy(out + (size_t)(y + j) * out_stride + x * px, from + j * 4 * px, w * px);
        }
}
