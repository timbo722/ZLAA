/*
 * render_internal.h - shared between the renderer's files (runtime/render/).
 */
#ifndef RENDER_INTERNAL_H
#define RENDER_INTERNAL_H

#include "render.h"
#include "kernel.h"                          /* (host_thread_init) */
#include <pthread.h>
#include "vk.h"
#include "nvn/nvn.h"

/* A Vulkan image standing in for one of the game's textures (image.c) */
typedef struct HostImage {
    struct HostImage *next;          /* the next image in the same slot of the lookup table */
    uint64_t address;                /* the game address of the texture's memory */
    TexDesc desc;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView target_view;         /* level 0, layer 0: for rendering into */
    VkFormat format;
    VkImageAspectFlags aspects;
    uint32_t width, height, depth, layers, levels;
    int needs_upload;                /* the game's memory has newer pixels than the image */
    int layout_ready;                /* moved to VK_IMAGE_LAYOUT_GENERAL */
    int gpu_written;                 /* drawn into: the image is newer than the game's memory */
    int decode;                      /* the GPU can't use the texture's own format: DECODE_* (image.c), done when copied to the GPU */
    VkFormat view_format;            /* the other format views may have (sRGB <-> UNORM twin), or UNDEFINED */
    uint64_t hash;                   /* a fingerprint of its memory when last copied to the GPU (to see the game's CPU writes, image.c) */
    uint64_t checked;                /* frame of the last hash check */
    uint64_t hot_until;              /* changed recently: check every frame until this frame */
    uint64_t gpu_frame;              /* frame of the last GPU write */
    int hash_valid;                  /* `hash` matches the game's memory as it is now */
    int preloaded;                   /* copied to the GPU before its first use: that use checks the fingerprint */
    struct ImageView *views;         /* views made for sampling it (image.c) */
    VkImageAspectFlags pending_clear;   /* cleared, but not yet: see render_image_clear */
    VkClearValue clear_value;
} HostImage;

VkFormat render_vk_format(uint32_t nvn_format);
/* The format our image gets for a texture of format f: f itself, or one every GPU has when this GPU can't use f */
VkFormat render_host_format(VkFormat f);
/* For an image with `decode` set: w x hgt pixels from the game's format (rows `row` bytes apart) to the image's own */
uint32_t render_decoded_bytes(const HostImage *h);   /* bytes per decoded pixel */
void render_decode(const HostImage *h, const uint8_t *in, size_t row, uint32_t w, uint32_t hgt, uint8_t *out, size_t out_row);
VkImageAspectFlags render_aspects(VkFormat f);
HostImage *render_image(const Texture *t);       /* find or create; NULL for unsupported formats */
HostImage *render_image_find(uint64_t texture);  /* find only */
void render_reupload_all(void);
void render_images_new_frame(void);              /* once per presented frame */
void render_image_gpu_wrote(HostImage *h);       /* the GPU wrote h: it is newer than the game's memory */
int render_tracing(void);                        /* LAA_TRACE_PIPELINES, within LAA_TRACE_FROM/_FRAMES */
void render_debug_dump(HostImage *h, const char *path);   /* save a colour image as a PNG (debugging) */
void render_upload(HostImage *h);                /* game memory -> image, recorded in render_cmd() */
void render_image_init_layout(VkCommandBuffer cmd, HostImage *h);
/* the image for a texture, ready to use: copied to the GPU if the game's memory is newer, cleared if a
 * clear is waiting; render_image_target: the same, but leaves a waiting clear to the drawing pass */
HostImage *render_image_ready(uint64_t texture);
HostImage *render_image_target(uint64_t texture);
void render_image_clear(HostImage *h, const VkClearValue *value, VkImageAspectFlags aspects);
void render_image_flush_clear(HostImage *h);
/* A view of an image for sampling, as a shader texture of `dim`/`array` wants it, applying
 * an NVN texture view (view->set == 0: the whole texture) */
VkImageView render_image_view(HostImage *h, const TextureView *view, int dim, int array);
/* A 1x1 black image view of the given kind, for textures we can't provide */
VkImageView render_dummy_view(int dim, int array);
VkSampler render_sampler(const SamplerDesc *d);

