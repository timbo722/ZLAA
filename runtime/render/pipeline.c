/*
 * pipeline.c - translated shaders, and Vulkan pipelines for the game's draw state.
 *
 * A Vulkan pipeline bakes in most of what NVN sets with separate state objects (shaders,
 * vertex layout, blending, depth test, ...). We collect that state into a PipelineKey and keep
 * one pipeline per distinct key. Viewports, scissors, blend color, stencil reference and
 * masks, depth bias and line width stay "dynamic" (set per draw) so they don't multiply the
 * number of pipelines.
 */
#include "render_internal.h"
#include "render/shader/shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/resource.h>

/* ================================================================ shaders */

#define SHADER_BUCKETS 1024
static HostShader *shader_buckets[SHADER_BUCKETS];

/* LAA_DEBUG_VS=address (+ LAA_DUMP_DRAWS_AT=frame): that vertex shader also stores its position and
 * attribute 1 per vertex in a buffer, printed at that frame (render_capture_print) */
static VkBuffer capture_buffer;
static float *capture_ptr;

/* A small buffer that shaders write through its GPU address and the CPU reads (memory both can see, always up to date) */
static void *debug_buffer(VkDeviceSize size, VkBuffer *buffer, uint64_t *address) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, *buffer, &req);
    VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags, .allocationSize = req.size,
        .memoryTypeIndex = vk_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkDeviceMemory mem;
    void *p;
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &mem));
    VK_CHECK(vkBindBufferMemory(vk.device, *buffer, mem, 0));
    VK_CHECK(vkMapMemory(vk.device, mem, 0, VK_WHOLE_SIZE, 0, &p));
    VkBufferDeviceAddressInfo ai = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = *buffer };
    *address = vkGetBufferDeviceAddress(vk.device, &ai);
    return p;
}

static void make_capture_buffer(void) {
    capture_ptr = debug_buffer(256 * 32, &capture_buffer, &shader_capture_address);
    for (int i = 0; i < 256 * 8; i++) capture_ptr[i] = -9;
}

/* LAA_SHADER_GUARD=1: shaders that end at the translator's dispatch guard (a jump to no block, or
 * a loop that never ends: it would hang the GPU) say so in a buffer, checked every frame */
static VkBuffer guard_buffer;
static volatile uint32_t *guard_ptr;

void render_guard_init(void) {                       /* (before any shader is translated) */
    if (getenv("LAA_DISPATCH_LIMIT")) {              /* (another jump limit for the dispatch loop: changes the SPIR-V) */
        shader_dispatch_limit = (uint32_t)strtoul(getenv("LAA_DISPATCH_LIMIT"), NULL, 0);
        if (shader_dispatch_limit < 16) shader_dispatch_limit = 16;
        fprintf(stderr, "render: LAA_DISPATCH_LIMIT: shaders end after %u jumps\n", shader_dispatch_limit);
    }
    if (getenv("LAA_FS_DISPATCH_LIMIT")) {           /* (fragment shaders only) */
        shader_fs_dispatch_limit = (uint32_t)strtoul(getenv("LAA_FS_DISPATCH_LIMIT"), NULL, 0);
        if (shader_fs_dispatch_limit < 16) shader_fs_dispatch_limit = 16;
        fprintf(stderr, "render: LAA_FS_DISPATCH_LIMIT: fragment shaders end after %u jumps\n", shader_fs_dispatch_limit);
    }
    if (getenv("LAA_DISPATCH_WARN")) {               /* (with LAA_SHADER_GUARD: how many jumps real shaders need) */
        shader_dispatch_warn = (uint32_t)strtoul(getenv("LAA_DISPATCH_WARN"), NULL, 0);
        if (shader_dispatch_warn < 2) shader_dispatch_warn = 2;
    }
    if (getenv("LAA_GUARD_REGS")) {                  /* (registers a runaway invocation reports: "8,23,25") */
        const char *p = getenv("LAA_GUARD_REGS");
        for (int k = 0; k < SHADER_GUARD_REGS && *p; k++) {
            char *end;
            shader_guard_regs[k] = (int)strtol(p, &end, 0);
            if (end == p) break;
            p = *end == ',' ? end + 1 : end;
        }
    }
    if (!getenv("LAA_SHADER_GUARD")) return;
    guard_ptr = debug_buffer(4 * SHADER_GUARD_WORDS * SHADER_GUARD_SLOTS, &guard_buffer, &shader_guard_address);
    memset((void *)guard_ptr, 0, 4 * SHADER_GUARD_WORDS * SHADER_GUARD_SLOTS);
    fprintf(stderr, "render: LAA_SHADER_GUARD: shaders report hitting the dispatch guard\n");
}

void render_guard_check(uint64_t frame) {
    if (!guard_ptr) return;
    for (int i = 0; i < SHADER_GUARD_SLOTS; i++) {
        volatile uint32_t *e = guard_ptr + SHADER_GUARD_WORDS * i;
        if (!e[2]) continue;
        uint64_t id = e[0] | (uint64_t)e[1] << 32;
        fprintf(stderr, "render: frame %llu: shader %#llx hit the dispatch guard: %s\n", (unsigned long long)frame,
                (unsigned long long)id, e[2] == SHADER_GUARD_NO_BLOCK ? "jump to no block" : e[2] == SHADER_GUARD_JUMPS ? "too many jumps (a loop that never ends)"
                                                     : "many jumps in one invocation (a loop running long)");
        if (e[3]) {                                  /* (the first runaway invocation: where it was, its values) */
            char regs[256];
            int n = 0;
            for (int k = 0; k < SHADER_GUARD_REGS && shader_guard_regs[k] >= 0; k++)
                n += snprintf(regs + n, sizeof regs - n, " R%d=%#x", shader_guard_regs[k], e[8 + k]);
            regs[n] = 0;
            fprintf(stderr, "render:   at block %u (code %#llx), pixel %u,%u, P0-6 %#x,%s\n", e[4],
                    (long long)shader_guard_block_offset(id, e[4]), e[5], e[6], e[7], n ? regs : " (LAA_GUARD_REGS: none)");
            e[3] = 0;
        }
        e[2] = 0;
    }
}

