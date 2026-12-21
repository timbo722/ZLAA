/*
 * render.h - the renderer (our drawing code, on Vulkan), as the rest of the app sees it.
 */
#ifndef RENDER_H
#define RENDER_H

#include <stdint.h>
#include "nvn/nvn.h"

/* Set up Vulkan for an SDL window. 0 on success; otherwise the game runs without a screen, and render_error()
 * says why in words for the player (a device whose graphics driver lacks something ZLAA needs). */
int render_init(void *sdl_window);
const char *render_error(void);
/* `show` is called with a message when a graphics error is about to close the app (from any thread) */
void render_on_fatal(void (*show)(const char *message));
int render_active(void);
/* Show this game picture (an NVNtexture, by its game address) in the window: the part `crop` (x, y, width, height;
 * width 0: all of it), scaled to fill it. Waits for the screen's next refresh (vsync). */
void render_present(uint64_t texture, const int32_t crop[4]);
/* The window changed size. */
void render_resized(void);
/* Fill Screen: 1 = the game's picture stretched over the whole window (its 3D view drawn that wide: game_lib.h
 * recomp_wide_aspect); 0 = it keeps its shape, with black bars where the window is wider or taller */
void render_set_fill(int fill);
/* Android: the app went to the background (1: the compiled shaders are saved, in case Android ends
 * the app there) or came back (0: with a new window). */
void render_background(int on);
void render_save_cache_now(void);      /* the compiled shaders saved, done when it returns (before the app restarts) */
/* Record the Vulkan work for one of the game's drawing commands (nvn/exec.c), and send a batch to the GPU. */
void render_command(const Cmd *r);
void render_submitted(void);
/* If the GPU rendered this texture, copy its level 0 (32-bit pixels) to out and return 0. */
int render_read_back(uint64_t texture, uint8_t *out);
/* The same, saved as a PNG (that crop of it, scaled down `scale` times) by a thread of its own once
 * the GPU has drawn it: the game doesn't wait. 0 if it will be (or was dropped: too many waiting). */
int render_capture(uint64_t texture, const char *path, const int32_t crop[4], uint32_t scale);
void render_stats(void);             /* print and reset draw statistics */
extern double render_compile_ms;      /* time spent preparing shaders for the GPU; how many were prepared */
extern unsigned render_compiles;
extern double render_gpu_wait_ms;    /* total time spent waiting for the GPU to finish work */
/* LAA_HITCH_LOG=1: the main thread's shader work in the current frame (pipeline.c); render_hitch_frame (as each
 * picture is shown, exec.c) prints a line for a frame that was slow or had any of it, and starts the next */
typedef struct {
    double translate_ms, create_ms, wait_ms;   /* translating shaders, making pipelines itself, waiting for threads */
    unsigned translates, creates, not_ready;   /* (not_ready: things left out of the picture because their shaders weren't ready in time) */
} RenderHitch;
extern RenderHitch render_hitch;
void render_hitch_frame(uint64_t frame, double ms_apart);
/* Replace a 32-bit texture's level 0 with these pixels (rows of width * 4 bytes) */
void render_write_texture(uint64_t texture, const uint8_t *rgba, uint32_t width, uint32_t height);
/* The game made a texture (nvnTextureInitialize, any thread): it is copied to the GPU ahead of its
 * first use, a little with each frame (render_preload: up to `ms` milliseconds) */
void render_texture_made(const Texture *t);
void render_preload(double ms);
unsigned render_take_frame_draws(void);   /* things drawn since the last call (once per frame) */
/* The game set up a shader program (nvnProgramSetShaders): its shaders are translated ahead, on a thread
 * (pipeline.c); render_adopt_shaders (once a frame) takes the finished ones */
void render_program_made(const Program *p);
void render_adopt_shaders(void);
extern int render_prof_on;          /* LAA_TRACE_SYNC: time draws' parts into render_prof (draw.c) */
extern double render_prof[4];
/* The game's CPU code wrote pixels into a texture's memory (the area in blocks: x, y, z, w, h, d). */
void render_texels_written(uint64_t texture, uint32_t level, uint32_t layer, const uint32_t region[6]);
/* The GPU works behind the CPU: the CPU doesn't wait for it unless it must (submit.c): */
void render_flush(void);             /* send what was recorded and wait until the GPU has done everything */
uint64_t render_fence_serial(void);  /* the number of the batch that finishes the work recorded so far */
void render_submit(void);            /* send the work recorded so far to the GPU (no waiting; the GPU lock must be held) */
int render_wait_serial(uint64_t serial, uint64_t timeout_ns);   /* 0: finished, -1: timeout */
void render_wait_done(uint64_t serial);   /* the same, from any thread, not counted as the game waiting */
uint64_t render_serial_completed(void);   /* the newest batch the GPU has finished */
/* Write game memory in order with the GPU's work (done by the GPU itself when that memory is GPU memory) */
void render_guest_write(uint64_t address, const void *data, uint32_t size);
int render_guest_timestamp(uint64_t address);   /* the GPU writes {0, its time in NVN's units} there when it gets that far; 0 if recorded */
void render_timestamps_update(void);            /* write the times of the batches the GPU has finished */
/* The game made a block of graphics memory (a "memory pool"), or is about to free one (buffer.c: its pages may
 * become GPU memory) */
void *render_pool_prepare(uint64_t storage, uint64_t size);                 /* (no GPU lock: the slow parts) */
void render_pool_created(uint64_t storage, uint64_t size, void *prepared);   /* (under it) */
int render_pool_exported(uint64_t storage, uint64_t size);                  /* (under it) */
void *render_pool_copy_out(uint64_t storage, uint64_t size);                /* (no lock) */
void render_pool_destroyed(uint64_t storage, uint64_t size, void *pages);   /* (under it) */
/* The pause menu shows (1): the game's last picture is kept as its background, new ones aren't shown (render_ui.h) */
void render_ui_set(int on);

#endif