/* ---- sending work to the GPU (submit.c) ---- */
/* The list of GPU commands being recorded; recording starts on first use. */
VkCommandBuffer render_cmd(void);
/* Send what was recorded to the GPU without waiting (submit.c's notes). */
void render_submit(void);
extern pthread_mutex_t render_queue_lock;          /* held around everything that uses vk.queue */
void render_count_work(void);                    /* a draw or dispatch was recorded (submit.c) */
uint32_t render_recorded_work(void);             /* how many since work was last sent to the GPU */
void render_collect_compile_stats(void);          /* shader compiles on other threads, added to render_compile_ms (pipeline.c) */
int64_t render_last_slow_compile(void);           /* when a shader compile last wasn't in the driver's saved shaders (ms, CLOCK_MONOTONIC) */
#define RENDER_CONTEXTS 8                        /* how many batches the CPU may be ahead of the GPU (submit.c) */
int render_context(void);                        /* the batch being recorded (0 .. NCTX-1) */
int render_serial_done(uint64_t serial);
void render_pools_reap(void);                     /* free the game's freed memory pools once the GPU is done with them (buffer.c) */
/* LAA_GPU_TIMING_AT: GPU timestamp after a command, with a label to add its time to */
extern int render_gpu_timing;
extern int render_passes;
void render_timestamp(const char *label);
extern int render_fs_count;                      /* LAA_FS_COUNT: how many pixels each draw of the timed frame shaded */
void render_fs_count_begin(void);
void render_fs_count_end(uint64_t fs, const char *target);
void render_gpu_mark(const char *label);          /* LAA_GPU_WATCH: the GPU's work so far ends here (submit.c) */
void render_gpu_timing_frame(uint64_t frame);
/* A full memory barrier: everything before is done and visible to everything after. */
void render_barrier(VkCommandBuffer cmd);
/* Space in the upload buffer (memory the CPU writes and the GPU copies from), valid until work is
 * next sent. May send work first to make room, so call it before render_cmd(). */
void *render_staging(uint64_t size, uint64_t *offset);
VkBuffer render_staging_buffer(void);
/* Shader constants written by the CPU (e.g. our c0), valid until work is next sent */
const char *render_pool_test(void);              /* (buffer.c, at start-up) can the CPU and this GPU share memory? NULL, or what went wrong */
extern unsigned render_pool_generation;          /* (buffer.c: pools added or removed) */
extern unsigned render_pool_removals;            /* (buffer.c: pools removed) */
void *render_uniforms(uint32_t size, VkBuffer *buffer, VkDeviceSize *offset);

/* ---- the GPU's view of the game's memory (buffer.c) ---- */
/* The Vulkan buffer and offset for a game address inside a memory pool; 0 on success */
int render_guest_buffer(uint64_t address, VkBuffer *buffer, VkDeviceSize *offset);
uint64_t render_guest_device_address(uint64_t address);   /* for shaders' pointers; 0 if none */

/* ---- shaders and pipelines (pipeline.c; a pipeline is Vulkan's compiled shaders plus the drawing settings) ---- */
#include "render/shader/shader.h"
typedef struct HostShader {
    struct HostShader *next;
    uint64_t code;
    int stage;
    uint32_t extra_outputs;          /* vertex shaders: outputs added so they match what the pixel shader reads (bits 0-15), and
                                      * inputs that are whole numbers (bits 16-31, where vk.typed_inputs: draw.c) (shader_translate) */
    VkShaderModule module;           /* 0: translation failed (info.error says why) */
    ShaderInfo info;
    uint64_t constants;              /* the game address and size of its constants (c1) */
    uint32_t constants_size;
    VkPipeline compute;              /* compute shaders: their pipeline (made on first use) */
} HostShader;
int render_vertex_is_uint(uint32_t nvn_format);
HostShader *render_shader(uint64_t code, uint64_t control, int stage, uint32_t extra_outputs);
/* Each shader's constant blocks c0..c15 are bound with their position given at draw time (Vulkan's
 * "dynamic uniform buffers"), so draws that differ only in where their constants are can share one
 * set of bindings (draw.c). The Thor allows 32 per set: 16 for each of two shaders. Other GPUs may allow fewer (8 is all
 * Vulkan promises): vk.dynamic_cbufs is how many of them, from c0 up, really are. */
