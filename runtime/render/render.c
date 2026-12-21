/*
 * render.c - presenting frames.
 *
 * Presenting runs on its own thread. The game thread (render_present) records, after the
 * frame's rendering, a scaled copy of the shown texture into one of OUT_SLOTS window-sized
 * images (drawn: scaled, flipped and converted to the window's format; vkCmdBlitImage is slow on
 * the Adreno), adds the FPS box, and hands the slot over. The present thread gets one of the
 * screen's images (from Vulkan's "swapchain"), copies the slot into it (same size and format: a plain copy) and presents. Acquiring waits for the display, and Android's queueBuffer sleeps ~2 ms a
 * frame on the Thor (a system frame-pacing library): neither holds up the game any more. If the
 * game hands over frames faster than the display takes them, the older waiting one is dropped.
 *
 * The shown texture comes from its VkImage when the GPU rendered it; otherwise from the game's
 * memory: converted from the Tegra block-linear layout to rows (layout.c) and uploaded first.
 */
#include "render_internal.h"
#include "render_ui.h"
#include "png.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int active;
static volatile int resized;
static volatile int window_new;      /* Android gave us a new window (back from the background) */
static int surface_lost;             /* the window is gone: frames are dropped until a new one comes */

pthread_mutex_t render_queue_lock = PTHREAD_MUTEX_INITIALIZER;   /* vk.queue is used by two threads */

static struct {                      /* textures the GPU didn't render: uploaded from the game's memory */
    VkBuffer staging;                /* CPU-visible copy of the texture */
    VkDeviceMemory staging_mem;
    void *staging_ptr;
    VkDeviceSize staging_size;
    VkImage image;                   /* the texture, as a Vulkan image */
    VkDeviceMemory image_mem;
    uint32_t width, height;
} frame;

#define OUT_SLOTS 4                  /* one being written, one waiting, one being presented; one the menu draws or keeps */
static struct {
    VkImage image[OUT_SLOTS];        /* window-sized, in the window's format, layout GENERAL */
    VkDeviceMemory memory[OUT_SLOTS];
    VkImageView view[OUT_SLOTS];     /* (drawn into) */
    VkImageView ui_view[OUT_SLOTS];  /* the same as UNORM (the menu's colors are sRGB values already) */
    uint32_t width, height;
    VkCommandPool pool;              /* the present thread's own (pools are single-threaded) */
    VkCommandBuffer cmd[OUT_SLOTS];  /* the present thread's copy of each slot into the window */
    VkFence copied[OUT_SLOTS];       /* ... is finished */
    VkSemaphore acquired[OUT_SLOTS]; /* the swapchain image for that copy is ready */
    VkSemaphore rendered[8];         /* per swapchain image: our copy into it is done (an image
                                        can't be acquired again until its present used this) */
    int pending, busy;               /* slot waiting to be presented, slot being presented (-1: none) */
    int last;                        /* the slot handed over last (-1: none yet) */
    int ui_slot;                     /* the slot the menu is drawing (-1: none) */
    int game_slot;                   /* the slot the game thread is writing (-1: none) */
    int ui_on;                       /* the pause menu shows: the game's frames aren't shown */
    pthread_mutex_t lock;
    pthread_cond_t cond;
} out = { .pending = -1, .busy = -1, .last = -1, .ui_slot = -1, .game_slot = -1, .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

int render_active(void) { return active; }
void render_resized(void) { resized = 1; }

static int fill_screen;                              /* the game's picture stretched over the window (Fill Screen) */
void render_set_fill(int fill) { fill_screen = fill; }
void render_background(int on) {
    if (on) vk_save_pipeline_cache_full(0);
    else window_new = 1;
}

void render_save_cache_now(void) { vk_save_pipeline_cache_full(1); }

static void *present_thread(void *arg);

int render_init(void *sdl_window) {
    if (vk_init(sdl_window) != 0) return -1;
    render_guard_init();
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk.queue_family };
    VK_CHECK(vkCreateCommandPool(vk.device, &pci, NULL, &out.pool));
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = out.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = OUT_SLOTS };
    VK_CHECK(vkAllocateCommandBuffers(vk.device, &ai, out.cmd));
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (int i = 0; i < OUT_SLOTS; i++) {
        VK_CHECK(vkCreateFence(vk.device, &fi, NULL, &out.copied[i]));
        VK_CHECK(vkCreateSemaphore(vk.device, &si, NULL, &out.acquired[i]));
    }
    for (int i = 0; i < 8; i++) VK_CHECK(vkCreateSemaphore(vk.device, &si, NULL, &out.rendered[i]));
    pthread_t t;
    pthread_create(&t, NULL, present_thread, NULL);
    pthread_detach(t);
    active = 1;
    return 0;
}

/* (Re)create the staging buffer and image for a width x height RGBA8 texture */
static void make_frame_image(uint32_t width, uint32_t height) {
    if (frame.width == width && frame.height == height) return;
    render_flush();                                  /* (nothing may still read the old ones) */
    if (frame.staging) {
        vkDestroyBuffer(vk.device, frame.staging, NULL);
        vkFreeMemory(vk.device, frame.staging_mem, NULL);
        vkDestroyImage(vk.device, frame.image, NULL);
        vkFreeMemory(vk.device, frame.image_mem, NULL);
    }
    frame.width = width;
    frame.height = height;
    frame.staging_size = (VkDeviceSize)width * height * 4;

    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = frame.staging_size,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &frame.staging));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, frame.staging, &req);
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &frame.staging_mem));
    VK_CHECK(vkBindBufferMemory(vk.device, frame.staging, frame.staging_mem, 0));
    VK_CHECK(vkMapMemory(vk.device, frame.staging_mem, 0, VK_WHOLE_SIZE, 0, &frame.staging_ptr));

    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_SRGB, .extent = { width, height, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VK_CHECK(vkCreateImage(vk.device, &ii, NULL, &frame.image));
    vkGetImageMemoryRequirements(vk.device, frame.image, &req);
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &frame.image_mem));
    VK_CHECK(vkBindImageMemory(vk.device, frame.image, frame.image_mem, 0));
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = src_access,
        .dstAccessMask = dst_access, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         0, NULL, 0, NULL, 1, &b);
}

/* Copy the guest texture's level 0 into the staging buffer, as rows of RGBA8 */
static int read_guest_texture(const Texture *t) {
    TexShape s;
    tex_shape(&t->d, &s);
    if (s.fmt->bytes != 4 || s.fmt->bw != 1) return -1;          /* only 32-bit color formats for now */
    make_frame_image(s.width, s.height);
    LevelShape l = tex_level(&s, 0);
    uint32_t region[6] = { 0, 0, 0, l.wb, l.hb, 1 };
    if (t->d.flags & TEXTURE_FLAG_LINEAR) {
        for (uint32_t y = 0; y < s.height; y++)
            memcpy((uint8_t *)frame.staging_ptr + (size_t)y * s.width * 4, gptr(t->address + y * t->d.stride), s.width * 4);
    } else {
        tex_copy_level(gptr(t->address), frame.staging_ptr, &s, &l, region, (uint64_t)s.width * 4, 0, 1);
    }
    return 0;
}

