/*
 * game_lib.c - find and open the game's code library.
 *
 * The translated game (~150K functions, ~150 MB of machine code) is not part of the app:
 * it is made from the player's own game files (recomp.py, then the C compiler) and opened here
 * at start-up with dlopen, the C library's way to load a library while the program runs;
 * dlsym then gives the address of something named inside it. The library makes public only its
 * tables and a version fingerprint; the game's functions call back into the app
 * (recomp_call_addr, recomp_svc, ...), which provides them.
 *
 * Its name carries the build id of the game's main program file (the first 8 bytes in hex, as
 * the log prints them): each game version has its own library, and the game files pick the right one.
 * 1.1.0's main is the same file as 1.0.1's, so those two share a library.
 *
 * Mods that change the game's code (mods.h) are built into a library of their own, libgame-<id>-<key>.so (the key
 * names the code patch files of the mods that are on), beside the plain one: turning such a mod off or on again picks
 * the other library, nothing to build. Without the library for the mods that are on, the plain one runs (the code
 * mods left out) and the start screen asks for Build Game.
 */
#include "game_lib.h"
#include "mods.h"
#include "recomp_runtime.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* A fingerprint (SHA-256) of recomp_runtime.h, set by CMakeLists.txt for the app and the game library
 * alike: the game code is compiled with that header (the CPU struct, the small helper functions),
 * so a library built with another version of it must not run */
#ifndef RECOMP_ABI
#define RECOMP_ABI "unknown"
#endif

/* Fill Screen: the screen's aspect ratio for the game's 3D view (0: the game's own 16:9), read by the game library at
 * the sites recomp.py marks (WIDE_SITES); libraries that have them say "zlaa-features: wide-aspect" */
RECOMP_EXPORT float recomp_wide_aspect;
static int loaded_wide;
/* Game options at recomp.py's OPTION_SITES ("text-speed", "move-360" in the features): Text Speed (1 Fast, 2 Instant,
 * 0 the game's own) and 360 Movement (the stick's own angle instead of 8 directions) */
RECOMP_EXPORT int recomp_text_speed;
RECOMP_EXPORT int recomp_move_360;
RECOMP_EXPORT float recomp_walk_speed;               /* (Walk Speed: Link's walking speed x this; 0 = the game's own) */
static int loaded_text, loaded_move, loaded_walk;

/* The stick vector's angle as the game's direction function returns it: a full turn = 2^32, 0 = down, 2^30 = right */
RECOMP_EXPORT uint32_t recomp_stick_angle(float x, float y) {
    double turns = atan2(y, x) / (2 * 3.14159265358979323846) + 0.25;
    return (uint32_t)(int64_t)llround(turns * 4294967296.0);
}

/* The game's functions by their address in the library, to name them in crash reports */
static struct { uintptr_t fn; uint64_t addr; } *by_host;
static uint64_t by_host_count;

static int cmp_host(const void *a, const void *b) {
    uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b;
    return x < y ? -1 : x > y;
}

static int main_build_id(const char *exefs_dir, char hex[17]) {
    char path[4096];
    snprintf(path, sizeof path, "%s/main", exefs_dir);
    uint8_t h[0x60];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(h, 1, sizeof h, f) : 0;
    if (f) fclose(f);
    if (n != sizeof h || memcmp(h, "NSO0", 4) != 0) {
        fprintf(stderr, "game: %s is missing or not an NSO file\n", path);
        return -1;
    }
    for (int b = 0; b < 8; b++) snprintf(hex + 2 * b, 3, "%02X", h[0x40 + b]);   /* (NSO header +0x40: build id) */
    return 0;
}

int game_lib_build_id(const char *exefs_dir, char id[17]) { return main_build_id(exefs_dir, id); }

/* Copy src -> dst by way of dst.tmp (so a half-copied library is never opened), read-only, with src's
 * modification time: a newer import replaces it */
