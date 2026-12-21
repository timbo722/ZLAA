/*
 * cheats.c - cheat codes: a small interpreter for Atmosphère's cheat code format (docs/features/cheats.md in
 * Atmosphère), run once a frame.
 * See cheats.h.
 */
#include "cheats.h"
#include "game_lib.h"
#include "guest_memory.h"
#include "kernel.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_OPS 0x1000                               /* (dwords per cheat, as Atmosphère) */
#define MAX_STEPS 200000                             /* (instructions per cheat per frame: a loop that never ends) */

typedef struct {
    Cheat c;
    uint32_t *ops;
    int nops;
} Entry;

static Entry *entries;
static int nentries, cap;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* (the menu changes the list; the game runs it) */

void cheats_clear(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nentries; i++) free(entries[i].ops);
    nentries = 0;
    pthread_mutex_unlock(&lock);
}

int cheats_count(void) { return nentries; }
Cheat *cheats_get(int i) { return i >= 0 && i < nentries ? &entries[i].c : NULL; }

static Entry *add_entry(const char *name, int len, const char *source, int builtin, int master) {
    if (nentries == cap) {
        cap = cap ? cap * 2 : 64;
        entries = realloc(entries, (size_t)cap * sizeof *entries);
    }
    Entry *e = &entries[nentries++];
    memset(e, 0, sizeof *e);
    while (len > 0 && (*name == ' ' || *name == '\t')) name++, len--;        /* ("[  Ribbon]") */
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '\t')) len--;
    snprintf(e->c.name, sizeof e->c.name, "%.*s", len, name);
    snprintf(e->c.source, sizeof e->c.source, "%s", source);
    e->c.builtin = builtin;
    e->c.master = master;
    e->ops = malloc(MAX_OPS * sizeof *e->ops);
    return e;
}

static int hexval(char ch) {
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

static int check(const uint32_t *ops, int n);       /* (below: every instruction known and whole) */

int cheats_add_text(const char *text, const char *source, int builtin) {
    pthread_mutex_lock(&lock);
    int first = nentries;
    Entry *cur = NULL;
    for (const char *p = text; *p;) {
        if (*p == '[' || *p == '{') {                /* a cheat's name: [name], or {name} for a master code */
            char close = *p == '[' ? ']' : '}';
            const char *end = strchr(p + 1, close), *nl = strchr(p + 1, '\n');
            if (!end || (nl && nl < end)) { p = nl ? nl + 1 : p + strlen(p); continue; }
            cur = add_entry(p + 1, (int)(end - p - 1), source, builtin, close == '}');
            p = end + 1;
        } else if (*p == '#') {                      /* a comment; right under a cheat's name: its description */
            const char *nl = strchr(p, '\n');
            int n = nl ? (int)(nl - p) : (int)strlen(p);
            const char *t = p + 1;
            while (t < p + n && (*t == ' ' || *t == '\t')) t++;
            int len = (int)(p + n - t);
            while (len > 0 && (t[len - 1] == '\r' || t[len - 1] == ' ')) len--;
            if (cur && !cur->nops && len > 0) {
                size_t used = strlen(cur->c.desc);
                snprintf(cur->c.desc + used, sizeof cur->c.desc - used, "%s%.*s", used ? " " : "", len, t);
            }
            p += n;
        } else if (hexval(*p) >= 0) {                /* an instruction word: 8 hex digits */
            uint32_t v = 0;
            int k = 0;
            while (k < 8 && hexval(p[k]) >= 0) v = v << 4 | (uint32_t)hexval(p[k++]);
            if (cur && k == 8 && hexval(p[8]) < 0) {
                if (cur->nops < MAX_OPS) cur->ops[cur->nops++] = v; else cur->c.bad = 1;
            }
            p += k;
            while (hexval(*p) >= 0) p++;
        } else {
            p++;
        }
    }
    for (int i = first; i < nentries; i++)
        if (!entries[i].c.bad) entries[i].c.bad = !check(entries[i].ops, entries[i].nops) || !entries[i].nops;
    int added = nentries - first;
    pthread_mutex_unlock(&lock);
    return added;
}

/* ---- the files ---- */

static char loaded_id[17], loaded_exefs[4096];

const char *cheats_folder(void) {
    static char folder[4096];
    const char *d = getenv("LAA_CHEATS_DIR");
    if (d && *d) snprintf(folder, sizeof folder, "%s", d);
    else {
        const char *home = getenv("HOME");
        snprintf(folder, sizeof folder, "%s/.local/share/ZLAA/cheats", home ? home : ".");
    }
    return folder;
}

const char *cheats_build_id(void) { return loaded_id; }

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 && n < (8 << 20) ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n) buf[n] = 0;
    else { free(buf); buf = NULL; }
    fclose(f);
    return buf;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static CheatsReadFn last_read_res;