int render_read_back(uint64_t texture, uint8_t *out) {
    HostImage *h = active ? render_image_find(texture) : NULL;
    if (!h || !h->gpu_written || !(h->aspects & VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    render_image_flush_clear(h);
    uint64_t size = (uint64_t)h->width * h->height * 4, offset;
    uint8_t *staging = render_staging(size, &offset);
    VkCommandBuffer cmd = render_cmd();
    VkBufferImageCopy copy = { .bufferOffset = offset, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                               .imageExtent = { h->width, h->height, 1 } };
    vkCmdCopyImageToBuffer(cmd, h->image, VK_IMAGE_LAYOUT_GENERAL, render_staging_buffer(), 1, &copy);
    render_flush();
    memcpy(out, staging, size);
    return 0;
}

/* ---- screenshots without stopping the game: the GPU copies the texture into one of
 * CAPTURE_SLOTS CPU-visible buffers in order with the frame's work, and capture threads wait
 * for it and write the PNG (scaled down by `scale`). A frame with no free buffer isn't saved.
 * Waiting for the copy right away (render_read_back) held each frame up ~100 ms on the Thor, and
 * a fade-in seen that way isn't the one the game shows. */
#define CAPTURE_SLOTS 12
static struct {
    VkBuffer buffer[CAPTURE_SLOTS];
    VkDeviceMemory memory[CAPTURE_SLOTS];
    void *ptr[CAPTURE_SLOTS];
    VkDeviceSize size;
    int busy[CAPTURE_SLOTS];
    struct { int slot; uint64_t serial; uint32_t width, height, scale; int32_t crop[4]; char path[512]; } job[CAPTURE_SLOTS];
    unsigned head, tail, dropped;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} cap = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static void *capture_thread(void *arg) {
    host_thread_init();                          /* (off the game's main core) */
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&cap.lock);
        while (cap.head == cap.tail) pthread_cond_wait(&cap.cond, &cap.lock);
        __typeof__(cap.job[0]) j = cap.job[cap.tail++ % CAPTURE_SLOTS];
        pthread_mutex_unlock(&cap.lock);
        render_wait_done(j.serial);
        const uint8_t *px = cap.ptr[j.slot];
        uint32_t x = 0, y = 0, w = j.width, h = j.height;
        if (j.crop[2] > 0 && j.crop[3] > 0 && (uint32_t)(j.crop[0] + j.crop[2]) <= j.width && (uint32_t)(j.crop[1] + j.crop[3]) <= j.height) {
            x = (uint32_t)j.crop[0]; y = (uint32_t)j.crop[1]; w = (uint32_t)j.crop[2]; h = (uint32_t)j.crop[3];
        }
        uint32_t ow = w / j.scale, oh = h / j.scale;    /* rows upwards: row 0 is the bottom (NVN, as OpenGL) */
        uint8_t *out = malloc((size_t)ow * oh * 4);
        if (out) {
            for (uint32_t oy = 0; oy < oh; oy++) {
                const uint8_t *row = px + ((size_t)(y + h - 1 - oy * j.scale) * j.width + x) * 4;
                for (uint32_t ox = 0; ox < ow; ox++) {
                    memcpy(out + ((size_t)oy * ow + ox) * 4, row + (size_t)ox * j.scale * 4, 4);
                    out[((size_t)oy * ow + ox) * 4 + 3] = 255;
                }
            }
            if (png_write(j.path, out, ow, oh, (int32_t)ow * 4) == 0) fprintf(stderr, "nvn: wrote %s\n", j.path);
            free(out);
        }
        pthread_mutex_lock(&cap.lock);
        cap.busy[j.slot] = 0;
        pthread_mutex_unlock(&cap.lock);
    }
    return NULL;
}

int render_capture(uint64_t texture, const char *path, const int32_t crop[4], uint32_t scale) {
    HostImage *h = active ? render_image_find(texture) : NULL;
    if (!h || !h->gpu_written || !(h->aspects & VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    VkDeviceSize size = (VkDeviceSize)h->width * h->height * 4;
    if (!cap.size) {                                 /* (first use: buffers for this size, two threads) */
        cap.size = size;
        for (int i = 0; i < CAPTURE_SLOTS; i++) {
            VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
            VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &cap.buffer[i]));
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(vk.device, cap.buffer[i], &req);
            VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
            VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &cap.memory[i]));
            VK_CHECK(vkBindBufferMemory(vk.device, cap.buffer[i], cap.memory[i], 0));
            VK_CHECK(vkMapMemory(vk.device, cap.memory[i], 0, size, 0, &cap.ptr[i]));
        }
        for (int i = 0; i < 2; i++) {
            pthread_t t;
            pthread_create(&t, NULL, capture_thread, NULL);
            pthread_detach(t);
        }
    }
    if (size > cap.size) return -1;
    pthread_mutex_lock(&cap.lock);
    int slot = -1;
    for (int i = 0; i < CAPTURE_SLOTS && slot < 0; i++)
        if (!cap.busy[i]) slot = i;
    if (slot >= 0) cap.busy[slot] = 1;
    pthread_mutex_unlock(&cap.lock);
    if (slot < 0) {
        if (cap.dropped++ % 60 == 0) fprintf(stderr, "render: screenshots can't keep up: %u frames not saved\n", cap.dropped);
        return 0;
    }
    render_image_flush_clear(h);
    render_end_rendering();
    VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { h->width, h->height, 1 } };
    vkCmdCopyImageToBuffer(render_cmd(), h->image, VK_IMAGE_LAYOUT_GENERAL, cap.buffer[slot], 1, &copy);
    render_barrier(render_cmd());
    pthread_mutex_lock(&cap.lock);
    __typeof__(cap.job[0]) *j = &cap.job[cap.head % CAPTURE_SLOTS];
    *j = (__typeof__(cap.job[0])){ .slot = slot, .serial = render_fence_serial(), .width = h->width, .height = h->height,
                                   .scale = scale ? scale : 1 };
    memcpy(j->crop, crop, sizeof j->crop);
    snprintf(j->path, sizeof j->path, "%s", path);
    cap.head++;
    pthread_cond_signal(&cap.cond);
    pthread_mutex_unlock(&cap.lock);
    return 0;
}

/* ---- the overlays, each a rounded dark pill in a corner of the game's picture: LAA_SHOW_FPS=1, the frame rate
 * (frames counted over half a second; always the same colour: the player found a colour change on slow frames distracting)
 * in corner LAA_FPS_CORNER; LAA_SHADER_OSD=1, "Compiling shaders" in the corner beside it for a second after a
 * pipeline compile missed the driver's cache. The CPU draws them into a small texture (one row each; Nunito's
 * letters from osd_font.h, premultiplied colours), uploads a row when it changes, and they are drawn over the
 * frame with blending ---- */
#include "osd_font.h"
#define OSD_TW 256
#define OSD_ROW 64                       /* (a row: OSD_TW x OSD_ROW x 4 = 64 KB, one vkCmdUpdateBuffer) */
enum { OSD_FPS, OSD_SHADERS, OSD_ROWS };
static struct {
    int on, shaders;                     /* LAA_SHOW_FPS, LAA_SHADER_OSD */
    int corner;                          /* LAA_FPS_CORNER: 0 bottom left, 1 bottom right, 2 top left, 3 top right */
    VkBuffer buffer;                     /* the pixels, put there by the command buffer (vkCmdUpdateBuffer):
                                            so the CPU never waits for the GPU to finish with them */
    VkDeviceMemory memory;
    uint32_t pixels[OSD_ROWS][OSD_ROW][OSD_TW];   /* RGBA8 (sRGB), premultiplied */
    VkImage image;
    VkDeviceMemory image_memory;
    VkImageView view;
    int image_ready;                     /* (its layout is GENERAL, with both rows) */
    int dirty[OSD_ROWS], w[OSD_ROWS], h; /* rows to upload; each pill's width, their height */
    int big;                             /* 1080p sizes, else 720p's */
    int shown;                           /* the shader pill is showing */
    double window_start, last, drawn_at;
    int frames, fps;
} osd = { .on = -1 };