static int copy_file(const char *src, const char *dst, const struct stat *st) {
    char tmp[4300];
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    int in = open(src, O_RDONLY), out = in < 0 ? -1 : open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = in >= 0 && out >= 0;
    static char buf[1 << 20];
    for (ssize_t n; ok && (n = read(in, buf, sizeof buf)) != 0;)
        ok = n > 0 && write(out, buf, (size_t)n) == n;
    struct timespec times[2] = { st->st_atim, st->st_mtim };
    ok = ok && futimens(out, times) == 0 && fchmod(out, 0444) == 0;
    if (out >= 0 && close(out) != 0) ok = 0;
    if (in >= 0) close(in);
    if (ok && rename(tmp, dst) == 0) return 0;
    perror(tmp);
    unlink(tmp);
    return -1;
}

/* Was the library built for this version of the app? Its fingerprint (game_abi.c) is plain text in it, so the file
 * is searched rather than loaded; the answer is remembered for the file as it is (size, time). */
static char last_features[256];                     /* (abi_matches: the last file's "zlaa-features: ..." line, or "") */
static int last_wide;                                /* (... it has the Fill Screen sites) */
static char found_features[256];                     /* (game_lib_find: the features of the library it found) */
static int abi_matches(const char *path, const struct stat *st) {
    /* (a few files are remembered: the menu asks about the imported and the installed one again and again) */
    static struct Known { char path[4400]; off_t size; time_t time; int fits; char features[256]; } known[4];
    static int next;
    for (int i = 0; i < 4; i++)
        if (strcmp(path, known[i].path) == 0 && st->st_size == known[i].size && st->st_mtime == known[i].time) {
            snprintf(last_features, sizeof last_features, "%s", known[i].features);
            last_wide = strstr(last_features, "wide-aspect") != NULL;
            return known[i].fits;
        }
    int fd = open(path, O_RDONLY), found = 0, feat = 0;
    static char buf[1 << 20];
    char features[256] = "";
    size_t n = strlen(RECOMP_ABI), keep = 0, most = n > sizeof features ? n : sizeof features;
    ssize_t r;
    while (fd >= 0 && !(found && feat) && (r = read(fd, buf + keep, sizeof buf - keep)) > 0) {
        size_t len = keep + (size_t)r;
        found = found || memmem(buf, len, RECOMP_ABI, n) != NULL;
        const char *f = feat ? NULL : memmem(buf, len, "zlaa-features: ", 15);
        const char *end = f ? memchr(f, 0, len - (size_t)(f - buf)) : NULL;   /* (cut off: the next read has it whole) */
        if (end && (size_t)(end - f) < sizeof features) { memcpy(features, f, (size_t)(end - f) + 1); feat = 1; }
        keep = len < most ? len : most - 1;          /* (an id split between two reads) */
        memmove(buf, buf + len - keep, keep);
    }
    if (fd >= 0) close(fd);
    struct Known *k = &known[next++ % 4];
    snprintf(k->path, sizeof k->path, "%s", path);
    k->size = st->st_size;
    k->time = st->st_mtime;
    k->fits = found;
    snprintf(k->features, sizeof k->features, "%s", features);
    snprintf(last_features, sizeof last_features, "%s", features);
    last_wide = strstr(features, "wide-aspect") != NULL;
    return found;
}

int game_lib_outdated(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && !abi_matches(path, &st);
}

/* The newest library named `name` that fits this app among the import folders (import_dir: folders separated by
 * ':', or NULL) and the folder that holds the game files (exefs_dir's parent: a library built on a PC can be copied
 * beside them). 1 = found (path in out, its stat in st), 2 = only outdated ones there, 0 = none. */