void render_capture_print(uint64_t frame) {
    static int64_t at = -2;
    if (at == -2) at = getenv("LAA_DUMP_DRAWS_AT") ? strtoll(getenv("LAA_DUMP_DRAWS_AT"), NULL, 0) : -1;
    if (!capture_ptr || frame != (uint64_t)at) return;
    render_flush();
    for (int s = 0; s < 64; s++) {
        const float *f = capture_ptr + 8 * s;
        if (f[0] == -9) continue;
        fprintf(stderr, "render: vs capture instance %d vertex %d: pos %g %g %g %g  attr1 %g %g %g %g\n", s / 4, s % 4,
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
    }
}

/* time spent creating shaders and pipelines (render_stats prints it: each one stalls a frame) */
double render_compile_ms;
unsigned render_compiles;
RenderHitch render_hitch;                        /* (main thread) this frame's part of it: LAA_HITCH_LOG */
static double compile_clock(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static unsigned shader_bucket(uint64_t code) { return (unsigned)((code >> 6) * 0x9E3779B1u >> 22) & (SHADER_BUCKETS - 1); }

/* How many textures the wide layout holds per shader (make_layouts): all a shader can have, where the GPU allows it */
static uint32_t wide_textures(void) {
    uint32_t n = SHADER_MAX_TEXTURES;
    if (vk.limits.maxPerStageDescriptorSamplers < n) n = vk.limits.maxPerStageDescriptorSamplers;
    if (vk.limits.maxPerStageDescriptorSampledImages < n) n = vk.limits.maxPerStageDescriptorSampledImages;
    return n > RENDER_LAYOUT_TEXTURES ? n : RENDER_LAYOUT_TEXTURES;
}

/* The shaders that need the wide layout: hardly any, so a short list (read without the lock) */
static VkShaderModule wide_modules[64];
static int nwide;
static pthread_mutex_t wide_lock = PTHREAD_MUTEX_INITIALIZER;
static void add_wide(VkShaderModule m) {
    pthread_mutex_lock(&wide_lock);
    if (nwide < 64) {
        wide_modules[nwide] = m;
        __atomic_store_n(&nwide, nwide + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&wide_lock);
}
static void forget_wide(VkShaderModule m) {          /* (the driver may give a freed shader's handle to another) */
    pthread_mutex_lock(&wide_lock);
    for (int i = 0; i < nwide; i++) if (wide_modules[i] == m) wide_modules[i] = VK_NULL_HANDLE;
    pthread_mutex_unlock(&wide_lock);
}
static int is_wide(VkShaderModule m) {
    int n = __atomic_load_n(&nwide, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) if (wide_modules[i] == m) return 1;
    return 0;
}

/* Translate one shader into a new HostShader (not in the table yet). `ahead`: on the translating
 * thread, which leaves out the debugging options (they touch the main thread's state). */
static HostShader *make_shader(uint64_t code, uint64_t control, int stage, uint32_t extra_outputs, int ahead) {
    HostShader *s = calloc(1, sizeof *s);
    s->code = code;
    s->stage = stage;
    s->extra_outputs = extra_outputs;
    uint64_t storage, size;
    if (!nvn_pool_find(code, &storage, &size)) {
        snprintf(s->info.error, sizeof s->info.error, "code isn't in a memory pool");
    } else {
        uint64_t avail = storage + size - code;
        uint32_t c_off = 0, c_size = 0;
        if (control) shader_constants(gptr(control), &c_off, &c_size);
        if (c_off > avail || c_size > avail - c_off) c_off = c_size = 0;
        const uint8_t *p = gptr(code);
        /* LAA_DEBUG_FS=address: that fragment shader outputs 0.5 (is it drawing at all? what does it cost?) */
        int options = nvn_depth_mode() == 0 ? SHADER_GL_DEPTH : 0;   /* (z -w..w -> 0..w, unless already 0..w) */
        static int full_half = -1;                   /* LAA_FULL_HALF=1: packed halves in full precision */
        if (full_half < 0) full_half = getenv("LAA_FULL_HALF") != NULL;
        if (full_half) options |= SHADER_FULL_HALF;
        static int guard_stage = -2;                 /* LAA_GUARD_STAGE=fs|cs: the guard report in that stage only */
        if (guard_stage == -2) {
            const char *g = getenv("LAA_GUARD_STAGE");
            guard_stage = !g ? -1 : !strcmp(g, "fs") ? SHADER_FRAGMENT : !strcmp(g, "cs") ? SHADER_COMPUTE : -1;
        }
        if (shader_guard_address && (guard_stage < 0 || stage == guard_stage)) options |= SHADER_GUARD_REPORT;
        static int demote = -1;                      /* LAA_KIL_DEMOTE=1: KIL as demote-to-helper (GPU hang test) */
        if (demote < 0) demote = getenv("LAA_KIL_DEMOTE") && atoi(getenv("LAA_KIL_DEMOTE")) && vk.demote;
        if (demote && stage == SHADER_FRAGMENT) options |= SHADER_KIL_DEMOTE;
        static int no_quad = -1;                     /* LAA_NO_QUAD=1: SHFL without lane exchanges (GPU hang test) */
        if (no_quad < 0) no_quad = getenv("LAA_NO_QUAD") && atoi(getenv("LAA_NO_QUAD"));
        if (no_quad) options |= SHADER_DEBUG_NO_QUAD;
        static int dispatch_loop = -1;               /* LAA_DISPATCH_LOOP=1: jumps as the old dispatch loop (comparisons) */
        if (dispatch_loop < 0) dispatch_loop = getenv("LAA_DISPATCH_LOOP") && atoi(getenv("LAA_DISPATCH_LOOP"));
        if (dispatch_loop) options |= SHADER_DISPATCH_LOOP;
        if (!ahead && stage == SHADER_VERTEX && getenv("LAA_DEBUG_VS") && strtoull(getenv("LAA_DEBUG_VS"), NULL, 0) == code) {
            if (!capture_buffer) make_capture_buffer();
            options |= SHADER_DEBUG_CAPTURE;
        }
        const char *debug_fs = getenv("LAA_DEBUG_FS");   /* (addresses "a,b,...", or "all": every fragment shader) */
        int debug_this = debug_fs && !strcmp(debug_fs, "all") && stage == SHADER_FRAGMENT;
        for (const char *s = debug_fs; s && *s && !debug_this;) {
            char *end;
            if (strtoull(s, &end, 0) == code) debug_this = 1;
            if (end == s) break;
            s = *end == ',' ? end + 1 : end;
        }
        if (!ahead && debug_this) {
            options |= SHADER_DEBUG_CONST;
            if (getenv("LAA_DEBUG_FS_INPUT")) options |= ((int)strtol(getenv("LAA_DEBUG_FS_INPUT"), NULL, 0) + 1) << 8;
        }
        /* LAA_STUCK_FS=address (+ LAA_STUCK_EVERY=n, a power of two, default 256): in that fragment shader the pixels
         * at multiples of n spin in the dispatch loop until the guard: what a never-ending loop costs the GPU */
        const char *stuck = getenv("LAA_STUCK_FS");
        if (stuck && stage == SHADER_FRAGMENT && strtoull(stuck, NULL, 16) == code) {
            if (getenv("LAA_STUCK_EVERY")) shader_stuck_every = (uint32_t)strtoul(getenv("LAA_STUCK_EVERY"), NULL, 0);
            options |= SHADER_DEBUG_STUCK;
        }
        /* LAA_PATCH=shader:offset=word,shader:offset=word (hex; offset as tools/maxwell_dis.py prints it, after the
         * 0x80-byte header of graphics stages): those instruction words replaced before translation (GPU hang tests) */
        uint8_t *patched = NULL;
        const char *patch = getenv("LAA_PATCH");
        for (const char *q = patch; q && *q; ) {
            char *e;
            uint64_t sh = strtoull(q, &e, 16), off = 0, word = 0;
            if (*e == ':') off = strtoull(e + 1, &e, 16);
            if (*e == '=') word = strtoull(e + 1, &e, 16);
            uint64_t at = off + (stage == SHADER_COMPUTE ? 0 : 0x80);
            if (sh == code && at + 8 <= avail) {
                if (!patched) {
                    uint64_t n = avail < 0x40000 ? avail : 0x40000;
                    patched = malloc(n);
                    memcpy(patched, p, n);
                    avail = n;
                }
                if (at + 8 <= avail) {
                    uint64_t old;
                    memcpy(&old, patched + at, 8);
                    memcpy(patched + at, &word, 8);
                    fprintf(stderr, "render: shader %#llx: word at %#llx %016llx -> %016llx\n", (unsigned long long)code,
                            (unsigned long long)off, (unsigned long long)old, (unsigned long long)word);
                }
            }
            q = strchr(e, ',');
            if (q) q++;
        }
        const uint8_t *src = patched ? patched : p;
        int ok = shader_translate(src, avail, stage, p + c_off, c_size, control ? gptr(control) : NULL, options,
                                  vk.typed_inputs ? extra_outputs & 0xFFFF : extra_outputs, vk.typed_inputs ? extra_outputs >> 16 : 0, code, &s->info) == 0;
        free(patched);
        uint32_t most = stage == SHADER_COMPUTE ? RENDER_LAYOUT_TEXTURES : wide_textures();
        if (ok && s->info.ntextures > most) {
            snprintf(s->info.error, sizeof s->info.error, "%u textures, the layout has %u", s->info.ntextures, most);
            fprintf(stderr, "render: shader %#llx: %s\n", (unsigned long long)code, s->info.error);
            ok = 0;
        }
        if (ok) {
            VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                            .codeSize = s->info.words * 4, .pCode = s->info.spirv };
            VK_CHECK(vkCreateShaderModule(vk.device, &ci, NULL, &s->module));
            if (s->info.ntextures > RENDER_LAYOUT_TEXTURES) add_wide(s->module);
            s->constants = code + c_off;
            s->constants_size = c_size;
        }
    }
    return s;
}

static void free_shader(HostShader *s) {
    if (s->compute) vkDestroyPipeline(vk.device, s->compute, NULL);
    if (s->module) { forget_wide(s->module); vkDestroyShaderModule(vk.device, s->module, NULL); }
    shader_free(&s->info);
    free(s);
}

static HostShader *find_shader(uint64_t code, int stage, uint32_t extra_outputs) {
    for (HostShader *s = shader_buckets[shader_bucket(code)]; s; s = s->next)
        if (s->code == code && s->stage == stage && s->extra_outputs == extra_outputs) return s;
    return NULL;
}

/* LAA_HITCH_LOG: when each shader was queued to be translated ahead, and when that was done (a shader the main
 * thread translates itself at its first draw says how late the thread was, or that it never had it) */
#define AHEAD_TRACE 16384
static struct { uint64_t code; double queued, done; } ahead_trace[AHEAD_TRACE];
static int ahead_tracing = -1;
static unsigned ahead_backlog(void);

static void trace_ahead(uint64_t code, int done) {    /* (under ahead_lock) */
    if (ahead_tracing < 0) ahead_tracing = getenv("LAA_HITCH_LOG") != NULL;
    if (!ahead_tracing) return;
    unsigned h = (unsigned)((code >> 4) * 0x9E3779B1u) % AHEAD_TRACE;
    for (unsigned n = 0; n < AHEAD_TRACE && ahead_trace[h].code && ahead_trace[h].code != code; n++) h = (h + 1) % AHEAD_TRACE;
    ahead_trace[h].code = code;
    if (done) ahead_trace[h].done = compile_clock(); else if (!ahead_trace[h].queued) ahead_trace[h].queued = compile_clock();
}

static void report_late(uint64_t code, int stage);
static HostShader *ahead_done;

HostShader *render_shader(uint64_t code, uint64_t control, int stage, uint32_t extra_outputs) {
    HostShader *s = find_shader(code, stage, extra_outputs);
    if (s) return s;
    /* what the translating threads finished since the last present, first: the game loads a scene on its main thread
     * without presenting, so after a load its shaders were all still waiting (up to 186 ms) and translated again here */
    static int adopt_late = -1;                      /* LAA_NO_ADOPT_AT_DRAW=1: only at presents, as before */
    if (adopt_late < 0) adopt_late = getenv("LAA_NO_ADOPT_AT_DRAW") == NULL;
    if (adopt_late && __atomic_load_n(&ahead_done, __ATOMIC_RELAXED)) {
        render_adopt_shaders();
        if ((s = find_shader(code, stage, extra_outputs))) return s;
    }
    if (ahead_tracing > 0) report_late(code, stage);
    double t0 = compile_clock();
    s = make_shader(code, control, stage, extra_outputs, 0);
    unsigned b = shader_bucket(code);
    s->next = shader_buckets[b];
    shader_buckets[b] = s;
    if (!s->module) fprintf(stderr, "render: shader %#llx (stage %d) not translated: %s\n",
                            (unsigned long long)code, stage, s->info.error);
    double dt = compile_clock() - t0;
    render_compile_ms += dt;
    render_hitch.translate_ms += dt;
    render_hitch.translates++;
    return s;
}

/* ---- translating ahead ----
 * The game sets up its programs (nvnProgramSetShaders) while it loads, and draws with them
 * later. Translating at the first draw put ~40 shaders (~0.7 ms each) into a new scene's first
 * frame. So programs are queued as they are set up and a thread translates them (with the vertex
 * shader variant the fragment shader needs); the main thread takes the results into the table
 * at presents (render_adopt_shaders). A draw that comes first just translates for itself, and
 * the thread's copy is dropped. LAA_NO_SHADERS_AHEAD=1: off. */
#define AHEAD_MAX 4096
static Program ahead_queue[AHEAD_MAX];
static unsigned ahead_head, ahead_tail;
/* ahead_done (above): translated, for the main thread (chained by next) */
static pthread_mutex_t ahead_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ahead_cond = PTHREAD_COND_INITIALIZER;
static double ahead_ms;                              /* time the thread spent (into render_compile_ms) */
static VkPipeline make_compute_pipeline(VkShaderModule module);
static void compiled(double t0);
static VkPipeline create(const PipelineKey *k);
static void mark_compiled(uint64_t code, uint32_t extra);
static unsigned warmups;                             /* (under ahead_lock) made, and their time */
static __thread int warming;                         /* (this thread is making a warm-up pipeline: LAA_HITCH_LOG says so) */
static double warmup_ms;

/* ---- warming up ----
 * The driver compiles a pipeline's shaders the first time a pipeline uses them and keeps them: a later pipeline
 * with the same shaders and any other state took 0.2 ms (median, village walk from a cold cache), one with a new
 * shader ~45 ms, which the first draw couldn't wait for (skipped: pop-in, and a frame missed waiting). So right after
 * a program's shaders are translated (while the game loads its scene), a pipeline with guessed state is made and
 * thrown away; the real one, at the first draw, then costs next to nothing. LAA_NO_WARMUP=1: off. */
static void warm_up(const HostShader *vs, const HostShader *fs) {
    static int off = -1;
    static int warm_nice = 10;                       /* (LAA_WARMUP_NICE=n) */
    if (off < 0) {
        off = getenv("LAA_NO_WARMUP") != NULL;
        if (getenv("LAA_WARMUP_NICE")) warm_nice = atoi(getenv("LAA_WARMUP_NICE"));
    }
    if (off || !vs->module || !fs->module) return;
    double t0 = compile_clock();
    PipelineKey k;
    memset(&k, 0, sizeof k);
    k.vs = vs->module;
    k.fs = fs->module;
    k.vs_code = vs->code;
    k.fs_code = fs->code;
    k.vs_inputs = vs->info.inputs;
    k.vs_extra = vs->extra_outputs;
    k.nattribs = 16;
    for (int i = 0; i < 16; i++)
        if (vs->info.inputs >> i & 1) k.attr[i].format = 0x2E;   /* (RGBA32F: what it reads, from stream 0) */
    k.stream[0].stride = 16;
    k.topology = 4;                                  /* triangles */
    k.depth_test = k.depth_write = 1;
    k.depth_func = 2;                                /* LESS */
    k.depth_format = render_host_format(VK_FORMAT_D24_UNORM_S8_UINT);
    for (uint32_t c = fs->info.color_outputs; c; c >>= 1) k.color_format[k.ncolor++] = VK_FORMAT_R8G8B8A8_UNORM;
    k.channel_mask = 0xFFFFFFFFu;
    k.logic_op = 3;                                  /* (COPY: none) */
    /* (at a low priority: the game's threads and the pipelines draws wait for come first; nice of this thread only) */
    pid_t tid = (pid_t)syscall(SYS_gettid);
    int nice_was = getpriority(PRIO_PROCESS, (id_t)tid);
    setpriority(PRIO_PROCESS, (id_t)tid, warm_nice);
    warming = 1;
    VkPipeline p = create(&k);
    warming = 0;
    setpriority(PRIO_PROCESS, (id_t)tid, nice_was);
    if (p) vkDestroyPipeline(vk.device, p, NULL);
    pthread_mutex_lock(&ahead_lock);
    warmups++;
    warmup_ms += compile_clock() - t0;
    pthread_mutex_unlock(&ahead_lock);
}

static unsigned ahead_backlog(void) { return ahead_head - ahead_tail; }

static void ahead_finish(HostShader *s) {
    pthread_mutex_lock(&ahead_lock);
    trace_ahead(s->code, 1);
    s->next = ahead_done;
    ahead_done = s;
    pthread_mutex_unlock(&ahead_lock);
}

static void report_late(uint64_t code, int stage) {
    pthread_mutex_lock(&ahead_lock);
    unsigned h = (unsigned)((code >> 4) * 0x9E3779B1u) % AHEAD_TRACE;
    for (unsigned n = 0; n < AHEAD_TRACE && ahead_trace[h].code && ahead_trace[h].code != code; n++) h = (h + 1) % AHEAD_TRACE;
    double now = compile_clock(), q = ahead_trace[h].code == code ? ahead_trace[h].queued : 0,
           d = ahead_trace[h].code == code ? ahead_trace[h].done : 0;
    unsigned backlog = ahead_backlog();
    pthread_mutex_unlock(&ahead_lock);
    if (!q) fprintf(stderr, "hitch: shader %#llx (stage %d) at its first draw: never queued ahead\n", (unsigned long long)code, stage);
    else fprintf(stderr, "hitch: shader %#llx (stage %d) at its first draw: queued %.0f ms before, %s; %u programs waiting\n",
                 (unsigned long long)code, stage, now - q, d ? "translated ahead (not adopted yet)" : "not translated yet", backlog);
}

static void *ahead_thread(void *arg) {
    (void)arg;
    host_thread_init();                          /* (off the game's main core) */
    for (;;) {
        pthread_mutex_lock(&ahead_lock);
        while (ahead_head == ahead_tail) pthread_cond_wait(&ahead_cond, &ahead_lock);
        Program p = ahead_queue[ahead_tail++ % AHEAD_MAX];
        pthread_mutex_unlock(&ahead_lock);
        double t0 = compile_clock();
        if (p.stages >> STAGE_COMPUTE & 1) {          /* (its pipeline too: it needs nothing else, and the driver took
                                                        *  up to 75 ms for one, on the main thread at its first dispatch) */
            HostShader *cs = make_shader(p.code[STAGE_COMPUTE], p.control[STAGE_COMPUTE], SHADER_COMPUTE, 0, 1);
            if (cs->module) {
                double t1 = compile_clock();
                cs->compute = make_compute_pipeline(cs->module);
                compiled(t1);
            }
            ahead_finish(cs);
        } else if ((p.stages >> STAGE_VERTEX & 1) && (p.stages >> STAGE_FRAGMENT & 1)) {
            HostShader *vs = make_shader(p.code[STAGE_VERTEX], p.control[STAGE_VERTEX], SHADER_VERTEX, 0, 1);
            HostShader *fs = make_shader(p.code[STAGE_FRAGMENT], p.control[STAGE_FRAGMENT], SHADER_FRAGMENT, 0, 1);
            uint32_t missing = fs->info.inputs & ~vs->info.outputs;   /* (as draw() asks for it) */
            HostShader *variant = vs->module && fs->module && missing
                                ? make_shader(p.code[STAGE_VERTEX], p.control[STAGE_VERTEX], SHADER_VERTEX, missing, 1) : NULL;
            warm_up(variant ? variant : vs, fs);     /* (before they are handed over: then they may be freed) */
            if (variant) ahead_finish(variant);
            ahead_finish(vs);
            ahead_finish(fs);
        }
        pthread_mutex_lock(&ahead_lock);
        ahead_ms += compile_clock() - t0;
        pthread_mutex_unlock(&ahead_lock);
    }
    return NULL;
}

static void start_ahead_thread(void) {               /* (LAA_AHEAD_THREADS=n, default 2: a scene's programs come all at
                                                        *  once while it loads, ~45 ms each when new) */
    int n = getenv("LAA_AHEAD_THREADS") ? atoi(getenv("LAA_AHEAD_THREADS")) : 2;
    for (int i = 0; i < n || i == 0; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, ahead_thread, NULL) == 0) pthread_detach(t);
    }
}

