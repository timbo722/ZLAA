/*
 * memory.c - NVNmemoryPool and NVNbuffer.
 *
 * A memory pool is a block of the game's own memory that the GPU may use. A buffer is a range
 * inside a pool. Here the GPU uses the same addresses as the game, so "mapping" a pool or buffer
 * (asking where the CPU can reach it) just returns where it already is.
 */
#include "nvn.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t next_debug_id = 1;

/* Every memory pool in use, so the renderer can find which pool an address belongs to: sorted by address, searched
 * by halving (binary search) without a lock (the renderer asks for every block of shader constants of every draw:
 * taking a lock and walking ~110 pools cost ~1.2% of the main thread). When a pool is made or freed (rare), a new copy
 * of the list replaces the old one; old copies are freed RETIRED changes later, long after any search in them ended. */
typedef struct { int n; struct { uint64_t storage, size; } e[]; } PoolList;
static PoolList *pool_list;                          /* (read with an atomic load; changed only while holding pools_lock) */
static pthread_mutex_t pools_lock = PTHREAD_MUTEX_INITIALIZER;
#define RETIRED 16
static PoolList *retired[RETIRED];
static unsigned nretired;

static int pool_index(const PoolList *l, uint64_t storage) {   /* the first pool at or after storage */
    int lo = 0, hi = l ? l->n : 0;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (l->e[mid].storage < storage) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* (with pools_lock held) a copy of the list with `storage` added (add) or removed */
static void pool_publish(uint64_t storage, uint64_t size, int add) {
    PoolList *old = pool_list;
    int n = old ? old->n : 0, i = pool_index(old, storage);
    int had = i < n && old->e[i].storage == storage;
    if (!add && !had) return;
    PoolList *l = malloc(sizeof *l + (size_t)(n + 1) * sizeof l->e[0]);
    if (!l) { fprintf(stderr, "nvn: out of memory\n"); abort(); }
    if (i) memcpy(l->e, old->e, (size_t)i * sizeof l->e[0]);
    int k = i;
    if (add) { l->e[k].storage = storage; l->e[k].size = size; k++; }
    int rest = n - i - (had ? 1 : 0);
    if (rest > 0) memcpy(&l->e[k], &old->e[i + (had ? 1 : 0)], (size_t)rest * sizeof l->e[0]);
    l->n = k + (rest > 0 ? rest : 0);
    __atomic_store_n(&pool_list, l, __ATOMIC_RELEASE);
    free(retired[nretired % RETIRED]);
    retired[nretired++ % RETIRED] = old;
}

static void pool_register(uint64_t storage, uint64_t size) {
    pthread_mutex_lock(&pools_lock);
    pool_publish(storage, size, 1);
    pthread_mutex_unlock(&pools_lock);
}

static void pool_unregister(uint64_t storage) {
    pthread_mutex_lock(&pools_lock);
    pool_publish(storage, 0, 0);
    pthread_mutex_unlock(&pools_lock);
}

int nvn_pool_find(uint64_t address, uint64_t *storage, uint64_t *size) {
    const PoolList *l = __atomic_load_n(&pool_list, __ATOMIC_ACQUIRE);
    if (!l) return 0;
    int i = pool_index(l, address + 1) - 1;          /* (the last pool starting at or before address) */
    if (i >= 0 && address - l->e[i].storage < l->e[i].size) {
        *storage = l->e[i].storage;
        *size = l->e[i].size;
        return 1;
    }
    for (int k = 0; k < l->n; k++)                   /* (not there: overlapping pools, if a game makes them) */
        if (address - l->e[k].storage < l->e[k].size) {
            *storage = l->e[k].storage;
            *size = l->e[k].size;
            return 1;
        }
    return 0;
}

/* ---- memory pool ---- */

#define MPB ((MemoryPoolBuilder *)gptr(ARG(0)))
static void nvnMemoryPoolBuilderSetDevice(CPU *c)   { MPB->device = ARG(1); }
static void nvnMemoryPoolBuilderSetDefaults(CPU *c) {
    uint64_t device = MPB->device;
    /* the usual flags: the CPU doesn't cache it, the GPU does */
    *MPB = (MemoryPoolBuilder){ .device = device, .flags = 0x9 };
}
static void nvnMemoryPoolBuilderSetFlags(CPU *c)    { MPB->flags = (uint32_t)ARG(1); }
static void nvnMemoryPoolBuilderSetStorage(CPU *c)  { MPB->storage = ARG(1); MPB->size = ARG(2); }
static void nvnMemoryPoolBuilderGetDevice(CPU *c)   { RET(MPB->device); }
static void nvnMemoryPoolBuilderGetFlags(CPU *c)    { RET(MPB->flags); }
static void nvnMemoryPoolBuilderGetMemory(CPU *c)   { RET(MPB->storage); }
static void nvnMemoryPoolBuilderGetSize(CPU *c)     { RET(MPB->size); }

static void nvnMemoryPoolInitialize(CPU *c) {
    MemoryPoolBuilder *b = gptr(ARG(1));
    *(MemoryPool *)gptr(ARG(0)) = (MemoryPool){ b->storage, b->size, b->flags };
    pool_register(b->storage, b->size);
    nvn_pool_changed(b->storage, b->size, 1);
    RET(1);
}
static void nvnMemoryPoolFinalize(CPU *c) {
    MemoryPool *p = gptr(ARG(0));
    nvn_pool_changed(p->storage, p->size, 0);
    nvn_cmd_pool_gone(p->storage);
    pool_unregister(p->storage);
}
#define MP ((MemoryPool *)gptr(ARG(0)))
static void nvnMemoryPoolMap(CPU *c)              { RET(MP->storage); }
static void nvnMemoryPoolGetBufferAddress(CPU *c) { RET(MP->storage); }
static void nvnMemoryPoolGetSize(CPU *c)          { RET(MP->size); }
static void nvnMemoryPoolGetFlags(CPU *c)         { RET(MP->flags); }

/* ---- buffer ---- */

#define BB ((BufferBuilder *)gptr(ARG(0)))
static void nvnBufferBuilderSetDevice(CPU *c)       { BB->device = ARG(1); }
static void nvnBufferBuilderSetDefaults(CPU *c)     { uint64_t d = BB->device; *BB = (BufferBuilder){ .device = d }; }
/* (builder, pool, offset, size) */
static void nvnBufferBuilderSetStorage(CPU *c)      { BB->pool = ARG(1); BB->offset = ARG(2); BB->size = ARG(3); }
static void nvnBufferBuilderGetDevice(CPU *c)       { RET(BB->device); }
static void nvnBufferBuilderGetMemoryPool(CPU *c)   { RET(BB->pool); }
static void nvnBufferBuilderGetMemoryOffset(CPU *c) { RET(BB->offset); }
static void nvnBufferBuilderGetSize(CPU *c)         { RET(BB->size); }

static void nvnBufferInitialize(CPU *c) {
    BufferBuilder *b = gptr(ARG(1));
    *(Buffer *)gptr(ARG(0)) = (Buffer){ pool_address(b->pool, b->offset), b->pool, b->offset, b->size, next_debug_id++ };
    RET(1);
}
#define BUF ((Buffer *)gptr(ARG(0)))
static void nvnBufferMap(CPU *c)             { RET(BUF->address); }
static void nvnBufferGetAddress(CPU *c)      { RET(BUF->address); }
static void nvnBufferGetMemoryPool(CPU *c)   { RET(BUF->pool); }
static void nvnBufferGetMemoryOffset(CPU *c) { RET(BUF->offset); }
static void nvnBufferGetSize(CPU *c)         { RET(BUF->size); }
static void nvnBufferGetDebugID(CPU *c)      { RET(BUF->debug_id); }

const NvnEntry nvn_memory_functions[] = {
    NVN_ENTRY(nvnMemoryPoolBuilderSetDevice), NVN_ENTRY(nvnMemoryPoolBuilderSetDefaults),
    NVN_ENTRY(nvnMemoryPoolBuilderSetFlags), NVN_ENTRY(nvnMemoryPoolBuilderSetStorage),
    NVN_ENTRY(nvnMemoryPoolBuilderGetDevice), NVN_ENTRY(nvnMemoryPoolBuilderGetFlags),
    NVN_ENTRY(nvnMemoryPoolBuilderGetMemory), NVN_ENTRY(nvnMemoryPoolBuilderGetSize),
    NVN_ENTRY(nvnMemoryPoolInitialize), NVN_ENTRY(nvnMemoryPoolFinalize),
    { "nvnMemoryPoolSetDebugLabel", nvn_nothing },
    NVN_ENTRY(nvnMemoryPoolMap), NVN_ENTRY(nvnMemoryPoolGetBufferAddress),
    NVN_ENTRY(nvnMemoryPoolGetSize), NVN_ENTRY(nvnMemoryPoolGetFlags),
    { "nvnMemoryPoolFlushMappedRange", nvn_nothing }, { "nvnMemoryPoolInvalidateMappedRange", nvn_nothing },
    { "nvnMemoryPoolMapVirtual", nvn_true },

    NVN_ENTRY(nvnBufferBuilderSetDevice), NVN_ENTRY(nvnBufferBuilderSetDefaults), NVN_ENTRY(nvnBufferBuilderSetStorage),
    NVN_ENTRY(nvnBufferBuilderGetDevice), NVN_ENTRY(nvnBufferBuilderGetMemoryPool),
    NVN_ENTRY(nvnBufferBuilderGetMemoryOffset), NVN_ENTRY(nvnBufferBuilderGetSize),
    NVN_ENTRY(nvnBufferInitialize), { "nvnBufferFinalize", nvn_nothing }, { "nvnBufferSetDebugLabel", nvn_nothing },
    NVN_ENTRY(nvnBufferMap), NVN_ENTRY(nvnBufferGetAddress), NVN_ENTRY(nvnBufferGetMemoryPool),
    NVN_ENTRY(nvnBufferGetMemoryOffset), NVN_ENTRY(nvnBufferGetSize), NVN_ENTRY(nvnBufferGetDebugID),
    { "nvnBufferFlushMappedRange", nvn_nothing }, { "nvnBufferInvalidateMappedRange", nvn_nothing },
    { NULL, NULL },
};