static void read_main_text_size(const char *exefs_dir);
static void mark_code_cheats(void);
static void write_code_patches(void);

void cheats_set_reader(CheatsReadFn read_res) { last_read_res = read_res; }
int cheats_reload(const char *exefs_dir) { return cheats_load(exefs_dir, last_read_res, 1); }

int cheats_load(const char *exefs_dir, CheatsReadFn read_res, int force) {
    char id[17];
    last_read_res = read_res;
    if (!exefs_dir || game_lib_build_id(exefs_dir, id) != 0) { cheats_clear(); loaded_id[0] = 0; return 0; }
    if (!force && strcmp(id, loaded_id) == 0 && strcmp(exefs_dir, loaded_exefs) == 0) return nentries;
    cheats_clear();
    snprintf(loaded_id, sizeof loaded_id, "%s", id);
    snprintf(loaded_exefs, sizeof loaded_exefs, "%s", exefs_dir);
    char path[4400];
    const char *res = getenv("LAA_RES_DIR");
    snprintf(path, sizeof path, "%s/cheats/%s.txt", res && *res ? res : "res", id);
    char *text = read_res ? read_res(path) : read_file(path);
    if (text) { cheats_add_text(text, "ZLAA", 1); free(text); }
    snprintf(path, sizeof path, "%s/%s", cheats_folder(), id);   /* (the player's files, by name) */
    DIR *d = opendir(path);
    char *names[256];
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d)) && n < 256;) {
        size_t l = strlen(e->d_name);
        if (l > 4 && strcasecmp(e->d_name + l - 4, ".txt") == 0 && e->d_name[0] != '.') names[n++] = strdup(e->d_name);
    }
    if (d) closedir(d);
    qsort(names, (size_t)n, sizeof *names, by_name);
    for (int i = 0; i < n; i++) {
        char file[4700];
        snprintf(file, sizeof file, "%s/%s", path, names[i]);
        if ((text = read_file(file))) { cheats_add_text(text, names[i], 0); free(text); }
        free(names[i]);
    }
    read_main_text_size(exefs_dir);
    pthread_mutex_lock(&lock);
    mark_code_cheats();
    pthread_mutex_unlock(&lock);
    cheats_set_on_list(getenv("LAA_CHEATS"));
    printf("cheats: %d for %s (%s)\n", nentries, id, cheats_folder());
    return nentries;
}

/* ---- code cheats: fixed writes into main's code, built in by Build Game ---- */

static uint64_t main_text_size;                      /* (main's .text: module offsets 0..size) */

static void read_main_text_size(const char *exefs_dir) {
    main_text_size = 0;
    char path[4200];
    snprintf(path, sizeof path, "%s/main", exefs_dir);
    FILE *f = fopen(path, "rb");
    uint8_t h[0x20];
    if (f && fread(h, 1, sizeof h, f) == sizeof h && memcmp(h, "NSO0", 4) == 0) {
        uint32_t mem, size;
        memcpy(&mem, h + 0x14, 4);
        memcpy(&size, h + 0x18, 4);
        if (mem == 0) main_text_size = size;
    }
    if (f) fclose(f);
}

