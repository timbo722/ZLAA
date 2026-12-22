/*
 * buffer.c - GPU access to the game's memory pools.
 *
 * The game's vertices, indices and shader constants live in its memory pools, inside the game's
 * memory. Each pool gets one Vulkan buffer covering exactly that memory, so draws read the game's
 * data where it is, with no copies. A game address is then (the pool's buffer, an offset). Two ways:
 *  - importing (VK_EXT_external_memory_host, desktop): Vulkan uses the game's memory pages as they
 *    are. Each pool is imported when a draw first needs it.
 *  - exporting (VK_KHR_external_memory_fd, the Thor): Vulkan allocates the memory and gives us a
 *    file handle for it. When the game creates a pool, we copy the pool's contents into that
 *    memory and put it over the pool's pages, so from then on the game's CPU code and the GPU use
 *    the same pages. (On the Thor the GPU keeps the CPU's caches up to date, and these pages are
 *    as fast for the CPU as ordinary memory: see tools/android/memtest.c.)
 */
#include "render_internal.h"
#include "guest_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define POOL_USAGE (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | \
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | \
                    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | \
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)

typedef struct {
    uint64_t storage, size;
    VkBuffer buffer;
    VkDeviceMemory memory;
} Import;

static Import *imports;
static int nimports, imports_cap;
unsigned render_pool_generation;                     /* changes whenever a pool is added or removed */
unsigned render_pool_removals;                       /* and when one is removed */
static int last_import = -1;                         /* where render_guest_buffer last found its pool (checked first next time) */

static Import *new_import(void) {
    if (nimports == imports_cap) {
        imports_cap = imports_cap ? imports_cap * 2 : 64;
        imports = realloc(imports, (size_t)imports_cap * sizeof *imports);
    }
    return &imports[nimports];
}

static int import_pool(uint64_t storage, uint64_t size, Import *out) {
    void *host = gptr(storage);
    if ((uint64_t)(uintptr_t)host % vk.import_alignment || size % vk.import_alignment) {
        fprintf(stderr, "render: pool %#llx (+%#llx) isn't aligned for import\n", (unsigned long long)storage,
                (unsigned long long)size);
        return -1;
    }
    VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
                              .usage = POOL_USAGE };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &out->buffer));
    VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VK_CHECK(vkGetMemoryHostPointerPropertiesEXT(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                 host, &hp));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, out->buffer, &req);
    VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host };
    VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &imp,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags, .allocationSize = size,
        .memoryTypeIndex = vk_memory_type(hp.memoryTypeBits & req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) };
    VK_CHECK(vkAllocateMemory(vk.device, &mi, NULL, &out->memory));
    VK_CHECK(vkBindBufferMemory(vk.device, out->buffer, out->memory, 0));
    out->storage = storage;
    out->size = size;
    return 0;
}

/* Does exported memory need an allocation of its own for each buffer ("dedicated")? Asked once. */
static int export_dedicated(void) {
    static int known, dedicated;
    if (!known) {
        VkPhysicalDeviceExternalBufferInfo q = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
            .usage = POOL_USAGE, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
        VkExternalBufferProperties p = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
        vkGetPhysicalDeviceExternalBufferProperties(vk.gpu, &q, &p);
        VkExternalMemoryFeatureFlags f = p.externalMemoryProperties.externalMemoryFeatures;
        if (!(f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
            fprintf(stderr, "render: pool memory can't be exported (features %#x)\n", f);
        dedicated = (f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
        known = 1;
    }
    return dedicated;
}

/* Prefer a memory type Vulkan says the CPU can see and keeps up to date; on the Thor every
 * exportable type behaves alike (memtest), so any will do otherwise. */
static uint32_t export_memory_type(uint32_t type_bits) {
    int i = vk_find_memory_type(type_bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return i >= 0 ? (uint32_t)i : (uint32_t)__builtin_ctz(type_bits);
}

/* Vulkan only promises that such memory can be passed between Vulkan drivers, not that the CPU can map the file handle
 * and see what the GPU writes: the Adreno allows it, other drivers may not, and the game's screen would stay black. So
 * try it once at start-up, with a small buffer: the CPU writes the first half, the GPU copies it to the second half,
 * and the CPU must find it there. NULL: it works; else what went wrong. */
const char *render_pool_test(void) {
    enum { SIZE = 0x20000, HALF = SIZE / 2 };
    const char *wrong = NULL;
    void *pages = MAP_FAILED;
    int fd = -1;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vk_lacks("share")) return "test";
    VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = SIZE, .usage = POOL_USAGE };
    if (vkCreateBuffer(vk.device, &bi, NULL, &buffer) != VK_SUCCESS) return "no buffer";
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, buffer, &req);
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buffer };
    VkExportMemoryAllocateInfo ex = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = export_dedicated() ? &ded : NULL, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &ex,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags,
                                .allocationSize = req.size, .memoryTypeIndex = export_memory_type(req.memoryTypeBits) };
    VkMemoryGetFdInfoKHR gi = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    if (vkAllocateMemory(vk.device, &mi, NULL, &memory) != VK_SUCCESS) { wrong = "no exportable memory"; goto done; }
    if (vkBindBufferMemory(vk.device, buffer, memory, 0) != VK_SUCCESS) { wrong = "binding failed"; goto done; }
    gi.memory = memory;
    if (vkGetMemoryFdKHR(vk.device, &gi, &fd) != VK_SUCCESS) { wrong = "no file handle"; goto done; }
    pages = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (pages == MAP_FAILED) { wrong = "the CPU can't map it"; goto done; }
    uint32_t *word = pages;
    for (uint32_t i = 0; i < HALF / 4; i++) { word[i] = i * 0x9E3779B1u + 1; word[HALF / 4 + i] = 0; }
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk.pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VK_CHECK(vkAllocateCommandBuffers(vk.device, &ai, &cmd));
    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(vkBeginCommandBuffer(cmd, &begin));
    VkBufferCopy copy = { 0, HALF, HALF };
    vkCmdCopyBuffer(cmd, buffer, buffer, 1, &copy);
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VK_CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    VK_CHECK(vkQueueSubmit(vk.queue, 1, &si, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(vk.queue));
    if (memcmp(pages, (uint8_t *)pages + HALF, HALF)) {
        /* (nothing is freed: we may have written over the driver's own data, and freeing it then crashed llvmpipe) */
        fprintf(stderr, "render: shared memory test: the two see different contents\n");
        return "the two see different contents";
    }
done:
    if (wrong) fprintf(stderr, "render: shared memory test: %s\n", wrong);
    if (cmd) vkFreeCommandBuffers(vk.device, vk.pool, 1, &cmd);
    if (pages != MAP_FAILED) munmap(pages, SIZE);
    vkDestroyBuffer(vk.device, buffer, NULL);
    if (memory) vkFreeMemory(vk.device, memory, NULL);
    return wrong;
}