static double osd_now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static void osd_init(void) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof osd.pixels,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &osd.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, osd.buffer, &req);
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &osd.memory));
    VK_CHECK(vkBindBufferMemory(vk.device, osd.buffer, osd.memory, 0));
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_SRGB, .extent = { OSD_TW, OSD_ROW * OSD_ROWS, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VK_CHECK(vkCreateImage(vk.device, &ii, NULL, &osd.image));
    vkGetImageMemoryRequirements(vk.device, osd.image, &req);
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &osd.image_memory));
    VK_CHECK(vkBindImageMemory(vk.device, osd.image, osd.image_memory, 0));
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = osd.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_SRGB,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VK_CHECK(vkCreateImageView(vk.device, &vi, NULL, &osd.view));
    osd.window_start = osd.last = osd_now_ms();
    osd.big = -1;
}

/* Painting into a row: premultiplied src over dst */
static void osd_blend(uint32_t *d, const uint8_t c[3], float a) {
    if (a <= 0) return;
    if (a > 1) a = 1;
    uint32_t v = *d, out = 0;
    for (int k = 0; k < 4; k++) {
        float dst = (float)(v >> (8 * k) & 255), src = k < 3 ? c[k] * a : 255 * a;
        out |= (uint32_t)(src + dst * (1 - a) + 0.5f) << (8 * k);
    }
    *d = out;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* A pill w x h at the row's top left: dark, a faint gold edge (anti-aliased by the distance from its middle line) */
static void osd_pill(int row, int w, int h) {
    static const uint8_t bg[3] = { 11, 12, 9 }, edge[3] = { 233, 196, 106 };
    float r = h * 0.5f;
    memset(osd.pixels[row], 0, sizeof osd.pixels[row]);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float cx = x + 0.5f, cy = y + 0.5f, dx = cx < r ? r - cx : cx > w - r ? cx - (w - r) : 0, dy = cy - r;
            float d = sqrtf(dx * dx + dy * dy), inside = clamp01(r - d);
            osd_blend(&osd.pixels[row][y][x], bg, inside * 0.78f);
            osd_blend(&osd.pixels[row][y][x], edge, (inside - clamp01(r - 1.3f - d)) * 0.35f);
        }
}

/* Text along a baseline from x; returns its width (draw = 0: measure only) */
static int osd_text(int row, int x, int baseline, const OsdFont *f, const char *t, const uint8_t c[3], int draw) {
    int pen = x;
    for (; *t; t++) {
        if (*t < 32 || *t > 126) continue;
        const OsdGlyph *g = &f->glyphs[*t - 32];
        for (int gy = 0; draw && gy < g->h; gy++)
            for (int gx = 0; gx < g->w; gx++) {
                int px = pen + g->x0 + gx, py = baseline + g->y0 + gy;
                if (px >= 0 && px < OSD_TW && py >= 0 && py < OSD_ROW)
                    osd_blend(&osd.pixels[row][py][px], c, f->bits[g->offset + gy * g->w + gx] / 255.0f);
            }
        pen += g->advance;
    }
    return pen - x;
}

static void osd_draw_fps(void) {
    static const uint8_t text[3] = { 236, 231, 214 }, gold[3] = { 233, 196, 106 };
    const OsdFont *num = &osd_fonts[osd.big ? 2 : 1], *label = &osd_fonts[osd.big ? 1 : 0];
    int pad = osd.big ? 18 : 12, gap = osd.big ? 6 : 4;
    char n[8];
    snprintf(n, sizeof n, "%d", osd.fps);
    int wn = osd_text(OSD_FPS, 0, 0, num, n, text, 0), wl = osd_text(OSD_FPS, 0, 0, label, "FPS", gold, 0);
    osd.w[OSD_FPS] = pad + wn + gap + wl + pad;
    osd_pill(OSD_FPS, osd.w[OSD_FPS], osd.h);
    int base = (osd.h + num->glyphs['0' - 32].h) / 2;
    osd_text(OSD_FPS, pad, base, num, n, text, 1);
    osd_text(OSD_FPS, pad + wn + gap, base, label, "FPS", gold, 1);
    osd.dirty[OSD_FPS] = 1;
}

static void osd_draw_shaders(double t) {
    static const uint8_t text[3] = { 236, 231, 214 }, gold[3] = { 233, 196, 106 };
    const OsdFont *f = &osd_fonts[osd.big ? 1 : 0];
    int pad = osd.big ? 18 : 12, dot = osd.big ? 5 : 4, gap = osd.big ? 10 : 7;
    int wt = osd_text(OSD_SHADERS, 0, 0, f, "Compiling shaders", text, 0);
    osd.w[OSD_SHADERS] = pad + 2 * dot + gap + wt + pad;
    osd_pill(OSD_SHADERS, osd.w[OSD_SHADERS], osd.h);
    float pulse = 0.45f + 0.55f * (0.5f + 0.5f * sinf((float)(t / 1000.0 * 2 * 3.14159265)));   /* (once a second) */
    float cx = pad + dot, cy = osd.h * 0.5f;
    for (int y = 0; y < osd.h; y++)
        for (int x = pad - 1; x < pad + 2 * dot + 1; x++)
            osd_blend(&osd.pixels[OSD_SHADERS][y][x], gold,
                      clamp01(dot - sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy))) * pulse);
    osd_text(OSD_SHADERS, pad + 2 * dot + gap, (osd.h + f->glyphs['C' - 32].h) / 2, f, "Compiling shaders", text, 1);
    osd.dirty[OSD_SHADERS] = 1;
}

/* Every frame: count it; every half second, the frame rate again; the shader pill while compiles are slow */
static void osd_update(void) {
    double t = osd_now_ms();
    int big = out.height >= 900;
    if (big != osd.big) {
        osd.big = big;
        osd.h = big ? 44 : 30;
        if (osd.on && osd.w[OSD_FPS]) osd_draw_fps();
    }
    if (osd.on) {
        osd.last = t;
        osd.frames++;
        if (t - osd.window_start >= 500) {
            double fps = osd.frames * 1000.0 / (t - osd.window_start);
            int f = fps > 999 ? 999 : (int)(fps + 0.5);
            if (f != osd.fps || !osd.w[OSD_FPS]) { osd.fps = f; osd_draw_fps(); }
            osd.window_start = t;
            osd.frames = 0;
        }
    }
    osd.shown = osd.shaders && t - (double)render_last_slow_compile() < 1000;
    if (osd.shown && t - osd.drawn_at >= 100) { osd.drawn_at = t; osd_draw_shaders(t); }   /* (the dot pulses) */
}