static int length(const uint32_t *ops, int n, int ip);

/* A cheat made only of stores of fixed values (type 0), at least one into main's code: its code writes (module
 * offset, width, value) through emit (may be NULL); 0 if it isn't such a cheat */
typedef void (*CodeWriteFn)(void *ctx, uint64_t off, unsigned w, uint64_t v);
static int code_writes(const Entry *e, CodeWriteFn emit, void *ctx) {
    int code = 0;
    for (int ip = 0; ip < e->nops;) {
        int len = length(e->ops, e->nops, ip);
        uint32_t f = e->ops[ip];
        if (!len || f >> 28 != 0) return 0;
        unsigned w = f >> 24 & 0xF, m = f >> 20 & 0xF;
        uint64_t off = (uint64_t)(f & 0xFF) << 32 | e->ops[ip + 1];
        uint64_t v = w == 8 ? (uint64_t)e->ops[ip + 2] << 32 | e->ops[ip + 3] : e->ops[ip + 2];
        if (m == 0 && (w == 1 || w == 2 || w == 4 || w == 8) && off + w <= main_text_size) {   /* (registers are 0) */
            code = 1;
            if (emit) emit(ctx, off, w, v);
        }
        ip += len;
    }
    return code;
}

static void mark_code_cheats(void) {
    for (int i = 0; i < nentries; i++)
        entries[i].c.code_cheat = !entries[i].c.bad && !entries[i].c.master && code_writes(&entries[i], NULL, NULL);
}

void cheats_code_folder(const char *build_id, char *out, size_t size) {
    snprintf(out, size, "%s/.code/%.16s", cheats_folder(), build_id);
}

static void make_dirs(const char *path) {
    char p[4200];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
    mkdir(p, 0777);
}

static void emit_line(void *ctx, uint64_t off, unsigned w, uint64_t v) {
    char *buf = ctx;
    size_t l = strlen(buf);
    if (l + 64 >= 65536) return;
    l += (size_t)snprintf(buf + l, 65536 - l, "%08llX ", (unsigned long long)(off + 0x100));   /* (NSO file offsets) */
    for (unsigned b = 0; b < w; b++) l += (size_t)snprintf(buf + l, 65536 - l, "%02X", (unsigned)(v >> (8 * b) & 0xFF));
    snprintf(buf + l, 65536 - l, "\n");
}

static uint64_t fnv(const char *s, uint64_t h) {
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

/* One IPSwitch patch file per code cheat that is on (named after a hash of "source/name", rewritten only when its
 * text changes, so the game code's key stays the same); the others' files removed. Lock held. */
static void write_code_patches(void) {
    if (!*loaded_id) return;
    char dir[4200];
    cheats_code_folder(loaded_id, dir, sizeof dir);
    char keep[256][32];
    int nkeep = 0;
    char *buf = malloc(65536);
    for (int i = 0; i < nentries && buf; i++) {
        const Cheat *c = &entries[i].c;
        if (!c->code_cheat || !c->on || nkeep == 256) continue;
        if (nkeep == 0) make_dirs(dir);
        snprintf(buf, 65536, "// ZLAA: the cheat \"%s\" (%s), built into the game code\n@nsobid-%s\n@enabled\n", c->name,
                 c->source, loaded_id);
        code_writes(&entries[i], emit_line, buf);
        strncat(buf, "@stop\n", 65536 - strlen(buf) - 1);
        char key[260];
        snprintf(key, sizeof key, "%s/%s", c->source, c->name);
        snprintf(keep[nkeep], sizeof keep[nkeep], "cheat-%016llx.pchtxt", (unsigned long long)fnv(key, 0xcbf29ce484222325ull));
        char path[4300];
        snprintf(path, sizeof path, "%s/%s", dir, keep[nkeep++]);
        char *old = read_file(path);
        if (!old || strcmp(old, buf) != 0) {
            FILE *f = fopen(path, "wb");
            if (f) { fputs(buf, f); fclose(f); printf("cheats: \"%s\" written as a code patch (%s)\n", c->name, path); }
        }
        free(old);
    }
    free(buf);
    DIR *d = opendir(dir);                           /* (files of cheats now off, or gone) */
    for (struct dirent *e; d && (e = readdir(d));) {
        if (strncmp(e->d_name, "cheat-", 6) != 0) continue;
        int kept = 0;
        for (int k = 0; k < nkeep; k++) kept |= strcmp(keep[k], e->d_name) == 0;
        if (kept) continue;
        char path[4500];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (unlink(path) == 0) printf("cheats: code patch %s removed\n", e->d_name);
    }
    if (d) closedir(d);
}

void cheats_set_code_built_in(int yes) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nentries; i++) entries[i].c.code_built_in = yes && entries[i].c.code_cheat && entries[i].c.on;
    pthread_mutex_unlock(&lock);
}