/* The pool's Vulkan memory, set up outside the game's memory with the pool's contents copied in (*pages): the slow
 * part, done without the GPU lock (render_pool_prepare); render_pool_created then puts the pages in place. */
static int export_prepare(uint64_t storage, uint64_t size, Import *out, void **pages_out) {
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    if (storage % page || size % page) {
        fprintf(stderr, "render: pool %#llx (+%#llx) isn't in whole host pages\n", (unsigned long long)storage,
                (unsigned long long)size);
        return -1;
    }
    VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
                              .usage = POOL_USAGE };
    VK_CHECK(vkCreateBuffer(vk.device, &bi, NULL, &out->buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk.device, out->buffer, &req);
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = out->buffer };
    VkExportMemoryAllocateInfo ex = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = export_dedicated() ? &ded : NULL, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &ex,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags,
                                .allocationSize = req.size, .memoryTypeIndex = export_memory_type(req.memoryTypeBits) };
    VkResult r = vkAllocateMemory(vk.device, &mi, NULL, &out->memory);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "render: pool %#llx (+%#llx): vkAllocateMemory %s\n", (unsigned long long)storage,
                (unsigned long long)size, vk_result_name(r));
        vkDestroyBuffer(vk.device, out->buffer, NULL);
        return -1;
    }
    VK_CHECK(vkBindBufferMemory(vk.device, out->buffer, out->memory, 0));
    VkMemoryGetFdInfoKHR gi = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = out->memory,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    int fd = -1;
    VK_CHECK(vkGetMemoryFdKHR(vk.device, &gi, &fd));
    /* Put the new memory outside the game's memory and copy the pool's contents in (render_pool_created puts those
     * pages where the pool is). Keeping it there keeps the memory alive; the file handle isn't needed. */
    void *pages = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (pages != MAP_FAILED) {
        memcpy(pages, gptr(storage), size);
        out->storage = storage;
        out->size = size;
        *pages_out = pages;
        return 0;
    }
    perror("render: mmap of exported pool memory");
    vkFreeMemory(vk.device, out->memory, NULL);
    vkDestroyBuffer(vk.device, out->buffer, NULL);
    return -1;
}

/* Pools change on the game's helper threads (parts of the map are loaded and dropped as Link moves) while the main
 * thread records frames holding the GPU lock. Making or dropping a pool's Vulkan memory and copying the pool (up to
 * 258 MB: a 63 ms copy held the lock and held up a frame by 60 ms each time Link went into a house) needs no lock: it
 * is done first (render_pool_prepare, render_pool_copy_out), and only the quick part with the lock held. */
typedef struct { Import im; void *pages; } Prepared;

void *render_pool_prepare(uint64_t storage, uint64_t size) {          /* (no GPU lock) */
    if (!vk.fd_export || !storage || !size) return NULL;
    Prepared *p = malloc(sizeof *p);
    if (p && export_prepare(storage, size, &p->im, &p->pages) == 0) return p;
    free(p);
    return NULL;
}

static void drop_prepared(Prepared *p, uint64_t size) {
    munmap(p->pages, size);
    vkFreeMemory(vk.device, p->im.memory, NULL);
    vkDestroyBuffer(vk.device, p->im.buffer, NULL);
    free(p);
}