static void osd_draw(VkCommandBuffer cmd, int s) {      /* (over out slot s, after the frame's copy) */
    int any = osd.dirty[OSD_FPS] || osd.dirty[OSD_SHADERS];
    if (any) {
        barrier(cmd, osd.image, osd.image_ready ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);   /* (last frame's draw and copy read them) */
        for (int r = 0; r < OSD_ROWS; r++) {
            if (!osd.dirty[r] && osd.image_ready) continue;
            vkCmdUpdateBuffer(cmd, osd.buffer, sizeof osd.pixels[0] * r, sizeof osd.pixels[0], osd.pixels[r]);
        }
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .imageExtent = { OSD_TW, OSD_ROW * OSD_ROWS, 1 } };
        vkCmdCopyBufferToImage(cmd, osd.buffer, osd.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(cmd, osd.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        osd.image_ready = 1;
        osd.dirty[OSD_FPS] = osd.dirty[OSD_SHADERS] = 0;
    }
    render_barrier(cmd);                                  /* (after the frame's copy into the slot) */
    int margin = osd.big ? 18 : 12;
    for (int r = 0; r < OSD_ROWS; r++) {
        if ((r == OSD_FPS ? !osd.on : !osd.shown) || !osd.w[r]) continue;   /* (the counter: after its first count) */
        int corner = r == OSD_FPS ? osd.corner : osd.corner ^ 1;   /* (shaders: the other side, same edge) */
        int32_t x = corner & 1 ? (int32_t)out.width - osd.w[r] - margin : margin;
        int32_t y = corner & 2 ? margin : (int32_t)out.height - osd.h - margin;
        VkOffset3D sb[2] = { { 0, r * OSD_ROW, 0 }, { osd.w[r], r * OSD_ROW + osd.h, 1 } };
        VkOffset3D db[2] = { { x, y, 0 }, { x + osd.w[r], y + osd.h, 1 } };
        render_draw_copy(cmd, osd.view, OSD_TW, OSD_ROW * OSD_ROWS, sb, out.view[s], vk.swapchain_format, out.width,
                         out.height, db, 0, 0, 1);
    }
}

/* ---- the touch controls (touch.h, which says where they are and what is held): each control's sprite, idle and
 * pressed, is drawn by the CPU into an atlas when the screen's size changes (the same colours as the overlays:
 * dark, a warm light edge, gold when pressed; letters from osd_font.h's large size), and every frame they are
 * drawn over the game's picture in one pass ---- */
#include "touch.h"
#define TA_SIZE 1024
#define TA_ROWS 2048
static struct {
    VkBuffer buffer;                     /* (as the overlays': put there by the command buffer) */
    VkDeviceMemory memory, image_memory;
    VkImage image;
    VkImageView view;
    uint32_t *pixels;                    /* TA_SIZE x TA_ROWS, RGBA8 (sRGB), premultiplied */
    int w, h, used, dirty, ready;        /* the screen it was drawn for; rows in use; to upload; layout GENERAL */
    float k;                             /* sprite pixels per screen pixel (< 1 if they didn't all fit) */
    float scale[TS_COUNT];               /* the sizes the player chose, as drawn */
    float opacity;                       /* (and the opacity) */
    VkOffset3D cell[TS_COUNT][2][2];     /* each sprite's place in the atlas: [sprite][pressed] */
} ta;

static void ta_init(void) {
    ta.pixels = calloc((size_t)TA_SIZE * TA_ROWS, 4);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)TA_SIZE * TA_ROWS * 4,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &ta.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, ta.buffer, &req);
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &ta.memory));
    VK_CHECK(vkBindBufferMemory(vk.device, ta.buffer, ta.memory, 0));
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_SRGB, .extent = { TA_SIZE, TA_ROWS, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VK_CHECK(vkCreateImage(vk.device, &ii, NULL, &ta.image));
    vkGetImageMemoryRequirements(vk.device, ta.image, &req);
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &ta.image_memory));
    VK_CHECK(vkBindImageMemory(vk.device, ta.image, ta.image_memory, 0));
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = ta.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_SRGB,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VK_CHECK(vkCreateImageView(vk.device, &vi, NULL, &ta.view));
}