/* ---- which are on: "source/name|..." ---- */

static int listed(const char *list, const Cheat *c) {
    char key[260];
    snprintf(key, sizeof key, "%s/%s", c->source, c->name);
    size_t l = strlen(key);
    for (const char *p = list; p && *p;) {
        const char *bar = strchr(p, '|');
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        if (n == l && memcmp(p, key, l) == 0) return 1;
        p = bar ? bar + 1 : p + n;
    }
    return 0;
}

void cheats_set_on_list(const char *list) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nentries; i++) entries[i].c.on = listed(list, &entries[i].c);
    write_code_patches();
    pthread_mutex_unlock(&lock);
}

const char *cheats_on_list(void) {
    static char out[16384];
    out[0] = 0;
    size_t len = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nentries; i++) {
        const Cheat *c = &entries[i].c;
        if (!c->on) continue;
        int n = snprintf(out + len, sizeof out - len, "%s%s/%s", len ? "|" : "", c->source, c->name);
        if (n < 0 || (size_t)n >= sizeof out - len) break;
        len += (size_t)n;
    }
    pthread_mutex_unlock(&lock);
    return out;
}

void cheats_set_on(int i, int on) {
    pthread_mutex_lock(&lock);
    if (i >= 0 && i < nentries) {
        entries[i].c.on = on;
        if (on) entries[i].c.writes_code = 0;        /* (tried again) */
        if (entries[i].c.code_cheat) write_code_patches();
        if (!on) entries[i].c.code_built_in = 0;     /* (its code stays changed until the game restarts) */
    }
    pthread_mutex_unlock(&lock);
}

/* ---- the instructions ---- */

/* An instruction's length in dwords (0: unknown or cut off) */
static int length(const uint32_t *ops, int n, int ip) {
    if (ip >= n) return 0;
    uint32_t f = ops[ip];
    unsigned t = f >> 28, w = f >> 24 & 0xF;
    int len;
    switch (t) {
    case 0x0: case 0x1: len = w == 8 ? 4 : 3; break;
    case 0x2: len = 1; break;
    case 0x3: len = (f >> 24 & 0xF) == 0 ? 2 : 1; break;
    case 0x4: len = 3; break;
    case 0x5: len = 2; break;
    case 0x6: len = 3; break;
    case 0x7: len = 2; break;
    case 0x8: len = 1; break;
    case 0x9: len = (f >> 8 & 0xF) ? (w == 8 ? 3 : 2) : 1; break;
    case 0xA: { unsigned o = f >> 8 & 0xF; len = o == 2 || o == 4 || o == 5 ? 2 : 1; break; }
    case 0xC: case 0xD: case 0xE: case 0xF: {
        unsigned t2 = f >> 24;
        if (t2 == 0xC0) {
            unsigned x = f >> 8 & 0xF, w2 = f >> 20 & 0xF;
            len = x == 0 || x == 2 ? 2 : x == 4 ? (w2 == 8 ? 3 : 2) : x == 1 || x == 3 || x == 5 ? 1 : 0;
        } else if (t2 == 0xC1 || t2 == 0xC2 || t2 == 0xC3) len = 1;
        else if (t2 == 0xC4) len = 3;
        else if (t2 == 0xF0) {
            unsigned t3 = f >> 20;
            if (t3 == 0xFF0 || t3 == 0xFF1) len = 1;
            else if (t3 == 0xFFF) { unsigned x = f >> 8 & 0xF; len = x == 0 || x == 2 ? 2 : 1; }
            else len = 0;
        } else len = 0;
        break;
    }
    default: len = 0;
    }
    return len && ip + len <= n ? len : 0;
}