void render_program_made(const Program *p) {
    static int off = -1;
    if (off < 0) off = getenv("LAA_NO_SHADERS_AHEAD") || getenv("LAA_DEBUG_VS") || getenv("LAA_DEBUG_FS");
    if (off) return;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static int started;                              /* (pthread_once on every call cost ~0.5%) */
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) {
        pthread_once(&once, start_ahead_thread);
        __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
    }
    /* (the game sets up several programs with the same shaders: ~6% of them; translated and warmed up once) */
    uint64_t id = 0;
    for (int i = 0; i <= STAGE_COMPUTE; i++)
        if (p->stages >> i & 1) id = (id ^ p->code[i]) * 0x100000001B3ull;
    id |= 1;
    static uint64_t queued_ids[8192];
    pthread_mutex_lock(&ahead_lock);
    unsigned h = (unsigned)(id >> 51), n = 0;
    while (queued_ids[h] && queued_ids[h] != id && ++n < 8192) h = (h + 1) % 8192;
    if (queued_ids[h] == id) { pthread_mutex_unlock(&ahead_lock); return; }
    if (n < 8192) queued_ids[h] = id;
    if (ahead_head - ahead_tail < AHEAD_MAX) ahead_queue[ahead_head++ % AHEAD_MAX] = *p;
    for (int i = 0; i <= STAGE_COMPUTE; i++) if (p->stages >> i & 1) trace_ahead(p->code[i], 0);
    pthread_cond_signal(&ahead_cond);
    pthread_mutex_unlock(&ahead_lock);
}