/* A glyph's coverage at (x, y) of its bitmap, between its pixels */
static float glyph_at(const OsdFont *f, const OsdGlyph *g, float x, float y) {
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - x0, fy = y - y0, v = 0;
    for (int dy = 0; dy < 2; dy++)
        for (int dx = 0; dx < 2; dx++) {
            int gx = x0 + dx, gy = y0 + dy;
            if (gx < 0 || gy < 0 || gx >= g->w || gy >= g->h) continue;
            v += f->bits[g->offset + gy * g->w + gx] / 255.0f * (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
        }
    return v;
}

/* An arrow's coverage: a triangle with its tip `size` from (ax, ay) towards (ux, uy) */
static float arrow_at(float px, float py, float ax, float ay, float ux, float uy, float size) {
    float qx = px - ax, qy = py - ay, along = qx * ux + qy * uy, across = fabsf(qx * -uy + qy * ux);
    return clamp01(size - along + 0.5f) * clamp01(along + 0.6f * size + 0.5f) * clamp01((size - along) * 0.62f - across + 0.5f);
}

/* The label's coverage at a pixel of a w x h sprite (cx, cy its middle; cap: the letters' height in pixels) */
static float label_at(int sprite, float px, float py, float cx, float cy, float w, float h, float cap) {
    static const char *const text[TS_COUNT] = { "A", "B", "X", "Y", "L", "R", "ZL", "ZR",
                                                [TS_RESET] = "Reset", [TS_DONE] = "Done", [TS_GROUP] = "ABXY",
                                                [TS_UNDO] = "Undo", [TS_REDO] = "Redo" };
    if (sprite == TS_SMALLER) sprite = TS_MINUS;     /* (the editor's sizes: drawn as - and +) */
    if (sprite == TS_BIGGER) sprite = TS_PLUS;
    if (sprite == TS_MINUS || sprite == TS_PLUS || sprite == TS_MENU) {   /* (drawn as bars) */
        float half = cap * 0.55f, t = cap * 0.11f, v = 0;
        float dx = fabsf(px - cx), dy = fabsf(py - cy);
        if (sprite == TS_MENU) {
            for (int b = -1; b <= 1; b++) {
                float d = fabsf(py - (cy + b * cap * 0.36f));
                v = fmaxf(v, clamp01(t - d + 0.5f) * clamp01(half - dx + 0.5f));
            }
            return v;
        }
        v = clamp01(t - dy + 0.5f) * clamp01(half - dx + 0.5f);
        if (sprite == TS_PLUS) v = fmaxf(v, clamp01(t - dx + 0.5f) * clamp01(half - dy + 0.5f));
        return v;
    }
    if (sprite == TS_DPAD) {                         /* four arrows, out along the arms */
        float r = w / 2 - 2, d = r * 0.64f, sz = r * 0.15f, v = 0;
        v = fmaxf(v, arrow_at(px, py, cx, cy - d, 0, -1, sz));
        v = fmaxf(v, arrow_at(px, py, cx, cy + d, 0, 1, sz));
        v = fmaxf(v, arrow_at(px, py, cx - d, cy, -1, 0, sz));
        return fmaxf(v, arrow_at(px, py, cx + d, cy, 1, 0, sz));
    }
    if (sprite == TS_ARM_V || sprite == TS_ARM_H) {  /* (half the d-pad: the arrow 0.14 of the d-pad past its middle) */
        float r = (sprite == TS_ARM_V ? h : w) - 4, sz = r * 0.15f;
        return sprite == TS_ARM_V ? arrow_at(px, py, cx, cy - r * 0.14f, 0, -1, sz)
                                  : arrow_at(px, py, cx + r * 0.14f, cy, 1, 0, sz);
    }
    if (!text[sprite]) return 0;
    const OsdFont *f = &osd_fonts[3];
    float scale = (float)-f->glyphs['A' - 32].y0 / cap;   /* (font pixels per sprite pixel) */
    int width = 0;
    for (const char *c = text[sprite]; *c; c++) width += f->glyphs[*c - 32].advance;
    float pen = cx - width / scale / 2, base = cy + cap / 2, v = 0;
    for (const char *c = text[sprite]; *c; c++) {
        const OsdGlyph *g = &f->glyphs[*c - 32];
        float sum = 0;                                /* (3 x 3 samples: smooth at any size) */
        for (int sy = 0; sy < 3; sy++)
            for (int sx = 0; sx < 3; sx++)
                sum += glyph_at(f, g, (px + (sx - 1) / 3.0f - pen) * scale - g->x0 - 0.5f,
                                (py + (sy - 1) / 3.0f - base) * scale - g->y0 - 0.5f);
        v = fmaxf(v, sum / 9);
        pen += g->advance / scale;
    }
    return v;
}

/* (signed distance to a rounded rectangle's edge, > 0 inside: half sizes hw, hh, corner radius r) */
static float rounded_rect(float x, float y, float hw, float hh, float r) {
    float qx = fmaxf(fabsf(x) - (hw - r), 0), qy = fmaxf(fabsf(y) - (hh - r), 0);
    float out = sqrtf(qx * qx + qy * qy);
    return out > 0 ? r - out : fminf(hw - fabsf(x), hh - fabsf(y));
}

/* A sprite's size in the atlas (w x h, corner radius r), for the sizes in v, at scale k */
static void ta_size(int sp, const TouchView *v, float k, int *w, int *h, float *r) {
    float cw, ch, cr;
    switch (sp) {
    case TS_FACE_A: case TS_FACE_B: case TS_FACE_X: case TS_FACE_Y: cw = ch = 2.0f * v->face_r; cr = v->face_r; break;
    case TS_L: case TS_R: case TS_ZL: case TS_ZR: cw = v->pill_w, ch = v->pill_h, cr = v->pill_h / 2.0f; break;
    case TS_MINUS: case TS_PLUS: case TS_MENU: case TS_SMALLER: case TS_BIGGER:
        cw = ch = 2.0f * v->small_r; cr = v->small_r; break;
    case TS_BASE: cw = ch = 2.0f * v->base_r; cr = v->base_r; break;
    case TS_KNOB: cw = ch = 2.0f * v->knob_r; cr = v->knob_r; break;
    case TS_DPAD: cw = ch = 2.0f * v->dpad_r; cr = v->arm_w * 0.22f; break;
    case TS_ARM_V: cw = v->arm_w, ch = v->dpad_r; cr = v->arm_w * 0.22f; break;
    case TS_ARM_H: cw = v->dpad_r, ch = v->arm_w; cr = v->arm_w * 0.22f; break;
    default: cw = v->wide_w, ch = v->pill_h, cr = v->pill_h / 2.0f; break;   /* Reset, Undo, Redo, Done, ABXY */
    }
    cw *= v->scale[sp];
    ch *= v->scale[sp];
    cr *= v->scale[sp];
    *w = (int)ceilf(cw * k) + 4;
    *h = (int)ceilf(ch * k) + 4;
    *r = cr * k;
}

/* One sprite into a w x h cell of the atlas at (x0, y0); r: its corners' radius (a circle: half its size) */
static void ta_paint(int sprite, int pressed, int x0, int y0, int w, int h, float r) {
    static const uint8_t dark[3] = { 18, 14, 10 }, light[3] = { 236, 214, 160 }, gold[3] = { 226, 178, 92 },
                         text[3] = { 245, 236, 215 }, ink[3] = { 30, 22, 14 };
    float cx = w / 2.0f, cy = h / 2.0f, hw = w / 2.0f - 2, hh = h / 2.0f - 2;
    int knob = sprite == TS_KNOB, base = sprite == TS_BASE, dpad = sprite == TS_DPAD;
    float size = dpad ? r / 0.22f : fminf(hw, hh);     /* (the d-pad: an arm's width) */
    float ring = fmaxf(2.0f, (base ? hw * 0.035f : dpad ? size * 0.06f : size * 0.07f));
    float fill_a = base ? 0.20f : knob ? (pressed ? 0.62f : 0.40f) : pressed ? 0.72f : dpad ? 0.42f : 0.38f;
    float ring_a = base ? (pressed ? 0.55f : 0.40f) : pressed ? 0.90f : 0.55f;
    fill_a *= ta.opacity, ring_a *= ta.opacity;      /* (Touch Controls Opacity) */
    float cap = sprite >= TS_L && sprite <= TS_ZR ? hh * 0.95f : sprite >= TS_RESET ? hh * 0.85f : hh * 0.82f;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float px = x + 0.5f, py = y + 0.5f, sd;
            if (dpad) {                              /* (a cross: two arms) */
                float a = size / 2 - 0.5f;
                sd = fmaxf(rounded_rect(px - cx, py - cy, hw, a, r), rounded_rect(px - cx, py - cy, a, hh, r));
            } else {
                sd = rounded_rect(px - cx, py - cy, hw, hh, fminf(r, fminf(hw, hh)));
            }
            float in = clamp01(sd + 0.5f);
            if (in <= 0) continue;
            uint32_t *d = &ta.pixels[(size_t)(y0 + y) * TA_SIZE + x0 + x];
            osd_blend(d, knob ? light : pressed ? gold : dark, in * fill_a);
            osd_blend(d, light, (in - clamp01(sd - ring + 0.5f)) * ring_a);
            if (!knob && !base) osd_blend(d, pressed ? ink : text, label_at(sprite, px, py, cx, cy, (float)w, (float)h, cap) * 0.92f * ta.opacity);
        }
}

/* The atlas for a screen w x h: the sprites at the size touch_view gives them, smaller if they don't fit */
static void ta_build(const TouchView *v, int w, int h) {
    ta.opacity = v->opacity;
    for (ta.k = 1;; ta.k *= 0.85f) {
        memset(ta.pixels, 0, (size_t)TA_SIZE * TA_ROWS * 4);
        int x = 0, y = 0, row = 0, fits = 1;
        for (int sp = 0; sp < TS_COUNT && fits; sp++)
            for (int pr = 0; pr < 2 && fits; pr++) {
                if ((sp == TS_ARM_V || sp == TS_ARM_H) && !pr) continue;   /* (only ever drawn pressed) */
                int cw, ch;
                float r;
                ta_size(sp, v, ta.k, &cw, &ch, &r);
                if (x + cw > TA_SIZE) x = 0, y += row, row = 0;
                if (y + ch > TA_ROWS) { fits = 0; break; }
                ta_paint(sp, pr, x, y, cw, ch, r);
                ta.cell[sp][pr][0] = (VkOffset3D){ x, y, 0 };
                ta.cell[sp][pr][1] = (VkOffset3D){ x + cw, y + ch, 1 };
                x += cw;
                if (ch > row) row = ch;
            }
        ta.used = y + row;
        if (fits) break;
    }
    ta.w = w;
    ta.h = h;
    memcpy(ta.scale, v->scale, sizeof ta.scale);
    ta.dirty = 1;
}