void render_pool_created(uint64_t storage, uint64_t size, void *prepared) {   /* (under the GPU lock) */
    Prepared *p = prepared;
    if (!p) return;
    for (int i = 0; i < nimports; i++)
        if (storage < imports[i].storage + imports[i].size && imports[i].storage < storage + size) {
            fprintf(stderr, "render: pool %#llx (+%#llx) overlaps pool %#llx: not shared with the GPU\n",
                    (unsigned long long)storage, (unsigned long long)size, (unsigned long long)imports[i].storage);
            drop_prepared(p, size);
            return;
        }
    if (gmem_place(storage, size, p->pages) != 0) { drop_prepared(p, size); return; }
    *new_import() = p->im;
    nimports++;
    render_pool_generation++;
    free(p);
}

/* A freed pool's buffer and memory, released once the GPU is past the last batch of work that may
 * use them (render_pools_reap). Waiting for the GPU right there (render_flush) took up to a frame
 * while holding the GPU lock: the game frees pools on its helper threads as parts of the map are
 * dropped, and each one held up the main thread's frame (most slow frames while walking). The game
 * only frees a pool its own GPU work is done with (NVN's rule); what may still use it is ours:
 * work recorded, or sent and not yet finished. */
#define GRAVES 256
static struct { VkBuffer buffer; VkDeviceMemory memory; uint64_t serial; } graves[GRAVES];
static int ngraves;

void render_pools_reap(void) {                       /* (with the GPU lock held: once a frame and when pools change) */
    for (int i = 0; i < ngraves;) {
        if (!render_serial_done(graves[i].serial)) { i++; continue; }
        vkDestroyBuffer(vk.device, graves[i].buffer, NULL);
        vkFreeMemory(vk.device, graves[i].memory, NULL);
        graves[i] = graves[--ngraves];
    }
}

static int find_import(uint64_t storage, uint64_t size) {
    for (int i = 0; i < nimports; i++)
        if (imports[i].storage == storage && imports[i].size == size) return i;
    return -1;
}

int render_pool_exported(uint64_t storage, uint64_t size) {           /* (under the GPU lock) */
    return vk.fd_export && find_import(storage, size) >= 0;
}

/* The game keeps its memory and what's in it: a copy in ordinary pages, which take over the game's addresses in
 * render_pool_destroyed (the GPU keeps using the Vulkan memory until it is freed). (No GPU lock: the game only frees
 * a pool nothing of its own uses any more, and the pool stays in our table until then.) */
void *render_pool_copy_out(uint64_t storage, uint64_t size) {
    void *pages = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) { perror("render: mmap"); return NULL; }
    memcpy(pages, gptr(storage), size);
    return pages;
}

void render_pool_destroyed(uint64_t storage, uint64_t size, void *pages) {   /* (under the GPU lock) */
    if (!vk.fd_export || !pages) return;
    render_pools_reap();
    int i = find_import(storage, size);
    if (i < 0 || gmem_place(storage, size, pages) != 0) { munmap(pages, size); return; }
    Import *im = &imports[i];
    static int flush = -1;                           /* LAA_POOL_FLUSH=1: wait for the GPU and free at once, as before */
    if (flush < 0) flush = getenv("LAA_POOL_FLUSH") != NULL;
    if (ngraves == GRAVES || flush) {                /* (many at once: wait, as before) */
        render_flush();
        render_pools_reap();
    }
    graves[ngraves++] = (typeof(graves[0])){ im->buffer, im->memory, render_fence_serial() };
    *im = imports[--nimports];
    last_import = -1;
    render_pool_generation++;
    render_pool_removals++;
}

uint64_t render_guest_device_address(uint64_t address) {
    VkBuffer b;
    VkDeviceSize off;
    if (render_guest_buffer(address, &b, &off) != 0) return 0;
    VkBufferDeviceAddressInfo ai = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b };
    return vkGetBufferDeviceAddress(vk.device, &ai) + off;
}

int render_guest_buffer(uint64_t address, VkBuffer *buffer, VkDeviceSize *offset) {
    if (!(vk.host_import || vk.fd_export) || !address) return -1;
    if (last_import >= 0 && last_import < nimports && address - imports[last_import].storage < imports[last_import].size) {
        *buffer = imports[last_import].buffer;     /* (almost always the same pool as last time: no search, no lock) */
        *offset = address - imports[last_import].storage;
        return 0;
    }
    uint64_t storage, size;
    if (!nvn_pool_find(address, &storage, &size)) return -1;
    for (int i = 0; i < nimports; i++)
        if (imports[i].storage == storage && imports[i].size == size) {
            last_import = i;
            *buffer = imports[i].buffer;
            *offset = address - storage;
            return 0;
        }
    /* exported pools are made when the game creates them (render_pool_created) */
    if (vk.fd_export || import_pool(storage, size, new_import()) != 0) return -1;
    *buffer = imports[nimports].buffer;
    *offset = address - storage;
    nimports++;
    render_pool_generation++;
    return 0;
}