static void pipelines_ahead(void);

void render_adopt_shaders(void) {
    if (!__atomic_load_n(&ahead_done, __ATOMIC_RELAXED)) return;   /* (usually: nothing new) */
    pthread_mutex_lock(&ahead_lock);
    HostShader *list = ahead_done;
    ahead_done = NULL;
    render_compile_ms += ahead_ms;
    ahead_ms = 0;
    pthread_mutex_unlock(&ahead_lock);
    while (list) {
        HostShader *s = list;
        list = s->next;
        if (find_shader(s->code, s->stage, s->extra_outputs) || !s->module) { free_shader(s); continue; }
        unsigned b = shader_bucket(s->code);
        s->next = shader_buckets[b];
        shader_buckets[b] = s;
    }
    pipelines_ahead();
}

/* ================================================================ layouts */

static VkDescriptorSetLayout set_layout, wide_set_layout;
static VkPipelineLayout pipeline_layout, wide_layout;

static VkDescriptorSetLayout compute_set_layout;
static VkPipelineLayout compute_layout;

/* A set layout for some stages: per stage, 18 uniform buffers (fewer if the GPU allows fewer) and `textures` textures */
static void make_layout(const int *stages, int nstages, uint32_t textures, VkDescriptorSetLayout *set, VkPipelineLayout *layout) {
    VkDescriptorSetLayoutBinding b[2 * (18 + SHADER_MAX_TEXTURES)];
    uint32_t n = 0;
    for (int s = 0; s < nstages; s++) {
        VkShaderStageFlags flag = stages[s] == SHADER_VERTEX ? VK_SHADER_STAGE_VERTEX_BIT
                                : stages[s] == SHADER_COMPUTE ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        uint32_t base = (uint32_t)stages[s] * SHADER_STAGE_BINDINGS;
        for (uint32_t i = 0; i < vk.stage_cbufs; i++)    /* (dynamic: the offset comes at bind time) */
            b[n++] = (VkDescriptorSetLayoutBinding){ base + SHADER_CBUF_BINDING + i,
                i < vk.dynamic_cbufs ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, flag, NULL };
        for (uint32_t i = 0; i < textures; i++)
            b[n++] = (VkDescriptorSetLayoutBinding){ base + SHADER_TEXTURE_BINDING + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, flag, NULL };
    }
    VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .bindingCount = n, .pBindings = b };
    VK_CHECK(vkCreateDescriptorSetLayout(vk.device, &li, NULL, set));
    VkPipelineLayoutCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 1, .pSetLayouts = set };
    VK_CHECK(vkCreatePipelineLayout(vk.device, &pi, NULL, layout));
}

/* graphics: one layout for everything (vertex and fragment), and a wide one for the few pairs with a shader that uses more
 * than RENDER_LAYOUT_TEXTURES textures (in Animal Village's cave: 18; before 2026-12-22 it wasn't drawn) */
static void make_layouts(void) {
    static const int graphics[2] = { SHADER_VERTEX, SHADER_FRAGMENT }, compute[1] = { SHADER_COMPUTE };
    make_layout(graphics, 2, RENDER_LAYOUT_TEXTURES, &set_layout, &pipeline_layout);
    if (wide_textures() > RENDER_LAYOUT_TEXTURES) make_layout(graphics, 2, wide_textures(), &wide_set_layout, &wide_layout);
    make_layout(compute, 1, RENDER_LAYOUT_TEXTURES, &compute_set_layout, &compute_layout);
}

static pthread_once_t layouts_once = PTHREAD_ONCE_INIT;   /* (the translating thread may be first) */
VkDescriptorSetLayout render_set_layout(int wide) { pthread_once(&layouts_once, make_layouts); return wide ? wide_set_layout : set_layout; }
VkPipelineLayout render_pipeline_layout(int wide) { pthread_once(&layouts_once, make_layouts); return wide ? wide_layout : pipeline_layout; }
VkDescriptorSetLayout render_compute_set_layout(void) { pthread_once(&layouts_once, make_layouts); return compute_set_layout; }
VkPipelineLayout render_compute_layout(void) { pthread_once(&layouts_once, make_layouts); return compute_layout; }

/* A compute shader's pipeline: depends on nothing but the shader. Usually made ahead, on the translating thread;
 * here when the first dispatch came first. */
static VkPipeline make_compute_pipeline(VkShaderModule module) {
    VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" },
        .layout = render_compute_layout() };
    VkPipeline p = VK_NULL_HANDLE;
    VK_CHECK(vkCreateComputePipelines(vk.device, vk.pipeline_cache, 1, &ci, NULL, &p));
    return p;
}

VkPipeline render_compute_pipeline(HostShader *cs) {
    if (cs->compute || !cs->module) return cs->compute;
    double t0 = compile_clock();
    cs->compute = make_compute_pipeline(cs->module);
    compiled(t0);
    render_compile_ms += compile_clock() - t0;
    render_hitch.create_ms += compile_clock() - t0;
    render_hitch.creates++;
    render_compiles++;
    return cs->compute;
}