static int find_import(const char *exefs_dir, const char *import_dir, const char *name, char *out, size_t size,
                       struct stat *st) {
    char dirs[8192], path[4400];
    struct stat s;
    int found = 0, outdated = 0;
    snprintf(dirs, sizeof dirs, "%s", import_dir ? import_dir : "");
    size_t l = strlen(dirs);                         /* (exefs_dir without its last part, after the rest) */
    const char *slash = strrchr(exefs_dir, '/');
    if (slash && slash > exefs_dir && l + 2 + (size_t)(slash - exefs_dir) < sizeof dirs)
        snprintf(dirs + l, sizeof dirs - l, "%s%.*s", l ? ":" : "", (int)(slash - exefs_dir), exefs_dir);
    char *save = NULL;
    for (char *dir = strtok_r(dirs, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        snprintf(path, sizeof path, "%s/%s", dir, name);
        if (stat(path, &s) != 0 || !S_ISREG(s.st_mode)) continue;
        if (!abi_matches(path, &s)) { outdated = 1; continue; }
        if (!found || s.st_mtime > st->st_mtime) {
            found = 1;
            *st = s;
            snprintf(out, size, "%s", path);
        }
    }
    return found ? 1 : outdated ? 2 : 0;
}

/* The library's file name for the game files in exefs_dir (main build id in id): with the code mods that are on
 * (with_mods), or the plain one */
static void lib_name(const char *exefs_dir, const char *id, int with_mods, char *name, size_t size) {
    char key[9] = "";
    if (with_mods) mods_code(exefs_dir, NULL, 0, key);
    snprintf(name, size, *key ? "libgame-%s-%s.so" : "libgame-%s.so", id, key);
}

/* Does the library in an import folder (it fits this app) replace the installed one at path? Only when that one is
 * missing or outdated, or the import is newer. (Before 2026-12-22 any import that differed won: an old one left in
 * the import folder overwrote what Build Game had just made.) An installed copy keeps its import's time. */
static int import_wins(const struct stat *in, const char *path) {
    struct stat have;
    if (stat(path, &have) != 0) return 1;
    if (in->st_mtime == have.st_mtime && in->st_size == have.st_size) return 0;   /* (the same one) */
    return in->st_mtime >= have.st_mtime || !abi_matches(path, &have);
}

/* 0 = the library named name is there and fits, 1 = not there, 2 = only outdated ones; *wide: it has the Fill
 * Screen sites (wide may be NULL) */
static int find_named(const char *exefs_dir, const char *lib_dir, const char *import_dir, const char *name, int *wide) {
    char path[4400], installed[4400];
    struct stat st;
    snprintf(installed, sizeof installed, "%s/%s", lib_dir, name);
    int imp = find_import(exefs_dir, import_dir, name, path, sizeof path, &st);
    if (imp == 1 && import_wins(&st, installed)) {   /* (as in game_lib_load) */
        abi_matches(path, &st);
        if (wide) *wide = last_wide, snprintf(found_features, sizeof found_features, "%s", last_features);
        return 0;
    }
    snprintf(path, sizeof path, "%s", installed);
    if (stat(path, &st) == 0) {
        int ok = abi_matches(path, &st);
        if (wide) *wide = last_wide, snprintf(found_features, sizeof found_features, "%s", last_features);
        return ok ? 0 : 2;
    }
    return imp == 2 ? 2 : 1;
}

static int found_wide;                   /* (game_lib_find: the library it found has the Fill Screen sites) */
int game_lib_found_wide(void) { return found_wide; }
int game_lib_has_wide(void) { return loaded_wide; }
int game_lib_found_text(void) { return strstr(found_features, "text-speed") != NULL; }
int game_lib_has_text(void) { return loaded_text; }
int game_lib_found_move(void) { return strstr(found_features, "move-360") != NULL; }
int game_lib_has_move(void) { return loaded_move; }
int game_lib_found_walk(void) { return strstr(found_features, "walk-speed") != NULL; }
int game_lib_has_walk(void) { return loaded_walk; }

int game_lib_find(const char *exefs_dir, const char *lib_dir, const char *import_dir, char id[17]) {
    if (main_build_id(exefs_dir, id) != 0) return -1;
    char name[64], plain[64];
    lib_name(exefs_dir, id, 1, name, sizeof name);
    lib_name(exefs_dir, id, 0, plain, sizeof plain);
    found_wide = 0;
    found_features[0] = 0;
    int r = find_named(exefs_dir, lib_dir, import_dir, name, &found_wide);
    if (r == 0 || strcmp(name, plain) == 0) return r;
    return find_named(exefs_dir, lib_dir, import_dir, plain, &found_wide) == 0 ? 3 : r;   /* (the plain one only: 3) */
}

int game_lib_load(const char *exefs_dir, const char *lib_dir, const char *import_dir) {
    char id[17], name[64], path[4200];
    if (main_build_id(exefs_dir, id) != 0) return -1;
    lib_name(exefs_dir, id, 1, name, sizeof name);
    int with_mods = strncmp(name + 8 + 16, ".so", 3) != 0;   /* ("libgame-<id>-<key>.so") */
    if (with_mods && find_named(exefs_dir, lib_dir, import_dir, name, NULL) != 0) {
        printf("game: the code mods that are on aren't built into the game code yet (%s; Build Game): running "
               "without them\n", name);
        lib_name(exefs_dir, id, 0, name, sizeof name);
        with_mods = 0;
    }
    mods_code_built_in(with_mods);
    snprintf(path, sizeof path, "%s/%s", lib_dir, name);

    /* a library put in an import folder (built on a PC and copied over) replaces ours if it is newer */
    struct stat in;
    char src[4400];
    if (find_import(exefs_dir, import_dir, name, src, sizeof src, &in) == 1 &&   /* (outdated ones are left there) */
        import_wins(&in, path)) {
        mkdir(lib_dir, 0755);
        printf("game: copying %s (%lld MB) to %s\n", src, (long long)in.st_size >> 20, lib_dir);
        if (copy_file(src, path, &in) != 0) return -1;
    }

    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "game: no game code for this dump (main build id %s...): %s\n"
                        "      It is built from your own dump: recompiler/recomp.py, then the game library build.\n",
                id, dlerror());
        return -1;
    }
    const char *abi = dlsym(h, "recomp_game_abi");
    if (!abi || strcmp(abi, RECOMP_ABI) != 0) {
        fprintf(stderr, "game: %s was built against another recomp_runtime.h (%.16s, this runtime %.16s): rebuild it\n",
                path, abi ? abi : "no id", RECOMP_ABI);
        dlclose(h);
        return -1;
    }
    const RecompFuncEntry *funcs = dlsym(h, "recomp_func_table");
    const RecompModuleInfo *mods = dlsym(h, "recomp_modules");
    const uint64_t *nfuncs = dlsym(h, "recomp_func_count"), *nmods = dlsym(h, "recomp_module_count");
    if (!funcs || !mods || !nfuncs || !nmods) {
        fprintf(stderr, "game: %s has no function table\n", path);
        dlclose(h);
        return -1;
    }
    recomp_use_game(funcs, *nfuncs, mods, *nmods);
    const char *features = dlsym(h, "recomp_game_features");
    loaded_wide = features && strstr(features, "wide-aspect") != NULL;
    loaded_text = features && strstr(features, "text-speed") != NULL;
    loaded_move = features && strstr(features, "move-360") != NULL;
    loaded_walk = features && strstr(features, "walk-speed") != NULL;

    by_host = malloc(*nfuncs * sizeof *by_host);
    if (by_host) {
        for (uint64_t k = 0; k < *nfuncs; k++) by_host[k].fn = (uintptr_t)funcs[k].fn, by_host[k].addr = funcs[k].addr;
        qsort(by_host, *nfuncs, sizeof *by_host, cmp_host);
        by_host_count = *nfuncs;
    }
    printf("game: %s (%llu functions)\n", path, (unsigned long long)*nfuncs);
    return 0;
}

const char *game_lib_symbol(uintptr_t pc, char *buf, size_t size, unsigned long *offset) {
    if (!by_host_count || pc < by_host[0].fn || pc > by_host[by_host_count - 1].fn + (1u << 20)) return NULL;
    uint64_t lo = 0, hi = by_host_count;            /* the last function starting at or before pc */
    while (hi - lo > 1) {
        uint64_t mid = (lo + hi) / 2;
        if (by_host[mid].fn <= pc) lo = mid; else hi = mid;
    }
    snprintf(buf, size, "f_%llx", (unsigned long long)by_host[lo].addr);
    if (offset) *offset = (unsigned long)(pc - by_host[lo].fn);
    return buf;
}