static int check(const uint32_t *ops, int n) {
    for (int ip = 0; ip < n;) {
        int len = length(ops, n, ip);
        if (!len) return 0;
        ip += len;
    }
    return 1;
}

static int is_begin(uint32_t f) {
    unsigned t = f >> 28;
    return t == 0x1 || t == 0x8 || (f >> 24) == 0xC0 || (f >> 24) == 0xC4;
}

/* From just after a conditional begin (or an else): past its end; with stop_at_else, to just after its else */
static int skip_block(const uint32_t *ops, int n, int ip, int stop_at_else) {
    int depth = 0;
    while (ip < n) {
        uint32_t f = ops[ip];
        int len = length(ops, n, ip);
        if (!len) return n;
        ip += len;
        if (is_begin(f)) depth++;
        else if (f >> 28 == 0x2) {
            int is_else = (f >> 24 & 0xF) == 1;
            if (depth == 0 && (!is_else || stop_at_else)) return ip;
            if (!is_else) depth--;
        }
    }
    return n;
}

/* ---- memory ---- */

static int code_written;                             /* (the running cheat tried) */

static int mapped(uint64_t addr, int size, int write) {
    uint64_t base, msize;
    int state, perm;
    if (addr + (uint64_t)size < addr || addr + (uint64_t)size > guest_mem_size) return 0;
    kmem_query(addr, &base, &msize, &state, &perm);
    if (state == MEM_FREE || !(perm & PERM_R) || addr + (uint64_t)size > base + msize) return 0;
    if (write && (perm & PERM_X)) { code_written = 1; return 0; }
    return 1;
}

static uint64_t mask_of(unsigned w) { return w >= 8 ? ~0ull : (1ull << (w * 8)) - 1; }
static int width_ok(unsigned w) { return w == 1 || w == 2 || w == 4 || w == 8; }

static int tracing;                                  /* LAA_TRACE_CHEATS=n: every n-th frame, each read and write logged */

static int rd(uint64_t addr, unsigned w, uint64_t *v) {
    *v = 0;
    int ok = width_ok(w) && mapped(addr, (int)w, 0);
    if (ok) memcpy(v, guest_mem + addr, w);          /* (little-endian, as the Switch) */
    if (tracing) fprintf(stderr, "cheats: read %u at %#llx = %#llx%s\n", w, (unsigned long long)addr,
                         (unsigned long long)*v, ok ? "" : " (not mapped)");
    return ok;
}

static void wr(uint64_t addr, unsigned w, uint64_t v) {
    int ok = width_ok(w) && mapped(addr, (int)w, 1);
    if (ok) memcpy(guest_mem + addr, &v, w);
    if (tracing) fprintf(stderr, "cheats: write %u at %#llx = %#llx%s\n", w, (unsigned long long)addr,
                         (unsigned long long)v, ok ? "" : " (refused)");
}

static uint64_t region(unsigned m, uint64_t main_base) {
    switch (m) {
    case 0: return main_base;                        /* main NSO */
    case 1: return HEAP_BASE;
    case 2: return ALIAS_BASE;
    case 3: return 0x8000000;                        /* ASLR region: where the modules are loaded */
    default: return 0;                               /* 4: addresses as they are */
    }
}