/* ================================================================ NVN enums -> Vulkan */

static VkPrimitiveTopology topology(uint32_t mode) {
    switch (mode) {
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case 10: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case 11: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    case 12: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    case 13: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    case 14: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;          /* (quads etc. need converting: later) */
}

static VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 16: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 17: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 18: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 19: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 97: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 98: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 99: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 100: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}

static VkBlendOp blend_op(uint32_t e) {
    static const VkBlendOp ops[6] = { VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT,
                                      VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
    return e < 6 ? ops[e] : VK_BLEND_OP_ADD;
}

/* NVN compare functions are NEVER = 1 ... ALWAYS = 8; Vulkan's are the same order from 0 */
VkCompareOp render_compare_op(uint32_t f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }

static VkStencilOp stencil_op(uint32_t o) {
    static const VkStencilOp ops[9] = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
        VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
        VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP };
    return o < 9 ? ops[o] : VK_STENCIL_OP_KEEP;
}

/* Vertex attribute formats: the color ones, plus NVN's "integer read as float" ones */
static VkFormat vertex_format(uint32_t f) {
    static const VkFormat scaled[] = {
        [0x51] = VK_FORMAT_R8_USCALED, [0x52] = VK_FORMAT_R8_SSCALED, [0x53] = VK_FORMAT_R16_USCALED,
        [0x54] = VK_FORMAT_R16_SSCALED, [0x57] = VK_FORMAT_R8G8_USCALED, [0x58] = VK_FORMAT_R8G8_SSCALED,
        [0x59] = VK_FORMAT_R16G16_USCALED, [0x5A] = VK_FORMAT_R16G16_SSCALED, [0x5D] = VK_FORMAT_R8G8B8_USCALED,
        [0x5E] = VK_FORMAT_R8G8B8_SSCALED, [0x5F] = VK_FORMAT_R16G16B16_USCALED, [0x60] = VK_FORMAT_R16G16B16_SSCALED,
        [0x63] = VK_FORMAT_R8G8B8A8_USCALED, [0x64] = VK_FORMAT_R8G8B8A8_SSCALED,
        [0x65] = VK_FORMAT_R16G16B16A16_USCALED, [0x66] = VK_FORMAT_R16G16B16A16_SSCALED,
        [0x69] = VK_FORMAT_A2B10G10R10_SNORM_PACK32, [0x6B] = VK_FORMAT_A2B10G10R10_USCALED_PACK32,
        [0x6C] = VK_FORMAT_A2B10G10R10_SSCALED_PACK32,
    };
    static const VkFormat rgb[] = {          /* 3-component formats (not textures, so not in image.c) */
        [0x19] = VK_FORMAT_R8G8B8_UNORM, [0x1A] = VK_FORMAT_R8G8B8_SNORM, [0x1B] = VK_FORMAT_R8G8B8_UINT,
        [0x1C] = VK_FORMAT_R8G8B8_SINT, [0x1D] = VK_FORMAT_R16G16B16_SFLOAT, [0x1E] = VK_FORMAT_R16G16B16_UNORM,
        [0x1F] = VK_FORMAT_R16G16B16_SNORM, [0x20] = VK_FORMAT_R16G16B16_UINT, [0x21] = VK_FORMAT_R16G16B16_SINT,
        [0x22] = VK_FORMAT_R32G32B32_SFLOAT, [0x23] = VK_FORMAT_R32G32B32_UINT, [0x24] = VK_FORMAT_R32G32B32_SINT,
    };
    if (f < sizeof scaled / sizeof *scaled && scaled[f]) return scaled[f];
    if (f < sizeof rgb / sizeof *rgb && rgb[f]) return rgb[f];
    return render_vk_format(f);
}

/* Is this vertex attribute format whole numbers without a sign, given to the shader as they are (e.g. bone numbers)? */
int render_vertex_is_uint(uint32_t nvn_format) {
    switch (vertex_format(nvn_format)) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R16G16B16_UINT:
    case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32: return 1;
    default: return 0;
    }
}

/* ================================================================ pipelines */

typedef struct Pipeline {
    struct Pipeline *next;
    PipelineKey key;
    VkPipeline pipeline;
    int ready;                       /* (atomic) compiled, or failed: pipeline is final */
    int started;                     /* (atomic) a compile thread took it */
    int remembered;                  /* made from pipeline_keys.bin: not saved again */
    int next_urgent;                 /* (main thread) moved to the draws' queue */
    int waited;                      /* (main thread) a draw waited the whole budget for it: no more waits */
    double queued_at, started_at;    /* (LAA_HITCH_LOG) */
} Pipeline;

#define PIPELINE_BUCKETS 1024
static Pipeline *pipeline_buckets[PIPELINE_BUCKETS];

