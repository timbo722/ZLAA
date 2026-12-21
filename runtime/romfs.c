/*
 * romfs.c - build the index of the game's data block (RomFS) from a folder; read files when asked.
 *
 * The block we present (every position is in the header):
 *   0x000  header (0x50 bytes: ten 64-bit positions and sizes), zeros up to 0x200
 *          folder lookup table, folder entries, file lookup table, file entries
 *          the files' data (each starting at a multiple of 16), read from the real files when asked
 *
 * Folder entry: parent, next folder beside it, first folder inside, first file inside, next with
 * the same lookup slot, name length (all 32-bit positions in the folder table; ~0 = none), name.
 * File entry: parent, next file beside it, 64-bit data position, 64-bit size, next with the same
 * lookup slot, name length, name. Names are padded to 4 bytes. The top folder is at position 0.
 */
#define _DEFAULT_SOURCE
#include "romfs.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define NONE 0xFFFFFFFFu

typedef struct {
    char *name;
    int parent;
    int first_dir, first_file, next_sibling;   /* indices, -1 = none */
    uint32_t off;                              /* offset in the directory table */
} Dir;

typedef struct {
    char *name, *host_path;
    int parent, next_sibling;
    uint64_t size, data_off;                   /* data_off: from the start of file data */
    uint32_t off;                              /* offset in the file table */
} File;

static Dir *dirs;
static File *files;
static int ndirs, nfiles, cap_dirs, cap_files;
static uint8_t *meta;                          /* header + tables */
static uint64_t meta_size, data_start, image_size;

static void *grow(void *p, int *cap, int need, size_t elem) {
    if (need <= *cap) return p;
    *cap = *cap ? *cap * 2 : 256;
    p = realloc(p, (size_t)*cap * elem);
    if (!p) { fprintf(stderr, "romfs: out of memory\n"); exit(1); }
    return p;
}

/* The layers: mods first (the first wins), the game's own folder last */
static int nlayers;
static int *layer_taken, *layer_replaced, *layer_lost;   /* per mod layer: files it gave, of them replacing the game's,
                                                            files of it another layer won */

typedef struct { char *name, *full; int layer, dir; uint64_t size; } Child;

static int cmp_child(const void *a, const void *b) {
    const Child *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);         /* (mods made on Windows may differ in case: still the same file) */
    return c ? c : x->layer - y->layer;
}

/* Add the contents of host directories paths[0..n) (the same folder in each layer, layers[k] = its layer) as children
 * of dirs[d], sorted, so the image is the same every run */
static int scan(int d, char **paths, const int *layers, int n) {
    Child *kids = NULL;
    int nk = 0, cap = 0;
    for (int l = 0; l < n; l++) {
        DIR *h = opendir(paths[l]);
        if (!h) { perror(paths[l]); if (layers[l] == nlayers - 1) return -1; continue; }
        struct dirent *e;
        while ((e = readdir(h)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            kids = grow(kids, &cap, nk + 1, sizeof *kids);
            char *full = malloc(strlen(paths[l]) + strlen(e->d_name) + 2);
            sprintf(full, "%s/%s", paths[l], e->d_name);
            struct stat st;
            if (stat(full, &st) != 0) { perror(full); free(full); continue; }
            kids[nk++] = (Child){ strdup(e->d_name), full, layers[l], S_ISDIR(st.st_mode), (uint64_t)st.st_size };
        }
        closedir(h);
    }
    qsort(kids, (size_t)nk, sizeof *kids, cmp_child);

    int last_dir = -1, last_file = -1;
    for (int k = 0; k < nk;) {
        int same = k + 1;                           /* kids[k..same): one name in several layers, the winner first */
        while (same < nk && strcasecmp(kids[same].name, kids[k].name) == 0) same++;
        const Child *win = &kids[k];
        const char *name = win->name;
        for (int j = k; j < same; j++) if (kids[j].layer == nlayers - 1) name = kids[j].name;   /* (the game's spelling) */
        if (win->dir) {
            char *sub[64]; int sub_layers[64], ns = 0;
            for (int j = k; j < same && ns < 64; j++)
                if (kids[j].dir) { sub[ns] = kids[j].full; sub_layers[ns++] = kids[j].layer; }
            dirs = grow(dirs, &cap_dirs, ndirs + 1, sizeof *dirs);
            int c = ndirs++;
            dirs[c] = (Dir){ strdup(name), d, -1, -1, -1, 0 };
            if (last_dir < 0) dirs[d].first_dir = c; else dirs[last_dir].next_sibling = c;
            last_dir = c;
            if (scan(c, sub, sub_layers, ns) != 0) return -1;
        } else {
            files = grow(files, &cap_files, nfiles + 1, sizeof *files);
            int c = nfiles++;
            files[c] = (File){ strdup(name), strdup(win->full), d, -1, win->size, 0, 0 };
            if (last_file < 0) dirs[d].first_file = c; else files[last_file].next_sibling = c;
            last_file = c;
            if (win->layer < nlayers - 1) {
                layer_taken[win->layer]++;
                for (int j = k + 1; j < same; j++) if (kids[j].layer == nlayers - 1) layer_replaced[win->layer]++;
            }
            for (int j = k + 1; j < same; j++) if (kids[j].layer < nlayers - 1 && !kids[j].dir) layer_lost[kids[j].layer]++;
        }
        k = same;
    }
    for (int k = 0; k < nk; k++) { free(kids[k].name); free(kids[k].full); }
    free(kids);
    return 0;
}

static uint32_t name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h = (h >> 5) | (h << 27);
        h ^= *p;
    }
    return h;
}

