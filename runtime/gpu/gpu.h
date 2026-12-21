/*
 * gpu.h - the Switch's GPU (an NVIDIA Maxwell "GM20B") at its lowest level, as the nvdrv service sees it.
 *
 * The game draws through NVN (runtime/nvn), which we replace, so this part draws nothing: it only
 * keeps the GPU's addresses and counters right and accepts command lists. Each batch of work counts
 * as finished at once, so the game, which waits for the GPU every frame, keeps running.
 *
 * Addresses: the GPU reads memory through addresses of its own ("GPU addresses"), which the game
 * points at parts of its memory through nvhost-as-gpu. gpu_translate() turns a GPU address into a
 * game address.
 *
 * Syncpoints: 32-bit counters the GPU increases as it finishes work. A fence is a counter and a
 * value: "done when the counter reaches the value". `max` is the value the last work sent will
 * reach; `min` is what the GPU has really reached.
 */
#ifndef GPU_H
#define GPU_H

#include <stdint.h>

#define GPU_MAX_SYNCPOINTS 192

typedef struct { uint32_t id, value; } GpuFence;

/* ---- address space ---- */
/* Reserve a free range of GPU addresses (whole pages) and return its start, or 0. */
uint64_t gpu_va_alloc(uint64_t size, uint64_t page_size);
/* Point GPU addresses [va, va+size) at game memory from guest_addr (replaces what was there). */
void gpu_map(uint64_t va, uint64_t guest_addr, uint64_t size);
void gpu_unmap(uint64_t va, uint64_t size);
/* The game address a GPU address points at, or 0 if it points nowhere. */
uint64_t gpu_translate(uint64_t va);
/* The GPU address layout the game asked for, or defaults. */
void gpu_va_set_layout(uint64_t start, uint64_t split, uint64_t end, uint32_t big_page_size);
void gpu_va_get_layout(uint64_t *start, uint64_t *split, uint64_t *end, uint32_t *big_page_size);

/* ---- syncpoints ---- */
uint32_t gpu_syncpoint_alloc(void);
uint32_t gpu_syncpoint_read(uint32_t id);        /* min: reached so far */
uint32_t gpu_syncpoint_read_max(uint32_t id);    /* max: will reach after queued work */
/* Has the GPU reached the fence's value? (Counters wrap, so compare the difference.) */
int gpu_fence_reached(GpuFence f);

/* ---- command submission ---- */
/* Take `count` entries of the GPU's command queue (each 64 bits: address and size of a command
 * list) on a channel, then increase its counter by `increments`. Returns the fence to wait on. */
GpuFence gpu_submit(uint32_t syncpoint, const uint64_t *entries, uint32_t count, uint32_t increments);

#endif