static uint32_t hash(const void *p, size_t n) {   /* (8 bytes a step: one a step was 2.5% of the main thread) */
    const uint8_t *b = p;
    uint64_t h = 0xCBF29CE484222325ull, w;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { memcpy(&w, b + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return (uint32_t)(h ^ h >> 32);
}

/* LAA_PIPE_STATS=fs,fs (hex) or all: the driver's statistics of pipelines with those fragment shaders (registers,
 * values pushed out to memory, private memory: beach freeze test) */
static int pipe_stats_wanted(uint64_t fs) {
    const char *list = getenv("LAA_PIPE_STATS");
    if (!vk.pipe_stats || !list) return 0;
    if (!strcmp(list, "all")) return 1;
    for (const char *s = list; *s; ) {
        char *end;
        if (strtoull(s, &end, 16) == fs) return 1;
        if (end == s) break;
        s = *end == ',' ? end + 1 : end;
    }
    return 0;
}

static void log_pipe_stats(VkPipeline p, uint64_t vs, uint64_t fs) {
    PFN_vkGetPipelineExecutablePropertiesKHR props_fn = (PFN_vkGetPipelineExecutablePropertiesKHR)
        vkGetDeviceProcAddr(vk.device, "vkGetPipelineExecutablePropertiesKHR");
    PFN_vkGetPipelineExecutableStatisticsKHR stats_fn = (PFN_vkGetPipelineExecutableStatisticsKHR)
        vkGetDeviceProcAddr(vk.device, "vkGetPipelineExecutableStatisticsKHR");
    if (!props_fn || !stats_fn) return;
    VkPipelineInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p };
    VkPipelineExecutablePropertiesKHR ex[4];
    uint32_t nex = 4;
    for (uint32_t i = 0; i < nex; i++) ex[i] = (VkPipelineExecutablePropertiesKHR){ .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
    if (props_fn(vk.device, &pi, &nex, ex) < 0) return;
    for (uint32_t e = 0; e < nex; e++) {
        VkPipelineExecutableInfoKHR ei = { .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = e };
        VkPipelineExecutableStatisticKHR st[48];
        uint32_t nst = 48;
        for (uint32_t i = 0; i < nst; i++) st[i] = (VkPipelineExecutableStatisticKHR){ .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
        if (stats_fn(vk.device, &ei, &nst, st) < 0) continue;
        char line[2048];
        int n = snprintf(line, sizeof line, "render: stats vs %#llx fs %#llx %s (subgroup %u):", (unsigned long long)vs,
                         (unsigned long long)fs, ex[e].name, ex[e].subgroupSize);
        for (uint32_t i = 0; i < nst && n < (int)sizeof line - 80; i++) {
            const VkPipelineExecutableStatisticKHR *s = &st[i];
            if (s->format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR) n += snprintf(line + n, sizeof line - n, " %s=%u", s->name, s->value.b32);
            else if (s->format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR) n += snprintf(line + n, sizeof line - n, " %s=%lld", s->name, (long long)s->value.i64);
            else if (s->format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR) n += snprintf(line + n, sizeof line - n, " %s=%llu", s->name, (unsigned long long)s->value.u64);
            else n += snprintf(line + n, sizeof line - n, " %s=%g", s->name, s->value.f64);
        }
        fprintf(stderr, "%s\n", line);
    }
}

static VkPipeline create(const PipelineKey *k) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = k->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = k->fs, .pName = "main" },
    };

    /* vertex input: only the attributes the vertex shader reads */
    VkVertexInputAttributeDescription attrs[16];
    VkVertexInputBindingDescription binds[16];
    uint32_t nattrs = 0, nbinds = 0, stream_used = 0;
    for (uint32_t i = 0; i < k->nattribs; i++) {
        if (!(k->vs_inputs >> i & 1) || !k->attr[i].format) continue;
        VkFormat f = vertex_format(k->attr[i].format);
        if (f == VK_FORMAT_UNDEFINED) { fprintf(stderr, "render: vertex format %#x\n", k->attr[i].format); continue; }
        attrs[nattrs++] = (VkVertexInputAttributeDescription){ i, k->attr[i].stream, f, k->attr[i].offset };
        stream_used |= 1u << k->attr[i].stream;
    }
    for (uint32_t s = 0; s < 16; s++)
        if (stream_used >> s & 1)
            binds[nbinds++] = (VkVertexInputBindingDescription){ s, k->stream[s].stride,
                k->stream[s].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nbinds, .pVertexBindingDescriptions = binds,
        .vertexAttributeDescriptionCount = nattrs, .pVertexAttributeDescriptions = attrs };
    VkPrimitiveTopology topo = topology(k->topology);
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo,
        .primitiveRestartEnable = k->primitive_restart && (topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
                                  topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    /* cull: NONE, FRONT, BACK, FRONT_AND_BACK. Front face: NVN's CCW is Vulkan's CW (see notes in
     * draw.c: we render with y pointing the other way) */
    static const VkCullModeFlags cull[4] = { VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT,
                                             VK_CULL_MODE_FRONT_AND_BACK };
    static const VkPolygonMode poly[3] = { VK_POLYGON_MODE_POINT, VK_POLYGON_MODE_LINE, VK_POLYGON_MODE_FILL };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = VK_FALSE, .rasterizerDiscardEnable = k->rasterizer_discard,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = cull[k->cull & 3],
        .frontFace = k->front_ccw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .depthBiasEnable = k->depth_bias, .lineWidth = 1.0f };
    (void)poly;
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT, .alphaToCoverageEnable = k->alpha_to_coverage };
    VkStencilOpState front = { stencil_op(k->stencil_ops[0] & 0xF), stencil_op(k->stencil_ops[0] >> 8 & 0xF),
                               stencil_op(k->stencil_ops[0] >> 4 & 0xF), render_compare_op(k->stencil_func[0]), 0, 0, 0 };
    VkStencilOpState back = { stencil_op(k->stencil_ops[1] & 0xF), stencil_op(k->stencil_ops[1] >> 8 & 0xF),
                              stencil_op(k->stencil_ops[1] >> 4 & 0xF), render_compare_op(k->stencil_func[1]), 0, 0, 0 };
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = k->depth_test, .depthWriteEnable = k->depth_write,
        .depthCompareOp = render_compare_op(k->depth_func), .stencilTestEnable = k->stencil_test,
        .front = front, .back = back };
    VkPipelineColorBlendAttachmentState att[8];
    for (uint32_t i = 0; i < k->ncolor; i++) {
        const BlendKey *b = &k->blend[i];
        att[i] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = k->blend_enable >> i & 1,
            .srcColorBlendFactor = blend_factor(b->src_color), .dstColorBlendFactor = blend_factor(b->dst_color),
            .colorBlendOp = blend_op(b->eq_color),
            .srcAlphaBlendFactor = blend_factor(b->src_alpha), .dstAlphaBlendFactor = blend_factor(b->dst_alpha),
            .alphaBlendOp = blend_op(b->eq_alpha),
            .colorWriteMask = k->channel_mask >> (4 * i) & 0xF,
        };
    }
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .logicOpEnable = k->logic_op != 3 && k->logic_op < 16, .logicOp = (VkLogicOp)(k->logic_op & 15),
        .attachmentCount = k->ncolor, .pAttachments = att };
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                             VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                             VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_LINE_WIDTH };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = sizeof dyn / sizeof *dyn, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = k->ncolor, .pColorAttachmentFormats = k->color_format,
        .depthAttachmentFormat = (render_aspects(k->depth_format) & VK_IMAGE_ASPECT_DEPTH_BIT) ? k->depth_format : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = (render_aspects(k->depth_format) & VK_IMAGE_ASPECT_STENCIL_BIT) ? k->depth_format : VK_FORMAT_UNDEFINED };
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
        .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = render_pipeline_layout(is_wide(k->vs) || is_wide(k->fs)) };
    if (render_pass_objects()) {                     /* (draw.c begins passes with render pass objects) */
        ci.pNext = NULL;
        ci.renderPass = render_compatible_pass(k->ncolor, k->color_format, k->depth_format);
    }
    if (render_tracing())
        fprintf(stderr, "render: pipeline vs %#llx fs %#llx, %u attributes, %u targets\n",
                (unsigned long long)k->vs_code, (unsigned long long)k->fs_code, nattrs, k->ncolor);
    if (render_tracing())
        fprintf(stderr, "render:   topo %u blend %#x logic %u mask %#x depth %u/%u/%u stencil %u cull %u ccw %u fmt %d/%d bl %u,%u,%u,%u,%u,%u\n",
                k->topology, k->blend_enable, k->logic_op, k->channel_mask, k->depth_test, k->depth_write, k->depth_func,
                k->stencil_test, k->cull, k->front_ccw, k->color_format[0], k->depth_format, k->blend[0].src_color,
                k->blend[0].dst_color, k->blend[0].src_alpha, k->blend[0].dst_alpha, k->blend[0].eq_color, k->blend[0].eq_alpha);
    if (render_tracing())
        for (uint32_t i = 0; i < nattrs; i++)
            fprintf(stderr, "render:   attribute %u: format %d (nvn %#x) stream %u offset %u, stride %u; color format %d\n",
                    attrs[i].location, attrs[i].format, k->attr[attrs[i].location].format, attrs[i].binding,
                    attrs[i].offset, k->stream[attrs[i].binding].stride, k->color_format[0]);
    int stats = pipe_stats_wanted(k->fs_code);
    if (stats) ci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkPipeline p;
    static int hitch_log = -1;
    if (hitch_log < 0) hitch_log = getenv("LAA_HITCH_LOG") != NULL;
    double t0 = hitch_log ? compile_clock() : 0;
    VkResult r = vkCreateGraphicsPipelines(vk.device, vk.pipeline_cache, 1, &ci, NULL, &p);
    if (hitch_log) {                 /* (each pipeline's time; were its shaders in one made before?) */
        static uint64_t seen[4096][2];
        static int nseen;
        static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
        int vs_seen = 0, fs_seen = 0;
        pthread_mutex_lock(&seen_lock);
        for (int i = 0; i < nseen; i++) { vs_seen |= seen[i][0] == k->vs_code; fs_seen |= seen[i][1] == k->fs_code; }
        if (nseen < 4096) { seen[nseen][0] = k->vs_code; seen[nseen][1] = k->fs_code; nseen++; }
        pthread_mutex_unlock(&seen_lock);
        fprintf(stderr, "pipeline: vs %#llx fs %#llx %.1f ms, shaders seen before: vs %d fs %d%s\n", (unsigned long long)k->vs_code,
                (unsigned long long)k->fs_code, compile_clock() - t0, vs_seen, fs_seen, warming ? " (warm-up)" : "");
    }
    if (r != VK_SUCCESS) {           /* the driver refused it: its draws are skipped (counted as "other") */
        fprintf(stderr, "render: pipeline vs %#llx fs %#llx: vkCreateGraphicsPipelines %s\n",
                (unsigned long long)k->vs_code, (unsigned long long)k->fs_code, vk_result_name(r));
        return VK_NULL_HANDLE;
    }
    if (stats) log_pipe_stats(p, k->vs_code, k->fs_code);
    mark_compiled(k->vs_code, k->vs_extra);
    mark_compiled(k->fs_code, 0);
    return p;
}

/* New pipelines are compiled by background threads: the driver takes several ms for one, and
 * walking into a new part of the village needed dozens (frames of 100+ ms). A draw whose pipeline
 * isn't ready waits for it while the frame's budget lasts (COMPILE_WAIT_MS: frames have that much
 * to spare now; with the pipeline cache a compile takes ~1 ms; only for pipelines that can be ready that soon:
 * remembered ones, or ones whose shaders were compiled already). Beyond it the draw is skipped, the
 * object appearing a frame or two late: skipping all of them made the world pop in after the HUD
 * when a save loaded. LAA_SYNC_PIPELINES=1: compile right away (screenshots that must show all). */