static int compare(unsigned cond, uint64_t a, uint64_t b) {
    switch (cond) {
    case 1: return a > b;
    case 2: return a >= b;
    case 3: return a < b;
    case 4: return a <= b;
    case 5: return a == b;
    case 6: return a != b;
    default: return 0;
    }
}

static uint64_t arith(unsigned op, unsigned w, uint64_t a, uint64_t b) {
    uint64_t r;
    switch (op) {
    case 0: r = a + b; break;
    case 1: r = a - b; break;
    case 2: r = a * b; break;
    case 3: r = b < 64 ? a << b : 0; break;
    case 4: r = b < 64 ? a >> b : 0; break;
    case 5: r = a & b; break;
    case 6: r = a | b; break;
    case 7: r = ~a; break;
    case 8: r = a ^ b; break;
    case 9: r = a; break;
    case 10: case 11: case 12: case 13:              /* float: 4 = single, 8 = double */
        if (w == 4) {
            float x, y, z;
            uint32_t ua = (uint32_t)a, ub = (uint32_t)b, uz;
            memcpy(&x, &ua, 4); memcpy(&y, &ub, 4);
            z = op == 10 ? x + y : op == 11 ? x - y : op == 12 ? x * y : x / y;
            memcpy(&uz, &z, 4);
            return uz;
        } else if (w == 8) {
            double x, y, z;
            memcpy(&x, &a, 8); memcpy(&y, &b, 8);
            z = op == 10 ? x + y : op == 11 ? x - y : op == 12 ? x * y : x / y;
            memcpy(&r, &z, 8);
            return r;
        }
        return 0;
    default: r = 0;
    }
    return r & mask_of(w);
}

static uint64_t static_regs[256];                    /* (C3: kept between frames, shared by all cheats) */
static uint64_t prev_buttons;

