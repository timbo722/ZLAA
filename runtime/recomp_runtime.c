/*
 * recomp_runtime.c - support code shared by all recompiled programs.
 * Indirect-call lookup and error reporting. SVCs (OS calls) are in svc.c.
 */
#include "recomp_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <pthread.h>
#include <time.h>

const RecompFuncEntry *game_funcs;
uint64_t game_func_count;
const RecompModuleInfo *game_modules;
uint64_t game_module_count;

void recomp_use_game(const RecompFuncEntry *funcs, uint64_t nfuncs, const RecompModuleInfo *mods, uint64_t nmods) {
    game_funcs = funcs, game_func_count = nfuncs;
    game_modules = mods, game_module_count = nmods;
}

/* game_funcs is sorted by address, so binary search it. */
RecompFunc recomp_lookup(uint64_t addr) {
    uint64_t lo = 0, hi = game_func_count;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (game_funcs[mid].addr == addr) return game_funcs[mid].fn;
        if (game_funcs[mid].addr < addr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

RecompFunc (*recomp_override)(uint64_t addr);

/* Indirect calls look the function up in a hash table of all of them (address -> C function),
 * built on first use: one or two probes, where the binary search above takes ~17 through 2 MB
 * of table (indirect calls were 18% of the game's main thread). Replacements (hle_replace) are
 * put in it too; addresses it doesn't have (HLE functions) go to recomp_override. */
#define DISPATCH_BITS 19                     /* 512K slots for ~150K functions */
static struct { uint64_t addr; RecompFunc fn; } *dispatch;
static pthread_once_t dispatch_once = PTHREAD_ONCE_INIT;

static inline uint64_t dispatch_slot(uint64_t addr) { return (addr >> 2) * 0x9E3779B97F4A7C15ull >> (64 - DISPATCH_BITS); }

static void dispatch_put(uint64_t addr, RecompFunc fn) {
    uint64_t k = dispatch_slot(addr);
    while (dispatch[k].addr && dispatch[k].addr != addr) k = (k + 1) & ((1u << DISPATCH_BITS) - 1);
    dispatch[k].fn = fn;
    dispatch[k].addr = addr;
}

static int dispatch_ready;
#define FRONT_BITS 12                       /* (the cache in front of it, see recomp_call_addr) */
static struct front { uint64_t addr, fn, check, pad; } __attribute__((aligned(32))) front[1u << FRONT_BITS];
static int front_off;

static void calls_start(void);

static void dispatch_build(void) {
    front_off = getenv("LAA_NO_CALL_CACHE") != NULL;
    calls_start();
    dispatch = calloc(1u << DISPATCH_BITS, sizeof *dispatch);
    if (!dispatch) { fprintf(stderr, "recomp: out of memory\n"); abort(); }
    for (uint64_t i = 0; i < game_func_count; i++) dispatch_put(game_funcs[i].addr, game_funcs[i].fn);
    __atomic_store_n(&dispatch_ready, 1, __ATOMIC_RELEASE);
}

/* A small cache in front of the table: the 8 MB table is spread out by its hash, so most lookups
 * missed the CPU's caches (3/4 of recomp_call_addr's time was that one load, ~3% of the main
 * thread). This one is 128 KB, of the targets called lately. Threads fill it at the same time:
 * each entry holds a check word (front_check: addr mixed, ^ fn), so an entry read while another thread rewrites it
 * (parts of two writes) fails the check and the table is asked; it never calls a wrong function.
 * LAA_NO_CALL_CACHE=1: without it (for comparisons). */

static inline uint64_t front_check(uint64_t addr, uint64_t fn) { return addr * 0xD6E8FEB86659FD93ull ^ fn; }

static inline struct front *front_slot(uint64_t addr) {
    return &front[(addr >> 2) * 0x9E3779B97F4A7C15ull >> (64 - FRONT_BITS)];
}

static void front_forget(uint64_t addr) {
    struct front *e = front_slot(addr);
    __atomic_store_n(&e->check, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&e->addr, 0, __ATOMIC_RELAXED);
}

void recomp_set_target(uint64_t addr, RecompFunc fn) {
    pthread_once(&dispatch_once, dispatch_build);
    dispatch_put(addr, fn);
    front_forget(addr);
}

/* LAA_RECORD_CALLS=file: which functions each indirect call site calls, for the recompiler (tools/hot/make_calls.py:
 * recompiler/calls/<main build id>.txt; a site that nearly always calls the same function gets a direct call to it,
 * the lookup kept for other targets). A site is the BLR before the return address (X30 - 4; other callers of
 * recomp_call_addr leave other values there: the recompiler only takes sites that are BLRs). Lines "site target count"
 * (hex, decimal), this session's counts so far, saved every 20 s. Targets that are replaced (hle_replace) are left out:
 * a direct call would go past the replacement. */
#define CALLS_BITS 18
static struct call_rec { uint64_t site, target, count; } *calls;
static int calls_on;
static pthread_mutex_t calls_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t calls_used;

static RecompFunc dispatch_get(uint64_t addr) {
    for (uint64_t k = dispatch_slot(addr); dispatch[k].addr; k = (k + 1) & ((1u << DISPATCH_BITS) - 1))
        if (dispatch[k].addr == addr) return dispatch[k].fn;
    return NULL;
}

static void *calls_saver(void *arg) {
    const char *path = arg;
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    for (;;) {
        struct timespec ts = { 20, 0 };
        nanosleep(&ts, NULL);
        FILE *f = fopen(tmp, "w");
        if (!f) { fprintf(stderr, "recomp: can't write %s\n", tmp); continue; }
        uint64_t n = 0;
        pthread_mutex_lock(&calls_lock);
        for (uint64_t i = 0; i < 1u << CALLS_BITS; i++) {
            const struct call_rec *r = &calls[i];
            if (!r->count) continue;
            RecompFunc own = recomp_lookup(r->target);
            if (!own || !__atomic_load_n(&dispatch_ready, __ATOMIC_ACQUIRE) || dispatch_get(r->target) != own) continue;
            fprintf(f, "%" PRIx64 " %" PRIx64 " %" PRIu64 "\n", r->site, r->target, r->count);
            n++;
        }
        pthread_mutex_unlock(&calls_lock);
        fclose(f);
        if (rename(tmp, path) != 0) fprintf(stderr, "recomp: can't rename %s\n", tmp);
        fprintf(stderr, "recomp: %" PRIu64 " call sites saved to %s\n", n, path);
    }
    return NULL;
}

static uint64_t calls_find(uint64_t site, uint64_t target) {   /* (an entry that is there) */
    uint64_t k = (site * 0x9E3779B97F4A7C15ull ^ target * 0xD6E8FEB86659FD93ull) >> (64 - CALLS_BITS);
    while (calls[k].count && !(calls[k].site == site && calls[k].target == target)) k = (k + 1) & ((1u << CALLS_BITS) - 1);
    return k;
}

static void __attribute__((noinline)) calls_count(uint64_t site, uint64_t target) {
    uint64_t k = (site * 0x9E3779B97F4A7C15ull ^ target * 0xD6E8FEB86659FD93ull) >> (64 - CALLS_BITS);
    pthread_mutex_lock(&calls_lock);
    for (uint64_t n = 0; n < 1u << CALLS_BITS; n++, k = (k + 1) & ((1u << CALLS_BITS) - 1)) {
        struct call_rec *r = &calls[k];
        if (r->count && r->site == site && r->target == target) { r->count++; break; }
        if (!r->count) {
            if (calls_used >= (1u << CALLS_BITS) * 3 / 4) break;   /* (full: newer pairs not counted) */
            r->site = site; r->target = target; r->count = 1; calls_used++;
            break;
        }
    }
    pthread_mutex_unlock(&calls_lock);
}

static void calls_start(void) {
    const char *path = getenv("LAA_RECORD_CALLS");
    if (!path || !*path) return;
    calls = calloc(1u << CALLS_BITS, sizeof *calls);
    if (!calls) return;
    FILE *f = fopen(path, "r");                      /* (added to what earlier sessions saved there) */
    if (f) {
        uint64_t site, target, count, n = 0;
        while (fscanf(f, "%" SCNx64 " %" SCNx64 " %" SCNu64, &site, &target, &count) == 3) {
            calls_count(site, target);
            uint64_t k = calls_find(site, target);
            if (calls[k].count) calls[k].count += count - 1;
            n++;
        }
        fclose(f);
        fprintf(stderr, "recomp: %" PRIu64 " call sites from earlier sessions\n", n);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, calls_saver, (void *)path) != 0) return;
    pthread_detach(t);
    __atomic_store_n(&calls_on, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "recomp: recording indirect call sites into %s\n", path);
}

void recomp_call_addr(CPU *c, uint64_t addr) {
    if (__builtin_expect(calls_on, 0)) calls_count(c->x[30] - 4, addr);
    struct front *e = front_slot(addr);
    if (__atomic_load_n(&e->addr, __ATOMIC_RELAXED) == addr) {
        uint64_t fn = __atomic_load_n(&e->fn, __ATOMIC_RELAXED);
        if (__atomic_load_n(&e->check, __ATOMIC_RELAXED) == front_check(addr, fn)) { ((RecompFunc)fn)(c); return; }
    }
    /* (a flag once it is built: pthread_once on every call was ~1% of the main thread) */
    if (__builtin_expect(!__atomic_load_n(&dispatch_ready, __ATOMIC_ACQUIRE), 0)) pthread_once(&dispatch_once, dispatch_build);
    for (uint64_t k = dispatch_slot(addr); dispatch[k].addr; k = (k + 1) & ((1u << DISPATCH_BITS) - 1))
        if (dispatch[k].addr == addr) {
            RecompFunc fn = dispatch[k].fn;
            if (!front_off) {
                __atomic_store_n(&e->addr, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&e->fn, (uint64_t)fn, __ATOMIC_RELAXED);
                __atomic_store_n(&e->check, front_check(addr, (uint64_t)fn), __ATOMIC_RELAXED);
                __atomic_store_n(&e->addr, addr, __ATOMIC_RELAXED);
            }
            fn(c);
            return;
        }
    RecompFunc fn = recomp_override ? recomp_override(addr) : NULL;
    if (!fn) fn = recomp_lookup(addr);
    if (!fn) {
        fprintf(stderr, "recomp: indirect call to unknown address 0x%" PRIx64 "\n", addr);
        abort();
    }
    fn(c);
}

void recomp_unimplemented(CPU *c, uint64_t pc, uint32_t insn) {
    (void)c;
    fprintf(stderr, "recomp: unimplemented instruction 0x%08" PRIx32 " at 0x%" PRIx64 "\n", insn, pc);
    abort();
}

void recomp_bad_jump(CPU *c, uint64_t pc, uint64_t target) {
    (void)c;
    fprintf(stderr, "recomp: jump from 0x%" PRIx64 " to 0x%" PRIx64 " has no known destination\n", pc, target);
    abort();
}

void recomp_trap(CPU *c, uint64_t pc, uint32_t insn) {
    (void)c;
    fprintf(stderr, "recomp: trap instruction 0x%08" PRIx32 " at 0x%" PRIx64 "\n", insn, pc);
    abort();
}

void recomp_mem_fault(CPU *c, uint64_t addr, int size) {
    fprintf(stderr, "recomp: %d-byte access at 0x%" PRIx64 " is outside guest memory (size 0x%" PRIx64 ")\n",
            size, addr, c->mem_size);
    abort();
}

/* CNTPCT_EL0: the Switch's system counter ticks at 19.2 MHz. */
uint64_t recomp_cntpct(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 19200000ull + (uint64_t)ts.tv_nsec * 192 / 10000;
}