static void touch_draw(VkCommandBuffer cmd, int s, const TouchView *v) {
    if (ta.w != (int)out.width || ta.h != (int)out.height || memcmp(ta.scale, v->scale, sizeof ta.scale) != 0 ||
        ta.opacity != v->opacity)
        ta_build(v, (int)out.width, (int)out.height);   /* (the screen or a size changed: drawn again) */
    if (ta.dirty) {
        barrier(cmd, ta.image, ta.ready ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        size_t bytes = (size_t)TA_SIZE * (size_t)ta.used * 4;   /* (the rows in use; vkCmdUpdateBuffer: 64 KB a call) */
        for (size_t o = 0; o < bytes; o += 65536)
            vkCmdUpdateBuffer(cmd, ta.buffer, o, bytes - o < 65536 ? (bytes - o + 3) & ~(size_t)3 : 65536,
                              (const uint8_t *)ta.pixels + o);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .imageExtent = { TA_SIZE, (uint32_t)ta.used, 1 } };
        vkCmdCopyBufferToImage(cmd, ta.buffer, ta.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(cmd, ta.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ta.dirty = 0;
        ta.ready = 1;
    }
    VkOffset3D sb[TS_COUNT + 2][2], db[TS_COUNT + 2][2];
    int n = 0;
    for (int i = 0; i < v->count; i++) {             /* (each centred on its place, clipped to the screen) */
        const TouchItem *it = &v->items[i];
        const VkOffset3D *c = ta.cell[it->sprite][it->pressed || it->sprite == TS_ARM_V || it->sprite == TS_ARM_H];
        float cw = (float)(c[1].x - c[0].x) / ta.k, ch = (float)(c[1].y - c[0].y) / ta.k;
        float x0 = it->x - cw / 2, y0 = it->y - ch / 2, x1 = x0 + cw, y1 = y0 + ch;
        float cx0 = fmaxf(x0, 0), cy0 = fmaxf(y0, 0), cx1 = fminf(x1, (float)out.width), cy1 = fminf(y1, (float)out.height);
        if (cx1 - cx0 < 1 || cy1 - cy0 < 1) continue;
        db[n][0] = (VkOffset3D){ (int32_t)cx0, (int32_t)cy0, 0 };
        db[n][1] = (VkOffset3D){ (int32_t)cx1, (int32_t)cy1, 1 };
        /* (the part of the cell shown: mirrored, the clipped side is at the other end) */
        float l = (cx0 - x0) * ta.k, r = (x1 - cx1) * ta.k, t = (cy0 - y0) * ta.k, b = (y1 - cy1) * ta.k;
        if (it->flip & 1) { float z = l; l = r; r = z; }
        if (it->flip & 2) { float z = t; t = b; b = z; }
        sb[n][0] = (VkOffset3D){ c[0].x + (int32_t)l, c[0].y + (int32_t)t, 0 };
        sb[n][1] = (VkOffset3D){ c[1].x - (int32_t)r, c[1].y - (int32_t)b, 1 };
        if (it->flip & 1) { int32_t z = sb[n][0].x; sb[n][0].x = sb[n][1].x; sb[n][1].x = z; }   /* (read backwards) */
        if (it->flip & 2) { int32_t z = sb[n][0].y; sb[n][0].y = sb[n][1].y; sb[n][1].y = z; }
        n++;
    }
    render_barrier(cmd);
    if (n) render_draw_copies(cmd, ta.view, TA_SIZE, TA_ROWS, (const VkOffset3D (*)[2])sb, out.view[s],
                              vk.swapchain_format, out.width, out.height, (const VkOffset3D (*)[2])db, n, 1, 0, 1);
}

/* ---- the slots ---- */

static VkFormat ui_format(void) {
    return vk.swapchain_format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM
         : vk.swapchain_format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : vk.swapchain_format;
}

/* (Re)create the slots at the window's size. Waits until the present thread holds none. */
static void make_out_images(void) {
    pthread_mutex_lock(&out.lock);
    while (out.busy >= 0) pthread_cond_wait(&out.cond, &out.lock);
    out.pending = -1;
    render_flush();
    VK_CHECK(vkWaitForFences(vk.device, OUT_SLOTS, out.copied, VK_TRUE, UINT64_MAX));
    for (int i = 0; i < OUT_SLOTS; i++) {
        if (out.image[i]) {
            vkDestroyImageView(vk.device, out.view[i], NULL);
            vkDestroyImageView(vk.device, out.ui_view[i], NULL);
            vkDestroyImage(vk.device, out.image[i], NULL);
            vkFreeMemory(vk.device, out.memory[i], NULL);
        }
        /* (the sRGB format and its UNORM twin, listed: a mutable image without a list loses UBWC) */
        VkFormat formats[2] = { vk.swapchain_format, ui_format() };
        VkImageFormatListCreateInfo fl = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                           .viewFormatCount = 2, .pViewFormats = formats };
        int twin = formats[1] != formats[0];
        VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = twin ? &fl : NULL,
            .flags = twin ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, .imageType = VK_IMAGE_TYPE_2D,
            .format = vk.swapchain_format, .extent = { vk.extent.width, vk.extent.height, 1 }, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        VK_CHECK(vkCreateImage(vk.device, &ii, NULL, &out.image[i]));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(vk.device, out.image[i], &req);
        VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
            .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &out.memory[i]));
        VK_CHECK(vkBindImageMemory(vk.device, out.image[i], out.memory[i], 0));
        VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = out.image[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = vk.swapchain_format, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        VK_CHECK(vkCreateImageView(vk.device, &vi, NULL, &out.view[i]));
        vi.format = formats[1];
        VK_CHECK(vkCreateImageView(vk.device, &vi, NULL, &out.ui_view[i]));
        barrier(render_cmd(), out.image[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    out.width = vk.extent.width;
    out.height = vk.extent.height;
    out.last = -1;
    pthread_mutex_unlock(&out.lock);
}

/* A slot the game thread may write: neither waiting nor being presented, its last copy done */
static int take_slot(void) {
    pthread_mutex_lock(&out.lock);
    int s = 0;
    while (s == out.pending || s == out.busy || s == out.ui_slot) s++;
    out.game_slot = s;
    pthread_mutex_unlock(&out.lock);
    VK_CHECK(vkWaitForFences(vk.device, 1, &out.copied[s], VK_TRUE, UINT64_MAX));
    return s;
}

static void *present_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&out.lock);
        while (out.pending < 0) pthread_cond_wait(&out.cond, &out.lock);
        int s = out.busy = out.pending;
        out.pending = -1;
        uint32_t width = out.width, height = out.height;
        pthread_mutex_unlock(&out.lock);

        if (window_new) {
            window_new = 0;
            pthread_mutex_lock(&render_queue_lock);
            vkDeviceWaitIdle(vk.device);
            surface_lost = vk_recreate_surface() != 0;
            pthread_mutex_unlock(&render_queue_lock);
            fprintf(stderr, "present: %s\n", surface_lost ? "no new window surface" : "new window surface");
            resized = 0;
        }
        if (resized && !surface_lost) {
            resized = 0;
            pthread_mutex_lock(&render_queue_lock);
            vkDeviceWaitIdle(vk.device);
            vk_create_swapchain(vk.extent.width, vk.extent.height);
            pthread_mutex_unlock(&render_queue_lock);
        }
        if (surface_lost) {                          /* (this frame isn't shown) */
            pthread_mutex_lock(&out.lock);
            out.busy = -1;
            pthread_cond_broadcast(&out.cond);
            pthread_mutex_unlock(&out.lock);
            continue;
        }
        uint32_t index;
        struct timespec ta, tb;
        clock_gettime(CLOCK_MONOTONIC, &ta);
        VkResult r = vkAcquireNextImageKHR(vk.device, vk.swapchain, UINT64_MAX, out.acquired[s], VK_NULL_HANDLE, &index);
        clock_gettime(CLOCK_MONOTONIC, &tb);
        double acquire_ms = (tb.tv_sec - ta.tv_sec) * 1e3 + (tb.tv_nsec - ta.tv_nsec) / 1e6;
        /* (Android may hold the window's buffers back: the GPU queue then waits at our copy, and
         * the game's frames behind it. Normally a few ms.) */
        if (acquire_ms > 30) fprintf(stderr, "present: acquiring a window image took %.0f ms\n", acquire_ms);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) resized = 1;
        else if (r == VK_ERROR_SURFACE_LOST_KHR) surface_lost = 1;   /* (Android took the window: the app is hidden) */
        else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) vk_fail("vkAcquireNextImageKHR", r);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            VkCommandBuffer cmd = out.cmd[s];
            VK_CHECK(vkResetCommandBuffer(cmd, 0));
            VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
            VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
            render_barrier(cmd);                     /* after the game thread's copy into the slot */
            VkImage dst = vk.images[index];
            barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            static int present_blit = -1;            /* (LAA_PRESENT_BLIT: blit here too) */
            if (present_blit < 0) present_blit = getenv("LAA_PRESENT_BLIT") != NULL;
            if (width == vk.extent.width && height == vk.extent.height && !present_blit) {
                VkImageCopy c = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { width, height, 1 } };
                vkCmdCopyImage(cmd, out.image[s], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            } else {                                 /* (the window changed size since this slot was written) */
                VkImageBlit blit = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                     .srcOffsets = { { 0, 0, 0 }, { (int32_t)width, (int32_t)height, 1 } },
                                     .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                     .dstOffsets = { { 0, 0, 0 }, { (int32_t)vk.extent.width, (int32_t)vk.extent.height, 1 } } };
                vkCmdBlitImage(cmd, out.image[s], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                               VK_FILTER_LINEAR);
            }
            barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
            VK_CHECK(vkEndCommandBuffer(cmd));
            VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                                .pWaitSemaphores = &out.acquired[s], .pWaitDstStageMask = &wait_stage,
                                .commandBufferCount = 1, .pCommandBuffers = &cmd,
                                .signalSemaphoreCount = 1, .pSignalSemaphores = &out.rendered[index] };
            VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &out.rendered[index], .swapchainCount = 1,
                                    .pSwapchains = &vk.swapchain, .pImageIndices = &index };
            VK_CHECK(vkResetFences(vk.device, 1, &out.copied[s]));
            pthread_mutex_lock(&render_queue_lock);
            VK_CHECK(vkQueueSubmit(vk.queue, 1, &si, out.copied[s]));
            clock_gettime(CLOCK_MONOTONIC, &ta);
            r = vkQueuePresentKHR(vk.queue, &pi);
            clock_gettime(CLOCK_MONOTONIC, &tb);
            pthread_mutex_unlock(&render_queue_lock);
            double present_ms = (tb.tv_sec - ta.tv_sec) * 1e3 + (tb.tv_nsec - ta.tv_nsec) / 1e6;
            if (present_ms > 30) fprintf(stderr, "present: vkQueuePresentKHR took %.0f ms (holding the queue)\n", present_ms);
            /* (SUBOPTIMAL is fine: Android says it whenever it rotates for us; resizes come as SDL events) */
            if (r == VK_ERROR_OUT_OF_DATE_KHR) resized = 1;
            else if (r == VK_ERROR_SURFACE_LOST_KHR) surface_lost = 1;
            else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) vk_fail("vkQueuePresentKHR", r);
        }
        pthread_mutex_lock(&out.lock);
        out.busy = -1;
        pthread_cond_broadcast(&out.cond);
        pthread_mutex_unlock(&out.lock);
    }
    return NULL;
}

