/*
 * render.h - the renderer, as the rest of the runtime sees it.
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
/* Show this NVNtexture (guest address) in the window, the part `crop` (x, y, width, height;
 * width 0: all of it) scaled to fill it. Waits for the display (vsync). */
void render_present(uint64_t texture, const int32_t crop[4]);
/* The window changed size. */
void render_resized(void);
/* Fill Screen: 1 = the game's picture stretched over the whole window (its 3D view drawn that wide: game_lib.h
 * recomp_wide_aspect); 0 = it keeps its shape, with black bars where the window is wider or taller */
void render_set_fill(int fill);
/* Android: the app went to the background (1: the pipeline cache is saved, in case Android ends
 * the app there) or came back (0: with a new window). */
void render_background(int on);
void render_save_cache_now(void);      /* the pipeline cache saved, done when it returns (before the app restarts) */
/* Record the GPU side of one NVN command (nvn/exec.c), and finish a submission. */
void render_command(const Cmd *r);
void render_submitted(void);
/* If the GPU rendered this texture, copy its level 0 (32-bit pixels) to out and return 0. */
int render_read_back(uint64_t texture, uint8_t *out);
/* The same, saved as a PNG (that crop of it, scaled down `scale` times) by a capture thread once
 * the GPU gets there: the game doesn't wait. 0 if it will be (or was dropped: too many waiting). */
int render_capture(uint64_t texture, const char *path, const int32_t crop[4], uint32_t scale);
void render_stats(void);             /* print and reset draw statistics */
extern double render_compile_ms;      /* time creating shaders and pipelines; how many pipelines */
extern unsigned render_compiles;
extern double render_gpu_wait_ms;    /* total time waiting for the GPU's submissions to finish */
/* LAA_HITCH_LOG=1: the main thread's shader/pipeline work in the current frame (pipeline.c); render_hitch_frame
 * (at each present, exec.c) prints a line for a frame that was slow or had any of it, and starts the next */
typedef struct {
    double translate_ms, create_ms, wait_ms;   /* translating shaders, making pipelines itself, waiting for threads */
    unsigned translates, creates, not_ready;   /* (not_ready: draws whose pipeline wasn't made in time: skipped) */
} RenderHitch;
extern RenderHitch render_hitch;
void render_hitch_frame(uint64_t frame, double ms_apart);
/* Replace a 32-bit texture's level 0 with these pixels (rows of width * 4 bytes) */
void render_write_texture(uint64_t texture, const uint8_t *rgba, uint32_t width, uint32_t height);
/* The game made a texture (nvnTextureInitialize, any thread): it is uploaded ahead of its first
 * use, a little at each present (render_preload: up to `ms` milliseconds) */
void render_texture_made(const Texture *t);
void render_preload(double ms);
unsigned render_take_frame_draws(void);   /* draws since the last call (once per present) */
/* The game set up a program (nvnProgramSetShaders): its shaders are translated ahead, on a thread
 * (pipeline.c); render_adopt_shaders (at presents) takes the finished ones */
void render_program_made(const Program *p);
void render_adopt_shaders(void);
extern int render_prof_on;          /* LAA_TRACE_SYNC: time draws' parts into render_prof (draw.c) */
extern double render_prof[4];
/* The CPU wrote texels into a texture's guest memory (region in blocks: x, y, z, w, h, d). */
void render_texels_written(uint64_t texture, uint32_t level, uint32_t layer, const uint32_t region[6]);
/* The GPU works behind the CPU (submit.c): */
void render_flush(void);             /* submit what was recorded and wait until the GPU has done everything */
uint64_t render_fence_serial(void);  /* the GPU submission that finishes the work recorded so far */
void render_submit(void);            /* the work recorded so far, to the GPU (no wait; under the GPU lock) */
int render_wait_serial(uint64_t serial, uint64_t timeout_ns);   /* 0: finished, -1: timeout */
void render_wait_done(uint64_t serial);   /* the same, from any thread, not counted as the game waiting */
uint64_t render_serial_completed(void);   /* the newest submission the GPU has finished */
/* Write guest memory in order with the GPU's work (a GPU write into its pool when it has one) */
void render_guest_write(uint64_t address, const void *data, uint32_t size);
int render_guest_timestamp(uint64_t address);   /* {0, GPU time in NVN ticks} there when the GPU gets there; 0 if recorded */
void render_timestamps_update(void);            /* store the timestamps of finished submissions */
/* The game made a memory pool, or is about to finalize one (buffer.c: its pages may become GPU memory) */
void *render_pool_prepare(uint64_t storage, uint64_t size);                 /* (no GPU lock: the slow parts) */
void render_pool_created(uint64_t storage, uint64_t size, void *prepared);   /* (under it) */
int render_pool_exported(uint64_t storage, uint64_t size);                  /* (under it) */
void *render_pool_copy_out(uint64_t storage, uint64_t size);                /* (no lock) */
void render_pool_destroyed(uint64_t storage, uint64_t size, void *pages);   /* (under it) */
/* The pause menu shows (1): the game's frames are kept as its background, not shown (render_ui.h) */
void render_ui_set(int on);

#endif