#define COMPILE_WAIT_MS 6.0
static double frame_wait_ms;                     /* waited for compiles this frame */
static uint64_t wait_frame;
#define COMPILE_THREADS 4
#define COMPILE_QUEUE 1024
static Pipeline *compile_queue[COMPILE_QUEUE];     /* for draws: first */
static unsigned compile_head, compile_tail;
static Pipeline *ahead_pipes[COMPILE_QUEUE];       /* remembered ones, made ahead (render_adopt_shaders) */
static unsigned ahead_pipe_head, ahead_pipe_tail;
static pthread_mutex_t compile_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t compile_cond = PTHREAD_COND_INITIALIZER;
static double async_compile_ms;                  /* (render_stats adds these to the main thread's) */
static unsigned async_compiles;

static void remember(const PipelineKey *k);

/* When a compile last missed the driver's cache (took long): the shader compilation overlay shows for a second
 * after it (render.c; Show Shader Compilation) */
#define SLOW_COMPILE_MS 4.0
static int64_t slow_compile_at;                  /* (CLOCK_MONOTONIC ms) */

int64_t render_last_slow_compile(void) { return __atomic_load_n(&slow_compile_at, __ATOMIC_RELAXED); }

static void compiled(double t0) {
    double t = compile_clock();
    if (t - t0 > SLOW_COMPILE_MS) __atomic_store_n(&slow_compile_at, (int64_t)t, __ATOMIC_RELAXED);
}

static void *compile_thread(void *arg) {
    host_thread_init();                          /* (off the game's main core) */
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&compile_lock);
        while (compile_head == compile_tail && ahead_pipe_head == ahead_pipe_tail) pthread_cond_wait(&compile_cond, &compile_lock);
        Pipeline *p = compile_head != compile_tail ? compile_queue[compile_tail++ % COMPILE_QUEUE]
                                                   : ahead_pipes[ahead_pipe_tail++ % COMPILE_QUEUE];
        pthread_mutex_unlock(&compile_lock);
        if (__atomic_exchange_n(&p->started, 1, __ATOMIC_ACQ_REL)) continue;   /* (in both queues: done once) */
        double t0 = compile_clock();
        p->started_at = t0;
        VkPipeline v = create(&p->key);
        compiled(t0);
        pthread_mutex_lock(&compile_lock);
        async_compile_ms += compile_clock() - t0;
        async_compiles++;
        pthread_mutex_unlock(&compile_lock);
        if (v && !p->remembered) remember(&p->key);
        p->pipeline = v;
        __atomic_store_n(&p->ready, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

void render_hitch_frame(uint64_t frame, double ms_apart) {
    RenderHitch *h = &render_hitch;
    if (ms_apart > 20 || h->translates || h->creates || h->wait_ms > 0.5 || h->not_ready) {
        pthread_mutex_lock(&compile_lock);
        unsigned queued = compile_head - compile_tail, ahead = ahead_pipe_head - ahead_pipe_tail;
        pthread_mutex_unlock(&compile_lock);
        fprintf(stderr, "hitch: frame %llu %.1f ms apart: translated %u (%.1f ms), made %u (%.1f ms), waited %.1f ms, "
                "%u draws skipped; queued %u + %u ahead\n", (unsigned long long)frame, ms_apart, h->translates,
                h->translate_ms, h->creates, h->create_ms, h->wait_ms, h->not_ready, queued, ahead);
    }
    memset(h, 0, sizeof *h);
}

void render_collect_compile_stats(void) {         /* (render_stats: once in a while, main thread) */
    pthread_mutex_lock(&compile_lock);
    render_compile_ms += async_compile_ms;
    render_compiles += async_compiles;
    async_compile_ms = 0;
    async_compiles = 0;
    pthread_mutex_unlock(&compile_lock);
    pthread_mutex_lock(&ahead_lock);
    if (warmups) fprintf(stderr, "render: %u pipelines made to warm up shaders, %.0f ms (on the translating threads)\n",
                         warmups, warmup_ms);
    warmups = 0;
    warmup_ms = 0;
    pthread_mutex_unlock(&ahead_lock);
}

static int sync_pipelines = -1;

static void start_compile_threads(void) {        /* (main thread) */
    if (sync_pipelines >= 0) return;
    /* (on a CPU renderer too: it keeps no compiled code between runs, so every run would start cold and skip
     * draws while compiles run: things popping in; it is slow anyway) */
    sync_pipelines = getenv("LAA_SYNC_PIPELINES") != NULL || vk.cpu_renderer;
    render_pipeline_layout(0);                   /* (made before any thread can use it) */
    int threads = getenv("LAA_COMPILE_THREADS") ? atoi(getenv("LAA_COMPILE_THREADS")) : COMPILE_THREADS;
    for (int i = 0; !sync_pipelines && i < threads; i++) {
        pthread_t t;
        pthread_create(&t, NULL, compile_thread, NULL);
        pthread_detach(t);
    }
}

/* Shaders the driver has compiled (in a pipeline made from them: a warm-up or a draw's, this run or, from the
 * remembered pipelines, an earlier one: the pipeline cache has them): a new pipeline of those takes it ~0.2 ms, one
 * with another shader ~45 ms. A draw waits only for the first kind; waiting for the other only missed a frame
 * before skipping the draw anyway. By game address (+ a vertex variant's added outputs), as remembered keys. */
#define COMPILED_SLOTS 16384
static uint64_t compiled_modules[COMPILED_SLOTS];
static pthread_mutex_t compiled_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t compiled_id(uint64_t code, uint32_t extra) { return (code ^ (uint64_t)extra << 40) | 1; }

static void mark_compiled(uint64_t code, uint32_t extra) {   /* (any thread) */
    uint64_t m = compiled_id(code, extra);
    pthread_mutex_lock(&compiled_lock);
    for (unsigned i = (unsigned)(m * 0x9E3779B97F4A7C15ull >> 50), n = 0; n < COMPILED_SLOTS; i = (i + 1) % COMPILED_SLOTS, n++) {
        if (compiled_modules[i] == m) break;
        if (!compiled_modules[i]) { compiled_modules[i] = m; break; }
    }
    pthread_mutex_unlock(&compiled_lock);
}

static int is_compiled(uint64_t code, uint32_t extra) {
    uint64_t m = compiled_id(code, extra);
    int found = 0;
    pthread_mutex_lock(&compiled_lock);
    for (unsigned i = (unsigned)(m * 0x9E3779B97F4A7C15ull >> 50), n = 0; n < COMPILED_SLOTS; i = (i + 1) % COMPILED_SLOTS, n++) {
        if (compiled_modules[i] == m) { found = 1; break; }
        if (!compiled_modules[i]) break;
    }
    pthread_mutex_unlock(&compiled_lock);
    return found;
}

VkPipeline render_pipeline(const PipelineKey *k) {
    start_compile_threads();
    int sync = sync_pipelines;
    unsigned b = hash(k, sizeof *k) & (PIPELINE_BUCKETS - 1);
    if (nvn_frame_count() != wait_frame) { wait_frame = nvn_frame_count(); frame_wait_ms = 0; }
    for (Pipeline *p = pipeline_buckets[b]; p; p = p->next)
        if (memcmp(&p->key, k, sizeof *k) == 0) {
            if (__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE)) return p->pipeline;
            if (sync && !__atomic_exchange_n(&p->started, 1, __ATOMIC_ACQ_REL)) {   /* (one made ahead: no threads) */
                double t0 = compile_clock();
                p->pipeline = create(k);
                compiled(t0);
                render_compile_ms += compile_clock() - t0;
                render_hitch.create_ms += compile_clock() - t0;
                render_hitch.creates++;
                render_compiles++;
                if (p->pipeline && !p->remembered) remember(k);
                __atomic_store_n(&p->ready, 1, __ATOMIC_RELEASE);
                return p->pipeline;
            }
            if (!__atomic_load_n(&p->started, __ATOMIC_ACQUIRE) && p->remembered && !p->next_urgent) {
                p->next_urgent = 1;                  /* (still waiting among those made ahead: needed now) */
                pthread_mutex_lock(&compile_lock);
                if (compile_head - compile_tail < COMPILE_QUEUE) compile_queue[compile_head++ % COMPILE_QUEUE] = p;
                pthread_cond_signal(&compile_cond);
                pthread_mutex_unlock(&compile_lock);
            }
            /* (wait while the frame's budget lasts, if it can be made in that time: its shaders were compiled, or it is
             *  a remembered one: in the pipeline cache) */
            static int wait_cold = -1;               /* LAA_WAIT_COLD=1: wait for any (as before) */
            if (wait_cold < 0) wait_cold = getenv("LAA_WAIT_COLD") != NULL;
            double budget = wait_cold || (!p->waited && (p->remembered || (is_compiled(k->vs_code, k->vs_extra) &&
                                                                               is_compiled(k->fs_code, 0))))
                          ? COMPILE_WAIT_MS : 0;
            double t0 = compile_clock();
            while (!__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE) && frame_wait_ms + compile_clock() - t0 < budget) {
                struct timespec ts = { 0, 100000 };
                nanosleep(&ts, NULL);
            }
            double waited = compile_clock() - t0;
            frame_wait_ms += waited;
            render_hitch.wait_ms += waited;
            if (waited > 1.0 && !__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE)) p->waited = 1;   /* (in vain: not again) */
            if (!__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE)) {
                render_hitch.not_ready++;
                if (ahead_tracing > 0) {
                    pthread_mutex_lock(&compile_lock);
                    unsigned q = compile_head - compile_tail, a = ahead_pipe_head - ahead_pipe_tail;
                    pthread_mutex_unlock(&compile_lock);
                    double now = compile_clock();
                    fprintf(stderr, "hitch: pipeline fs %#llx not ready: %s, queued %.1f ms ago%s%s, budget %.1f, queues %u + %u ahead\n",
                            (unsigned long long)k->fs_code, p->remembered ? "remembered" : "new",
                            p->queued_at ? now - p->queued_at : -1.0,
                            __atomic_load_n(&p->started, __ATOMIC_ACQUIRE) ? ", started" : ", not started",
                            "", budget, q, a);
                    if (__atomic_load_n(&p->started, __ATOMIC_ACQUIRE) && p->started_at)
                        fprintf(stderr, "hitch:   (started %.1f ms ago)\n", now - p->started_at);
                }
            }
            return __atomic_load_n(&p->ready, __ATOMIC_ACQUIRE) ? p->pipeline : VK_NULL_HANDLE;
        }
    Pipeline *p = calloc(1, sizeof *p);
    p->key = *k;
    p->next = pipeline_buckets[b];
    pipeline_buckets[b] = p;
    pthread_mutex_lock(&compile_lock);
    int queued = !sync && compile_head - compile_tail < COMPILE_QUEUE;
    if (queued) {
        p->queued_at = compile_clock();
        compile_queue[compile_head++ % COMPILE_QUEUE] = p;
        pthread_cond_signal(&compile_cond);
    }
    pthread_mutex_unlock(&compile_lock);
    if (queued) return render_pipeline(k);           /* (found now: waits within the budget) */
    double t0 = compile_clock();                     /* (synchronous: as asked, or the queue is full) */
    p->started = 1;
    p->pipeline = create(k);
    compiled(t0);
    render_compile_ms += compile_clock() - t0;
    render_hitch.create_ms += compile_clock() - t0;
    render_hitch.creates++;
    render_compiles++;
    if (p->pipeline) remember(k);
    __atomic_store_n(&p->ready, 1, __ATOMIC_RELEASE);
    return p->pipeline;
}