static void run_one(const uint32_t *ops, int n, uint64_t main_base, uint64_t buttons) {
    uint64_t reg[16] = { 0 }, saved[16] = { 0 };
    int loop_top[16] = { 0 };
    int steps = 0;
    for (int ip = 0; ip < n && steps++ < MAX_STEPS;) {
        uint32_t f = ops[ip];
        int len = length(ops, n, ip);
        if (!len) return;
        const uint32_t *o = ops + ip;
        int next = ip + len;
        unsigned t = f >> 28, w = f >> 24 & 0xF;
        switch (t) {
        case 0x0: {                                  /* store a value: 0TMR00AA AAAAAAAA V(V) */
            uint64_t addr = region(f >> 20 & 0xF, main_base) + reg[f >> 16 & 0xF] + ((uint64_t)(f & 0xFF) << 32 | o[1]);
            uint64_t v = w == 8 ? (uint64_t)o[2] << 32 | o[3] : o[2];
            wr(addr, w, v);
            break;
        }
        case 0x1: {                                  /* if memory compares: 1TMCXrAA AAAAAAAA V(V) */
            uint64_t addr = region(f >> 20 & 0xF, main_base) + ((uint64_t)(f & 0xFF) << 32 | o[1]);
            if ((f >> 12 & 0xF) == 1) addr += reg[f >> 8 & 0xF];
            uint64_t v = w == 8 ? (uint64_t)o[2] << 32 | o[3] : o[2], m;
            int ok = rd(addr, w, &m) && compare(f >> 16 & 0xF, m, v & mask_of(w));
            if (!ok) next = skip_block(ops, n, next, 1);
            break;
        }
        case 0x2:                                    /* end, or else (reached from the true part: to the end) */
            if ((f >> 24 & 0xF) == 1) next = skip_block(ops, n, next, 0);
            break;
        case 0x3: {                                  /* loop: 300R0000 VVVVVVVV ... 310R0000 */
            unsigned r = f >> 16 & 0xF;
            if ((f >> 24 & 0xF) == 0) { reg[r] = o[1]; loop_top[r] = next; }
            else if (--reg[r] != 0) next = loop_top[r];
            break;
        }
        case 0x4:                                    /* register = value: 400R0000 VVVVVVVV VVVVVVVV */
            reg[f >> 16 & 0xF] = (uint64_t)o[1] << 32 | o[2];
            break;
        case 0x5: {                                  /* register = memory: 5TMRIsAA AAAAAAAA */
            unsigned r = f >> 16 & 0xF, kind = f >> 12 & 0xF, s = f >> 8 & 0xF;
            uint64_t rel = (uint64_t)(f & 0xFF) << 32 | o[1], addr;
            switch (kind) {
            case 0: addr = region(f >> 20 & 0xF, main_base) + rel; break;
            case 1: addr = reg[r] + rel; break;
            case 2: addr = reg[s] + rel; break;
            case 3: addr = region(f >> 20 & 0xF, main_base) + reg[s] + rel; break;
            default: return;
            }
            uint64_t v;
            rd(addr, w, &v);                         /* (unmapped: 0, as a failed read leaves nothing useful) */
            reg[r] = v;
            break;
        }
        case 0x6: {                                  /* store a value at a register's address: 6T0RIor0 V V */
            unsigned r = f >> 16 & 0xF;
            uint64_t addr = reg[r] + ((f >> 8 & 0xF) ? reg[f >> 4 & 0xF] : 0);
            wr(addr, w, (uint64_t)o[1] << 32 | o[2]);
            if (f >> 12 & 0xF) reg[r] += w;
            break;
        }
        case 0x7: {                                  /* register op= value (legacy): 7T0RC000 VVVVVVVV */
            unsigned r = f >> 16 & 0xF;
            reg[r] = arith(f >> 12 & 0xF, w, reg[r], o[1]);
            break;
        }
        case 0x8: {                                  /* if buttons held: 8kkkkkkk */
            uint64_t m = f & 0x0FFFFFFF;
            if ((buttons & m) != m) next = skip_block(ops, n, next, 1);
            break;
        }
        case 0x9: {                                  /* register = register op register/value: 9TCRS0s0 / 9TCRS100 V(V) */
            unsigned dst = f >> 16 & 0xF, a = f >> 12 & 0xF;
            uint64_t b = (f >> 8 & 0xF) ? (w == 8 ? (uint64_t)o[1] << 32 | o[2] : o[1]) : reg[f >> 4 & 0xF];
            reg[dst] = arith(f >> 20 & 0xF, w, reg[a], b);
            break;
        }
        case 0xA: {                                  /* store a register: ATSRIOxa (aaaaaaaa) */
            unsigned s = f >> 20 & 0xF, r = f >> 16 & 0xF, kind = f >> 8 & 0xF, x = f >> 4 & 0xF;
            uint64_t rel = len == 2 ? (uint64_t)(f & 0xF) << 32 | o[1] : 0, addr;
            switch (kind) {
            case 0: addr = reg[r]; break;
            case 1: addr = reg[r] + reg[x]; break;
            case 2: addr = reg[r] + rel; break;
            case 3: addr = region(x, main_base) + reg[r]; break;
            case 4: addr = region(x, main_base) + rel; break;
            case 5: addr = region(x, main_base) + reg[r] + rel; break;
            default: return;
            }
            wr(addr, w, reg[s]);
            if (f >> 12 & 0xF) reg[r] += w;
            break;
        }
        default: {
            unsigned t2 = f >> 24;
            if (t2 == 0xC0) {                        /* if register compares: C0TcSX.. */
                unsigned w2 = f >> 20 & 0xF, cond = f >> 16 & 0xF, s = f >> 12 & 0xF, x = f >> 8 & 0xF;
                uint64_t b = 0;
                int ok = 1;
                switch (x) {
                case 0: ok = rd(region(f >> 4 & 0xF, main_base) + ((uint64_t)(f & 0xF) << 32 | o[1]), w2, &b); break;
                case 1: ok = rd(region(f >> 4 & 0xF, main_base) + reg[f & 0xF], w2, &b); break;
                case 2: ok = rd(reg[f >> 4 & 0xF] + ((uint64_t)(f & 0xF) << 32 | o[1]), w2, &b); break;
                case 3: ok = rd(reg[f >> 4 & 0xF] + reg[f & 0xF], w2, &b); break;
                case 4: b = w2 == 8 ? (uint64_t)o[1] << 32 | o[2] : o[1]; break;
                case 5: b = reg[f >> 4 & 0xF]; break;
                }
                if (!ok || !compare(cond, reg[s] & mask_of(w2), b & mask_of(w2))) next = skip_block(ops, n, next, 1);
            } else if (t2 == 0xC1) {                 /* save/restore a register: C10D0Sx0 */
                unsigned d = f >> 16 & 0xF, s = f >> 8 & 0xF;
                switch (f >> 4 & 0xF) {
                case 0: reg[d] = saved[s]; break;
                case 1: saved[d] = reg[s]; break;
                case 2: saved[d] = 0; break;
                case 3: reg[d] = 0; break;
                }
            } else if (t2 == 0xC2) {                 /* the same for a mask of registers: C2x0XXXX */
                unsigned op = f >> 20 & 0xF;
                for (int i = 0; i < 16; i++)
                    if (f >> i & 1) {
                        if (op == 0) reg[i] = saved[i];
                        else if (op == 1) saved[i] = reg[i];
                        else if (op == 2) saved[i] = 0;
                        else if (op == 3) reg[i] = 0;
                    }
            } else if (t2 == 0xC3) {                 /* static registers: C3000XXx */
                unsigned idx = f >> 4 & 0xFF, r = f & 0xF;
                if (idx < 0x80) reg[r] = static_regs[idx]; else static_regs[idx] = reg[r];
            } else if (t2 == 0xC4) {                 /* if buttons: C4r00000 k k (r 0: once per press) */
                uint64_t m = (uint64_t)o[1] << 32 | o[2];
                int held = (buttons & m) == m, ok = (f >> 20 & 0xF) ? held : held && (prev_buttons & m) != m;
                if (!ok) next = skip_block(ops, n, next, 1);
            }
            /* (F: pausing, resuming, debug logs: nothing to do here) */
        }
        }
        ip = next;
    }
}