/* LAA_WINDOW_SHOT=n[,n...]: the window's picture of those game frames presented (black bars, Fill Screen's stretch, the
 * overlays) as window_NNNNNN.png in LAA_SCREENSHOT's folder (or the current one); holds that frame up (debug only) */
static void window_shot(int s) {
    static const char *list;
    static long n;
    if (!list) list = getenv("LAA_WINDOW_SHOT") ? getenv("LAA_WINDOW_SHOT") : "";
    if (!*list) return;
    n++;
    int want = 0;
    for (const char *p = list; *p && !want; p = strchr(p, ',') ? strchr(p, ',') + 1 : p + strlen(p)) want = atol(p) == n;
    if (!want) return;
    VkDeviceSize size = (VkDeviceSize)out.width * out.height * 4;
    VkBuffer buf;
    VkDeviceMemory mem;
    void *ptr;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, buf, &req);
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &mem));
    VK_CHECK(vkBindBufferMemory(vk.device, buf, mem, 0));
    VK_CHECK(vkMapMemory(vk.device, mem, 0, size, 0, &ptr));
    VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { out.width, out.height, 1 } };
    vkCmdCopyImageToBuffer(render_cmd(), out.image[s], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &copy);
    render_submit();
    render_flush();
    uint8_t *px = ptr;
    int bgr = vk.swapchain_format == VK_FORMAT_B8G8R8A8_UNORM || vk.swapchain_format == VK_FORMAT_B8G8R8A8_SRGB;
    for (VkDeviceSize k = 0; k < size; k += 4) {
        if (bgr) { uint8_t t = px[k]; px[k] = px[k + 2]; px[k + 2] = t; }
        px[k + 3] = 255;
    }
    char path[4200];
    snprintf(path, sizeof path, "%s/window_%06ld.png", getenv("LAA_SCREENSHOT") ? getenv("LAA_SCREENSHOT") : ".", n);
    if (png_write(path, px, out.width, out.height, (int32_t)out.width * 4) == 0) fprintf(stderr, "render: wrote %s\n", path);
    vkDestroyBuffer(vk.device, buf, NULL);
    vkFreeMemory(vk.device, mem, NULL);
}

/* LAA_SCREEN_FILTER (Settings > Video > Screen Filter): 1 Game Boy (green: #0F380F #306230 #8BAC0F #9BBC0F), 2 Grey
 * (#181818 #545454 #A0A0A0 #E2E2E2): the picture in 4 shades (screen_filter.frag), 0 = as it is */
static int screen_filter(void) {
    static int f, gen = -1;
    if (gen != kernel_settings_gen) {
        gen = kernel_settings_gen;
        const char *v = getenv("LAA_SCREEN_FILTER");
        f = v ? atoi(v) : 0;
        if (f < 0 || f > 2) f = 0;
    }
    return f;
}