/* ---- remembered pipelines ----
 * Every pipeline made is written down (LAA_CACHE_DIR/pipeline_keys.bin: its PipelineKey, shaders
 * by game address), and on later runs made again AHEAD: as soon as both its shaders are translated
 * (the game sets up a scene's programs while it loads), on the compile threads, after any a draw
 * waits for. Before, the first load of a session made 140 pipelines while the scene showed, and
 * ~260 draws were skipped (things popped in); a second load had them all. The Vulkan pipeline
 * cache keeps the compiled code; this file says what to compile. LAA_NO_PIPELINES_AHEAD=1: off. */
#define KEYS_MAGIC 0x314B504C41414Cull                  /* "LAALPK1" */
static PipelineKey *known;                       /* from the file, not made yet (main thread) */
static int nknown;
static PipelineKey *fresh;                       /* made this run, not written yet */
static int nfresh, fresh_cap;
static pthread_mutex_t fresh_lock = PTHREAD_MUTEX_INITIALIZER;

static void remember(const PipelineKey *k) {
    PipelineKey r = *k;
    r.vs = r.fs = VK_NULL_HANDLE;                    /* (this run's handles) */
    pthread_mutex_lock(&fresh_lock);
    if (nfresh == fresh_cap) {
        fresh_cap = fresh_cap ? fresh_cap * 2 : 256;
        fresh = realloc(fresh, (size_t)fresh_cap * sizeof *fresh);
    }
    fresh[nfresh++] = r;
    pthread_mutex_unlock(&fresh_lock);
}

void render_load_pipeline_keys(const char *path) {
    if (getenv("LAA_NO_PIPELINES_AHEAD")) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint64_t magic = 0;
    uint32_t size = 0;
    if (fread(&magic, 8, 1, f) == 1 && fread(&size, 4, 1, f) == 1 && magic == KEYS_MAGIC && size == sizeof(PipelineKey)) {
        int cap = 0;
        PipelineKey k;
        while (fread(&k, sizeof k, 1, f) == 1) {
            int dup = 0;                             /* (the file may hold one twice: written by two runs) */
            for (int i = nknown - 1; i >= 0 && i >= nknown - 64 && !dup; i--) dup = memcmp(&known[i], &k, sizeof k) == 0;
            if (dup) continue;
            if (nknown == cap) { cap = cap ? cap * 2 : 1024; known = realloc(known, (size_t)cap * sizeof *known); }
            known[nknown++] = k;
            mark_compiled(k.vs_code, k.vs_extra);    /* (the pipeline cache has these shaders compiled) */
            mark_compiled(k.fs_code, 0);
        }
    }
    fclose(f);
    fprintf(stderr, "render: %d pipelines remembered (%s)\n", nknown, path);
}

void render_save_pipeline_keys(const char *path) {   /* (vk.c's cache-saving thread) */
    pthread_mutex_lock(&fresh_lock);
    PipelineKey *list = fresh;
    int n = nfresh;
    fresh = NULL;
    nfresh = fresh_cap = 0;
    pthread_mutex_unlock(&fresh_lock);
    if (!n) return;
    FILE *f = fopen(path, "r+b");
    uint64_t magic = 0;
    uint32_t size = 0;
    if (f && (fread(&magic, 8, 1, f) != 1 || fread(&size, 4, 1, f) != 1 || magic != KEYS_MAGIC || size != sizeof(PipelineKey))) {
        fclose(f);                                   /* (another layout: start again) */
        f = NULL;
    }
    if (!f) {
        f = fopen(path, "wb");
        uint64_t m = KEYS_MAGIC;
        uint32_t sz = sizeof(PipelineKey);
        if (f) { fwrite(&m, 8, 1, f); fwrite(&sz, 4, 1, f); }
    }
    if (f) {
        fseek(f, 0, SEEK_END);
        fwrite(list, sizeof *list, (size_t)n, f);
        fclose(f);
    }
    free(list);
}

/* (render_adopt_shaders, after new shaders) the remembered pipelines whose shaders are there now */
static void pipelines_ahead(void) {
    if (!nknown) return;
    start_compile_threads();
    for (int i = 0; i < nknown;) {
        PipelineKey k = known[i];
        HostShader *vs = find_shader(k.vs_code, SHADER_VERTEX, k.vs_extra), *fs = find_shader(k.fs_code, SHADER_FRAGMENT, 0);
        if (!vs || !fs || !vs->module || !fs->module) { i++; continue; }
        k.vs = vs->module;
        k.fs = fs->module;
        unsigned b = hash(&k, sizeof k) & (PIPELINE_BUCKETS - 1);
        int have = 0;
        for (Pipeline *p = pipeline_buckets[b]; p && !have; p = p->next) have = memcmp(&p->key, &k, sizeof k) == 0;
        if (!have) {
            pthread_mutex_lock(&compile_lock);
            int room = ahead_pipe_head - ahead_pipe_tail < COMPILE_QUEUE;
            pthread_mutex_unlock(&compile_lock);
            if (!room) return;                       /* (next time) */
            Pipeline *p = calloc(1, sizeof *p);
            p->key = k;
            p->remembered = 1;
            p->next = pipeline_buckets[b];
            pipeline_buckets[b] = p;
            pthread_mutex_lock(&compile_lock);
            p->queued_at = compile_clock();
            ahead_pipes[ahead_pipe_head++ % COMPILE_QUEUE] = p;
            pthread_cond_signal(&compile_cond);
            pthread_mutex_unlock(&compile_lock);
        }
        known[i] = known[--nknown];                  /* (done with it) */
    }
}