#define RENDER_DYNAMIC_CBUFS 16
#define RENDER_LAYOUT_TEXTURES 16   /* textures per shader in a set of bindings (the game's shaders use up to 14, one 18;
                                     * the Adreno copies the whole set at each draw: 32 made that copy twice as big) */
void render_capture_print(uint64_t frame);       /* LAA_DEBUG_VS (pipeline.c) */
void render_guard_init(void);                    /* LAA_SHADER_GUARD (pipeline.c) */
void render_guard_check(uint64_t frame);

typedef struct { uint8_t src_color, dst_color, src_alpha, dst_alpha, eq_color, eq_alpha; } BlendKey;

/* Everything a pipeline depends on. Zero it before filling it in: it is compared byte by byte. */
typedef struct {
    VkShaderModule vs, fs;
    uint64_t vs_code, fs_code;       /* (for messages) */
    uint32_t vs_inputs;              /* the vertex inputs the vertex shader reads */
    uint8_t nattribs;
    struct { uint8_t format, stream; uint16_t offset; } attr[16];
    struct { uint32_t stride, divisor; } stream[16];
    uint8_t topology, primitive_restart, cull, front_ccw, rasterizer_discard, depth_bias, alpha_to_coverage;
    uint8_t depth_test, depth_write, depth_func, stencil_test, stencil_func[2];
    uint16_t stencil_ops[2];
    uint8_t blend_enable, logic_op, ncolor, pad;
    uint32_t channel_mask;
    uint32_t vs_extra;               /* the outputs added to this version of the vertex shader (render_shader) */
    BlendKey blend[8];
    VkFormat color_format[8], depth_format;
} PipelineKey;
VkPipeline render_pipeline(const PipelineKey *k);
int render_pass_objects(void);                   /* drawing passes made with VkRenderPass objects, not Vulkan's newer "dynamic rendering" (draw.c) */
VkRenderPass render_compatible_pass(uint32_t ncolor, const VkFormat *color, VkFormat depth);   /* (thread-safe) */
void render_draw_copy(VkCommandBuffer cmd, VkImageView src_view, uint32_t src_w, uint32_t src_h, const VkOffset3D sb[2],
                      VkImageView dst_view, VkFormat dst_format, uint32_t dst_w, uint32_t dst_h, const VkOffset3D db[2],
                      int linear, int flip, int blend);
/* The same for n rectangles of one source onto one target, in one pass (the touch controls' sprites) */
void render_draw_copies(VkCommandBuffer cmd, VkImageView src_view, uint32_t src_w, uint32_t src_h,
                        const VkOffset3D (*sb)[2], VkImageView dst_view, VkFormat dst_format, uint32_t dst_w,
                        uint32_t dst_h, const VkOffset3D (*db)[2], int n, int linear, int flip, int blend);   /* (draw.c: a copy done by drawing, outside a pass;
                                                    blend: src laid over dst by its opacity) */
void render_load_pipeline_keys(const char *path);   /* remembered pipelines (pipeline.c), from vk.c */
void render_save_pipeline_keys(const char *path);
/* wide: for a shader with more than RENDER_LAYOUT_TEXTURES textures (either of the two) */
VkPipelineLayout render_pipeline_layout(int wide);
VkDescriptorSetLayout render_set_layout(int wide);
VkPipelineLayout render_compute_layout(void);    /* compute shaders: their own set of bindings (numbered from SHADER_COMPUTE * 64) */
VkDescriptorSetLayout render_compute_set_layout(void);
VkPipeline render_compute_pipeline(HostShader *cs);
VkCompareOp render_compare_op(uint32_t nvn_func);

/* ---- carrying out the game's drawing commands (draw.c) ---- */
void render_end_rendering_at(const char *file, int line);   /* end the current drawing pass */
#define render_end_rendering() render_end_rendering_at(__FILE__, __LINE__)   /* (the trace says who ended it) */
void render_submission_done(int context);        /* the GPU finished that batch: its resources can be reused */

#endif