void cheats_run(uint64_t main_base, uint64_t buttons) {
    static long every = -1, frame;
    if (every < 0) every = getenv("LAA_TRACE_CHEATS") ? atol(getenv("LAA_TRACE_CHEATS")) : 0;
    tracing = every > 0 && frame++ % every == 0;
    pthread_mutex_lock(&lock);
    int any = 0;
    for (int i = 0; i < nentries; i++) any |= entries[i].c.on && !entries[i].c.master && !entries[i].c.bad;
    if (any) {
        for (int pass = 0; pass < 2; pass++)         /* (master codes first) */
            for (int i = 0; i < nentries; i++) {
                Entry *e = &entries[i];
                if (e->c.bad || e->c.master != (pass == 0) || (pass == 1 && !e->c.on)) continue;
                code_written = 0;
                if (tracing) fprintf(stderr, "cheats: running \"%s\" (buttons %#llx)\n", e->c.name, (unsigned long long)buttons);
                run_one(e->ops, e->nops, main_base, buttons);
                if (code_written && e->c.code_cheat) {
                    e->c.writes_code = 1;            /* (its code writes are built in, or wait for Build Game) */
                    if (!e->c.code_built_in && !e->c.master) {
                        static int said;
                        if (!said++) fprintf(stderr, "cheats: \"%s\" changes the game's code: not built in yet (Build Game)\n", e->c.name);
                    }
                } else if (code_written) {
                    e->c.writes_code = 1;
                    if (!e->c.master) e->c.on = 0;
                    fprintf(stderr, "cheats: \"%s\" changes the game's code, which can't be changed while it runs: off\n",
                            e->c.name);
                }
            }
    }
    prev_buttons = buttons;
    pthread_mutex_unlock(&lock);
}