void render_present(uint64_t texture, const int32_t crop[4]) {
    static int reupload = -1;
    if (reupload < 0) reupload = getenv("LAA_REUPLOAD") != NULL;
    if (reupload) render_reupload_all();
    render_images_new_frame();
    render_pools_reap();
    if (!active || !texture) return;
    HostImage *h = render_image_find(texture);
    if (h) render_image_flush_clear(h);              /* (cleared but never drawn into) */
    render_submit();                                 /* the frame's rendering (the copy below comes after it) */
    render_timestamps_update();
    render_gpu_timing_frame(nvn_frame_count());
    render_capture_print(nvn_frame_count());
    render_guard_check(nvn_frame_count());
    static int settings_gen = -1;                    /* the overlays' settings: the menu can change them */
    if (settings_gen != kernel_settings_gen) {
        settings_gen = kernel_settings_gen;
        osd.on = getenv("LAA_SHOW_FPS") && atoi(getenv("LAA_SHOW_FPS"));
        osd.shaders = getenv("LAA_SHADER_OSD") && atoi(getenv("LAA_SHADER_OSD"));
        osd.corner = getenv("LAA_FPS_CORNER") ? atoi(getenv("LAA_FPS_CORNER")) & 3 : 0;
        if ((osd.on || osd.shaders) && !osd.buffer) osd_init();
        osd.w[OSD_FPS] = 0;                          /* (drawn again at the next count, from now) */
        osd.window_start = osd.last = osd_now_ms();
        osd.frames = 0;
    }
    if (osd.on || osd.shaders) osd_update();
    int from_gpu = h && h->gpu_written;
    if (!from_gpu && read_guest_texture(gptr(texture)) != 0) return;
    VkImage src = from_gpu ? h->image : frame.image;
    int32_t width = (int32_t)(from_gpu ? h->width : frame.width), height = (int32_t)(from_gpu ? h->height : frame.height);
    if (out.width != vk.extent.width || out.height != vk.extent.height) make_out_images();
    int s = take_slot();

    VkCommandBuffer cmd = render_cmd();
    VkImageLayout src_layout = VK_IMAGE_LAYOUT_GENERAL;
    if (!from_gpu) {                                 /* staging buffer -> frame image */
        barrier(cmd, frame.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .imageExtent = { frame.width, frame.height, 1 } };
        vkCmdCopyBufferToImage(cmd, frame.staging, frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    /* frame image -> slot (scaled to fit) */
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { width, height, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        /* upside down: NVN's (OpenGL's) row 0 is the bottom of the screen, Vulkan's the top */
        .dstOffsets = { { 0, (int32_t)out.height, 0 }, { (int32_t)out.width, 0, 1 } },
    };
    if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] + crop[2] <= width && crop[1] + crop[3] <= height) {
        /* the window's crop: only this part of the texture is shown (dynamic resolution) */
        blit.srcOffsets[0] = (VkOffset3D){ crop[0], crop[1], 0 };
        blit.srcOffsets[1] = (VkOffset3D){ crop[0] + crop[2], crop[1] + crop[3], 1 };
    }
    /* where in the window: all of it with Fill Screen (the game drew its 3D view as wide as the window), else the
     * picture keeps its shape, centred, black beside it (a 20:9 phone: bars at the sides) */
    int32_t dx0 = 0, dy0 = 0, dx1 = (int32_t)out.width, dy1 = (int32_t)out.height;
    int32_t sw = blit.srcOffsets[1].x - blit.srcOffsets[0].x, sh = blit.srcOffsets[1].y - blit.srcOffsets[0].y;
    if (!fill_screen && sw > 0 && sh > 0) {
        double sa = (double)sw / sh, da = (double)out.width / out.height;
        if (da > sa * 1.01) { int32_t w = (int32_t)(out.height * sa + 0.5); dx0 = ((int32_t)out.width - w) / 2; dx1 = dx0 + w; }
        else if (da < sa / 1.01) { int32_t hh = (int32_t)(out.width / sa + 0.5); dy0 = ((int32_t)out.height - hh) / 2; dy1 = dy0 + hh; }
    }
    if (dx0 > 0 || dy0 > 0) {                        /* (the bars) */
        VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, out.image[s], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
        render_barrier(cmd);
        blit.dstOffsets[0] = (VkOffset3D){ dx0, dy1, 0 };
        blit.dstOffsets[1] = (VkOffset3D){ dx1, dy0, 1 };
    }
    static int present_blit = -1;                    /* LAA_PRESENT_BLIT=1: the frame -> slot by vkCmdBlitImage, as before */
    if (present_blit < 0) present_blit = getenv("LAA_PRESENT_BLIT") != NULL;
    if (from_gpu && !present_blit) {                 /* (drawn: blits are slow on the Adreno) */
        VkOffset3D sb[2] = { blit.srcOffsets[0], blit.srcOffsets[1] };
        VkOffset3D db[2] = { { dx0, dy0, 0 }, { dx1, dy1, 1 } };
        render_image_init_layout(cmd, h);
        render_barrier(cmd);
        render_draw_copy_filtered(cmd, render_image_view(h, &(TextureView){ 0 }, TEXDIM_2D, 0), h->width, h->height, sb,
                                  out.view[s], vk.swapchain_format, out.width, out.height, db, 1, 1, screen_filter());
    } else {
        vkCmdBlitImage(cmd, src, src_layout, out.image[s], VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    }
    if ((osd.on && osd.w[OSD_FPS]) || osd.shown) osd_draw(cmd, s);
    TouchView tv;
    if (touch_view((int)out.width, (int)out.height, &tv)) {
        if (!ta.pixels) ta_init();
        touch_draw(cmd, s, &tv);
    }
    render_barrier(cmd);
    render_submit();
    if (!from_gpu) render_flush();                   /* (the staging buffer is used again next frame) */
    window_shot(s);

    pthread_mutex_lock(&out.lock);                   /* hand it over (a frame still waiting is dropped) */
    if (!out.ui_on) out.pending = s;                 /* (under the pause menu: kept as its background) */
    out.last = s;
    out.game_slot = -1;
    pthread_cond_broadcast(&out.cond);
    pthread_mutex_unlock(&out.lock);
}

/* ---- the menu (runtime/ui) draws whole frames itself: before the game starts, or while it is paused ---- */

VkFormat render_ui_format(void) { return ui_format(); }

int render_ui_begin(RenderUiTarget *t) {
    if (!active) return -1;
    if (out.width != vk.extent.width || out.height != vk.extent.height) {
        make_out_images();
        render_flush();                              /* (their layout changes, recorded there, come first) */
    }
    pthread_mutex_lock(&out.lock);                   /* one frame at a time: the display sets the pace */
    while (out.pending >= 0) pthread_cond_wait(&out.cond, &out.lock);
    int s = 0;
    while (s == out.busy || s == out.last || s == out.game_slot) s++;   /* (the game's last frame stays: the paused menu shows it) */
    t->last = out.last;
    out.ui_slot = s;
    pthread_mutex_unlock(&out.lock);
    VK_CHECK(vkWaitForFences(vk.device, 1, &out.copied[s], VK_TRUE, UINT64_MAX));
    t->slot = s;
    t->image = out.image[s];
    t->view = out.ui_view[s];
    t->last_view = t->last >= 0 ? out.ui_view[t->last] : VK_NULL_HANDLE;
    t->width = out.width;
    t->height = out.height;
    return 0;
}

void render_ui_set(int on) { out.ui_on = on; }

void render_ui_end(const RenderUiTarget *t) {
    pthread_mutex_lock(&out.lock);
    out.ui_slot = -1;
    out.pending = t->slot;
    pthread_cond_broadcast(&out.cond);
    pthread_mutex_unlock(&out.lock);
}