/* How many lookup slots the official tools use for n entries (n, nudged to avoid small factors) */
static uint32_t bucket_count(uint32_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    while (n % 2 == 0 || n % 3 == 0 || n % 5 == 0 || n % 7 == 0 || n % 11 == 0 || n % 13 == 0 || n % 17 == 0) n++;
    return n;
}

static uint32_t align4(uint32_t v) { return (v + 3) & ~3u; }
static void put32(uint64_t off, uint32_t v) { memcpy(meta + off, &v, 4); }
static void put64(uint64_t off, uint64_t v) { memcpy(meta + off, &v, 8); }

int romfs_open_dir(const char *host_dir) { return romfs_open_layers(host_dir, NULL, 0, NULL, NULL, NULL); }

int romfs_open_layers(const char *host_dir, const char *const *mods, int nmods, int *taken, int *replaced, int *lost) {
    char *paths[65];
    int layers[65];
    if (nmods > 64) nmods = 64;
    for (int k = 0; k < nmods; k++) { paths[k] = (char *)mods[k]; layers[k] = k; }
    paths[nmods] = (char *)host_dir; layers[nmods] = nmods;
    nlayers = nmods + 1;
    int scratch[3][65] = { { 0 } };
    layer_taken = taken ? taken : scratch[0];
    layer_replaced = replaced ? replaced : scratch[1];
    layer_lost = lost ? lost : scratch[2];
    dirs = grow(dirs, &cap_dirs, 1, sizeof *dirs);
    dirs[0] = (Dir){ strdup(""), 0, -1, -1, -1, 0 };
    ndirs = 1;
    if (scan(0, paths, layers, nlayers) != 0) return -1;
    for (int k = 0; k < nmods; k++)
        printf("romfs: mod %s: %d files (%d replace the game's, %d added), %d lost to an earlier mod\n", mods[k],
               layer_taken[k], layer_replaced[k], layer_taken[k] - layer_replaced[k], layer_lost[k]);

    /* table offsets of every entry */
    uint32_t dir_tab = 0, file_tab = 0;
    for (int k = 0; k < ndirs; k++) { dirs[k].off = dir_tab; dir_tab += 0x18 + align4((uint32_t)strlen(dirs[k].name)); }
    for (int k = 0; k < nfiles; k++) { files[k].off = file_tab; file_tab += 0x20 + align4((uint32_t)strlen(files[k].name)); }
    uint32_t dir_buckets = bucket_count((uint32_t)ndirs), file_buckets = bucket_count((uint32_t)nfiles);

    uint64_t dir_hash_off = 0x200, dir_meta_off = dir_hash_off + 4ull * dir_buckets;
    uint64_t file_hash_off = dir_meta_off + dir_tab, file_meta_off = file_hash_off + 4ull * file_buckets;
    meta_size = file_meta_off + file_tab;
    data_start = (meta_size + 0xF) & ~0xFull;
    uint64_t data = 0;
    for (int k = 0; k < nfiles; k++) {
        files[k].data_off = data;
        data = (data + files[k].size + 0xF) & ~0xFull;
    }
    image_size = data_start + data;

    meta = calloc(1, meta_size);
    if (!meta) { fprintf(stderr, "romfs: out of memory\n"); return -1; }
    const uint64_t header[10] = { 0x50, dir_hash_off, 4ull * dir_buckets, dir_meta_off, dir_tab,
                                  file_hash_off, 4ull * file_buckets, file_meta_off, file_tab, data_start };
    memcpy(meta, header, sizeof header);
    memset(meta + dir_hash_off, 0xFF, 4ull * dir_buckets);
    memset(meta + file_hash_off, 0xFF, 4ull * file_buckets);

    for (int k = 0; k < ndirs; k++) {
        Dir *d = &dirs[k];
        uint64_t e = dir_meta_off + d->off;
        uint32_t parent = dirs[d->parent].off, len = (uint32_t)strlen(d->name);
        uint32_t b = name_hash(parent, d->name) % dir_buckets;
        put32(e + 0x00, parent);
        put32(e + 0x04, d->next_sibling < 0 ? NONE : dirs[d->next_sibling].off);
        put32(e + 0x08, d->first_dir < 0 ? NONE : dirs[d->first_dir].off);
        put32(e + 0x0C, d->first_file < 0 ? NONE : files[d->first_file].off);
        memcpy(meta + e + 0x10, meta + dir_hash_off + 4 * b, 4);    /* this entry goes first in its slot; it points at the one that was first */
        put32(dir_hash_off + 4 * b, d->off);
        put32(e + 0x14, len);
        memcpy(meta + e + 0x18, d->name, len);
    }
    for (int k = 0; k < nfiles; k++) {
        File *f = &files[k];
        uint64_t e = file_meta_off + f->off;
        uint32_t parent = dirs[f->parent].off, len = (uint32_t)strlen(f->name);
        uint32_t b = name_hash(parent, f->name) % file_buckets;
        put32(e + 0x00, parent);
        put32(e + 0x04, f->next_sibling < 0 ? NONE : files[f->next_sibling].off);
        put64(e + 0x08, f->data_off);
        put64(e + 0x10, f->size);
        memcpy(meta + e + 0x18, meta + file_hash_off + 4 * b, 4);
        put32(file_hash_off + 4 * b, f->off);
        put32(e + 0x1C, len);
        memcpy(meta + e + 0x20, f->name, len);
    }
    printf("romfs: %d directories, %d files, %.2f GB image from %s\n", ndirs, nfiles,
           (double)image_size / 1e9, host_dir);
    return 0;
}

uint64_t romfs_size(void) { return image_size; }

/* A few open files, so reading a big file in pieces doesn't reopen it every time */
#define FD_CACHE 32
static struct { int file, fd; uint64_t last_use; } fd_cache[FD_CACHE];
static uint64_t use_counter;

static int file_fd(int f) {
    int victim = 0;
    for (int k = 0; k < FD_CACHE; k++) {
        if (fd_cache[k].fd > 0 && fd_cache[k].file == f) { fd_cache[k].last_use = ++use_counter; return fd_cache[k].fd; }
        if (fd_cache[k].last_use < fd_cache[victim].last_use) victim = k;
    }
    if (fd_cache[victim].fd > 0) close(fd_cache[victim].fd);
    int fd = open(files[f].host_path, O_RDONLY);
    if (fd < 0) { perror(files[f].host_path); fd_cache[victim].fd = 0; return -1; }
    fd_cache[victim].file = f;
    fd_cache[victim].fd = fd;
    fd_cache[victim].last_use = ++use_counter;
    return fd;
}

const char *romfs_file_at(uint64_t offset) {
    if (offset < data_start || offset >= image_size) return NULL;
    uint64_t d = offset - data_start;
    int lo = 0, hi = nfiles;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (files[mid].data_off <= d) lo = mid + 1; else hi = mid;
    }
    return lo > 0 && d - files[lo - 1].data_off < files[lo - 1].size ? files[lo - 1].host_path : NULL;
}

int romfs_read(uint64_t offset, void *dst, uint64_t size) {
    uint8_t *out = dst;
    if (offset > image_size || size > image_size - offset) return -1;
    while (size) {
        if (offset < data_start) {                       /* header and tables (+ padding) */
            uint64_t n = data_start - offset < size ? data_start - offset : size;
            for (uint64_t k = 0; k < n; k++) out[k] = offset + k < meta_size ? meta[offset + k] : 0;
            out += n; offset += n; size -= n;
            continue;
        }
        /* search by halving: the last file starting at or before this position */
        uint64_t d = offset - data_start;
        int lo = 0, hi = nfiles;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (files[mid].data_off <= d) lo = mid + 1; else hi = mid;
        }
        int f = lo - 1;
        uint64_t in_file = f >= 0 ? d - files[f].data_off : 0;
        uint64_t n;
        if (f >= 0 && in_file < files[f].size) {         /* inside a file's data */
            n = files[f].size - in_file < size ? files[f].size - in_file : size;
            int fd = file_fd(f);
            if (fd < 0) return -1;
            for (uint64_t done = 0; done < n;) {
                ssize_t r = pread(fd, out + done, n - done, (off_t)(in_file + done));
                if (r <= 0) { perror(files[f].host_path); return -1; }
                done += (uint64_t)r;
            }
        } else {                                         /* the zeros between files */
            uint64_t next = f + 1 < nfiles ? files[f + 1].data_off : image_size - data_start;
            n = next - d < size ? next - d : size;
            memset(out, 0, n);
        }
        out += n; offset += n; size -= n;
    }
    return 0;
}
