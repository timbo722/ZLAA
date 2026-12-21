/*
 * mods.c - the player's mods: finding them, which are on, what they change, merged files, data patches (mods.h).
 */
#define _GNU_SOURCE
#include "mods.h"
#include "cheats.h"
#include "guest_memory.h"
#include "mod_files.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_MODS 256

typedef struct {
    Mod m;
    char **paths;                 /* its romfs files, relative ("region_common/ui/Game.arc"), sorted */
    int npaths;
    long rank;                    /* when it was turned on: the later wins where mods change the same thing */
    ModChanges ch;                /* what its romfs files change (mods_analyse) */
} Entry;

static Entry list[MAX_MODS];
static int count;
static char folder[4096];
static char game_romfs[4096];
static char order_text[MAX_MODS * 260];

const char *mods_folder(void) {
    const char *d = getenv("LAA_MODS_DIR");
    if (d && *d) snprintf(folder, sizeof folder, "%s", d);
    else {
        const char *home = getenv("HOME");
        snprintf(folder, sizeof folder, "%s/.local/share/ZLAA/mods", home ? home : ".");
    }
    return folder;
}

static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }

static char *join(const char *a, const char *b) {
    char *r = malloc(strlen(a) + strlen(b) + 2);
    sprintf(r, "%s/%s", a, b);
    return r;
}

/* The first folder (breadth first, a few levels down) named `want` or, with `marker`, holding a child of that name */
static char *find_dir(const char *root, const char *want, const char *marker) {
    char *queue[512];
    int head = 0, tail = 0, depth[512];
    queue[tail] = strdup(root); depth[tail++] = 0;
    char *found = NULL;
    while (head < tail && !found) {
        char *dir = queue[head]; int dep = depth[head++];
        DIR *h = opendir(dir);
        struct dirent *e;
        while (h && (e = readdir(h)) != NULL && !found) {
            if (e->d_name[0] == '.') continue;
            char *full = join(dir, e->d_name);
            if (!is_dir(full)) { free(full); continue; }
            if (want && strcasecmp(e->d_name, want) == 0) { found = full; break; }
            if (marker && strcasecmp(e->d_name, marker) == 0) { found = strdup(dir); free(full); break; }
            if (dep < 6 && tail < 512) { queue[tail] = full; depth[tail++] = dep + 1; } else free(full);
        }
        if (h) closedir(h);
    }
    for (int k = 0; k < tail; k++) free(queue[k]);
    return found;
}

static void add_paths(Entry *e, const char *dir, const char *rel) {
    DIR *h = opendir(dir);
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) continue;
        char *full = join(dir, d->d_name);
        char *r = *rel ? join(rel, d->d_name) : strdup(d->d_name);
        if (is_dir(full)) { add_paths(e, full, r); free(r); }
        else {
            if (e->npaths % 64 == 0) e->paths = realloc(e->paths, (size_t)(e->npaths + 64) * sizeof *e->paths);
            e->paths[e->npaths++] = r;
        }
        free(full);
    }
    if (h) closedir(h);
}

static int count_patches(const char *dir) {
    int n = 0;
    DIR *h = opendir(dir);
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL) {
        size_t l = strlen(d->d_name);
        if ((l > 7 && strcasecmp(d->d_name + l - 7, ".pchtxt") == 0) || (l > 4 && strcasecmp(d->d_name + l - 4, ".ips") == 0)) n++;
    }
    if (h) closedir(h);
    return n;
}

/* Atmosphere's other layout for patches: atmosphere/exefs_patches/<name>/<build id>.ips: the first folder in an
 * "exefs_patches" folder (or that folder itself) that holds patch files */
static char *patches_dir(const char *root) {
    char *dir = find_dir(root, "exefs_patches", NULL);
    if (!dir || count_patches(dir)) return dir;
    DIR *h = opendir(dir);
    struct dirent *d;
    char *found = NULL;
    while (h && !found && (d = readdir(h)) != NULL) {
        if (d->d_name[0] == '.') continue;
        char *sub = join(dir, d->d_name);
        if (is_dir(sub) && count_patches(sub)) found = sub; else free(sub);
    }
    if (h) closedir(h);
    free(dir);
    return found;
}

static int cmp_str(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }
static int cmp_entry(const void *a, const void *b) { return strcasecmp(((const Entry *)a)->m.name, ((const Entry *)b)->m.name); }

static void clear(void) {
    for (int i = 0; i < count; i++) {
        free(list[i].m.romfs); free(list[i].m.exefs);
        for (int k = 0; k < list[i].npaths; k++) free(list[i].paths[k]);
        free(list[i].paths);
        mod_changes_free(&list[i].ch);
    }
    memset(list, 0, sizeof list);
    count = 0;
}

int mods_scan(void) {
    clear();
    DIR *h = opendir(mods_folder());
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL && count < MAX_MODS) {
        if (d->d_name[0] == '.' || strlen(d->d_name) >= sizeof list[0].m.name) continue;
        char *full = join(folder, d->d_name);
        if (!is_dir(full)) { free(full); continue; }
        Entry *e = &list[count];
        snprintf(e->m.name, sizeof e->m.name, "%s", d->d_name);
        e->m.romfs = find_dir(full, "romfs", NULL);
        if (!e->m.romfs) e->m.romfs = find_dir(full, NULL, "region_common");   /* (the game's folders without "romfs") */
        e->m.exefs = find_dir(full, "exefs", NULL);
        if (!e->m.exefs) e->m.exefs = patches_dir(full);
        if (e->m.romfs) add_paths(e, e->m.romfs, "");
        if (e->npaths) qsort(e->paths, (size_t)e->npaths, sizeof *e->paths, cmp_str);
        e->m.files = e->npaths;
        e->m.patch_files = e->m.exefs ? count_patches(e->m.exefs) : 0;
        e->m.on = 1;
        count++;
        free(full);
    }
    if (h) closedir(h);
    qsort(list, (size_t)count, sizeof *list, cmp_entry);

    /* LAA_MODS: the switches, in the order the mods were turned on ("1:name|0:name"); mods not named are new: on, after */
    for (int i = 0; i < count; i++) list[i].rank = 100000 + i;
    const char *cfg = getenv("LAA_MODS");
    long k = 0;
    for (const char *p = cfg ? cfg : ""; *p; k++) {
        const char *end = strchr(p, '|');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 2 && p[1] == ':')
            for (int i = 0; i < count; i++)
                if (strlen(list[i].m.name) == len - 2 && strncmp(list[i].m.name, p + 2, len - 2) == 0) {
                    list[i].m.on = p[0] != '0';
                    list[i].rank = k;
                    break;
                }
        p += len + (end ? 1 : 0);
    }
    return count;
}

int mods_count(void) { return count; }
Mod *mods_get(int i) { return i >= 0 && i < count ? &list[i].m : NULL; }

void mods_set_on(int i, int on) {
    if (i < 0 || i >= count || list[i].m.on == !!on) return;
    list[i].m.on = !!on;
    if (on) {                                            /* (turned on now: the latest) */
        long top = 0;
        for (int j = 0; j < count; j++) if (list[j].rank >= top) top = list[j].rank + 1;
        list[i].rank = top;
    }
}

int mods_later(int i, int j) { return i >= 0 && i < count && j >= 0 && j < count && list[i].rank > list[j].rank; }

static int by_rank[MAX_MODS];
static void rank_order(void) {                           /* by_rank: the mods from the first turned on to the last */
    for (int i = 0; i < count; i++) by_rank[i] = i;
    for (int a = 1; a < count; a++)
        for (int b = a; b > 0 && list[by_rank[b - 1]].rank > list[by_rank[b]].rank; b--) {
            int t = by_rank[b]; by_rank[b] = by_rank[b - 1]; by_rank[b - 1] = t;
        }
}

const char *mods_order(void) {
    order_text[0] = 0;
    rank_order();
    for (int r = 0; r < count; r++) {
        const Entry *e = &list[by_rank[r]];
        size_t l = strlen(order_text), n = strlen(e->m.name);
        if (l + n + 4 >= sizeof order_text) break;
        if (r) order_text[l++] = '|';
        order_text[l++] = e->m.on ? '1' : '0';
        order_text[l++] = ':';
        memcpy(order_text + l, e->m.name, n + 1);
    }
    return order_text;
}

/* ---- what the mods change (mod_files.h), kept in <mods>/.cache/<mod>.txt until its files or the game's change ---- */

/* rel's file in the game's romfs, its name matched ignoring case (as romfs.c does): 0 when there is one */
static int game_file(const char *rel, char *out, size_t size) {
    if (!*game_romfs) return -1;
    snprintf(out, size, "%s", game_romfs);
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        DIR *h = opendir(out);
        struct dirent *d;
        int found = 0;
        while (h && (d = readdir(h)) != NULL)
            if (strlen(d->d_name) == len && strncasecmp(d->d_name, p, len) == 0) {
                size_t l = strlen(out);
                snprintf(out + l, size - l, "/%s", d->d_name);
                found = 1;
                break;
            }
        if (h) closedir(h);
        if (!found) return -1;
        p += len + (slash ? 1 : 0);
    }
    return 0;
}

static void file_line(const Entry *e, const char *rel, char *out, size_t size) {
    char m[4600], g[4600];
    struct stat a, b;
    snprintf(m, sizeof m, "%s/%s", e->m.romfs, rel);
    int ga = game_file(rel, g, sizeof g) == 0 && stat(g, &b) == 0;
    if (stat(m, &a) != 0) memset(&a, 0, sizeof a);
    snprintf(out, size, "F %s\t%lld\t%lld\t%lld\t%lld", rel, (long long)a.st_size, (long long)a.st_mtime,
             ga ? (long long)b.st_size : -1LL, ga ? (long long)b.st_mtime : -1LL);
}

static int load_changes(Entry *e, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[4600], want[4600];
    int ok = fgets(line, sizeof line, f) && strcmp(line, "ZLAA mod changes 1\n") == 0, files = 0;
    while (ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (line[0] == 'G') ok = strcmp(line + 2, game_romfs) == 0;
        else if (line[0] == 'F') {
            ok = files < e->npaths;
            if (ok) { file_line(e, e->paths[files++], want, sizeof want); ok = strcmp(line, want) == 0; }
        } else if (line[0] == 'K') {
            char *tab = strchr(line, '\t');
            if (tab) { *tab = 0; mod_changes_add(&e->ch, tab + 1, strtoull(line + 2, NULL, 16)); }
        }
    }
    fclose(f);
    if (!ok || files != e->npaths) { mod_changes_free(&e->ch); return -1; }
    return 0;
}

static void save_changes(const Entry *e, const char *path) {
    char tmp[4800], line[4600];
    snprintf(tmp, sizeof tmp, "%s/.cache", folder);
    mkdir(tmp, 0777);
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "ZLAA mod changes 1\nG %s\n", game_romfs);
    for (int k = 0; k < e->npaths; k++) { file_line(e, e->paths[k], line, sizeof line); fprintf(f, "%s\n", line); }
    for (int k = 0; k < e->ch.n; k++) fprintf(f, "K %016llx\t%s\n", (unsigned long long)e->ch.c[k].hash, e->ch.c[k].key);
    if (fclose(f) == 0) rename(tmp, path); else unlink(tmp);
}

void mods_analyse(const char *romfs_dir) {
    snprintf(game_romfs, sizeof game_romfs, "%s", romfs_dir ? romfs_dir : "");
    for (int i = 0; i < count; i++) {
        Entry *e = &list[i];
        if (e->ch.n || !e->npaths) continue;
        char path[4400];
        snprintf(path, sizeof path, "%s/.cache/%s.txt", folder, e->m.name);
        if (load_changes(e, path) == 0) continue;
        for (int k = 0; k < e->npaths; k++) {
            char m[4600], g[4600];
            snprintf(m, sizeof m, "%s/%s", e->m.romfs, e->paths[k]);
            mod_file_changes(e->paths[k], game_file(e->paths[k], g, sizeof g) == 0 ? g : NULL, m, &e->ch);
        }
        printf("mods: %s: %d changes\n", e->m.name, e->ch.n);
        save_changes(e, path);
    }
}

static const ModChange *find_change(const Entry *e, const char *key) {
    for (int k = 0; k < e->ch.n; k++) if (strcasecmp(e->ch.c[k].key, key) == 0) return &e->ch.c[k];
    return NULL;
}

/* ---- in plain words: what a list of changes is about ---- */

enum { C_LINK, C_SHIELD, C_ENEMIES, C_CHARACTERS, C_ITEMS, C_MODELS, C_PICTURES, C_HUD, C_FONTS, C_TEXT, C_SOUND,
       C_EFFECTS, C_SHADERS, C_EVENTS, C_WORLD, C_MOVIES, C_DATA, C_OTHER, C_COUNT };
static const char *const kinds[C_COUNT] = { "Link's model", "the shield", "enemies", "characters", "items", "models",
    "HUD pictures", "HUD and menus", "fonts", "text", "sounds and music", "effects", "shaders", "events", "the world",
    "movies", "game data", "other files" };

static int kind_of(const char *key) {
    char k[1024];
    snprintf(k, sizeof k, "%s", key);
    for (char *p = k; *p; p++) *p = (char)tolower((unsigned char)*p);
    int parts = 0;
    for (const char *p = k; *p; p++) parts += *p == '|';
    char *bar = strchr(k, '|');
    if (bar) *bar = 0;
    /* the folder after region_common/ or regionXX/common/; regionXX/<language>/ is the text */
    char *seg = k, *folder_name = NULL;
    if (strncmp(seg, "region_common/", 14) == 0) folder_name = seg + 14;
    else if (strncmp(seg, "region", 6) == 0 && strchr(seg, '/')) {
        char *rest = strchr(seg, '/') + 1;
        if (strncmp(rest, "common/", 7) == 0) folder_name = rest + 7;
        else return C_TEXT;
    } else folder_name = seg;
    const char *base = strrchr(k, '/') ? strrchr(k, '/') + 1 : k;
    size_t bl = strlen(base);
    if (bl > 6 && strcmp(base + bl - 6, ".bffnt") == 0) return C_FONTS;
    if (strncmp(folder_name, "actor/", 6) == 0) {
        if (strncmp(base, "player", 6) == 0) return C_LINK;
        if (strstr(base, "shield")) return C_SHIELD;
        if (strncmp(base, "enemy", 5) == 0 || strncmp(base, "boss", 4) == 0) return C_ENEMIES;
        if (strncmp(base, "npc", 3) == 0) return C_CHARACTERS;
        if (strncmp(base, "item", 4) == 0 || strncmp(base, "prize", 5) == 0) return C_ITEMS;
        return C_MODELS;
    }
    if (strncmp(folder_name, "ui/", 3) == 0)
        return parts == 2 || (parts == 1 && bl > 5 && strcmp(base + bl - 5, ".bntx") == 0) ? C_PICTURES : C_HUD;
    static const struct { const char *dir; int kind; } dirs[] = { { "audio/", C_SOUND }, { "effect/", C_EFFECTS },
        { "shader/", C_SHADERS }, { "event/", C_EVENTS }, { "level/", C_WORLD }, { "map/", C_WORLD },
        { "movie/", C_MOVIES }, { "datasheets/", C_DATA } };
    for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++)
        if (strncmp(folder_name, dirs[d].dir, strlen(dirs[d].dir)) == 0) return dirs[d].kind;
    return C_OTHER;
}

/* "Link's model, the shield and 2 HUD pictures" (pictures counted by name: the same picture in two regions is one) */
static void words(const char *const *keys, int n, const char *extra, char *out, int size) {
    int have[C_COUNT] = { 0 };
    char **pics = NULL;
    int npics = 0;
    for (int i = 0; i < n; i++) {
        int kind = kind_of(keys[i]);
        have[kind] = 1;
        if (kind != C_PICTURES) continue;
        const char *name = strrchr(keys[i], '|') + 1;
        int seen = 0;
        for (int p = 0; p < npics && !seen; p++) seen = strcmp(pics[p], name) == 0;
        if (!seen) { pics = realloc(pics, (size_t)(npics + 1) * sizeof *pics); pics[npics++] = (char *)name; }
    }
    const char *parts[C_COUNT + 1];
    char pic[64];
    int np = 0;
    for (int k = 0; k < C_COUNT; k++) {
        if (!have[k]) continue;
        if (k == C_PICTURES) { snprintf(pic, sizeof pic, "%d HUD picture%s", npics, npics == 1 ? "" : "s"); parts[np++] = pic; }
        else parts[np++] = kinds[k];
    }
    if (extra) parts[np++] = extra;
    out[0] = 0;
    for (int k = 0; k < np; k++) {
        size_t l = strlen(out);
        snprintf(out + l, (size_t)size - l, "%s%s", k == 0 ? "" : k == np - 1 ? " and " : ", ", parts[k]);
    }
    free(pics);
}

void mods_describe(int i, char *out, int size) {
    out[0] = 0;
    if (i < 0 || i >= count) return;
    const Entry *e = &list[i];
    const char **keys = malloc((size_t)(e->ch.n + 1) * sizeof *keys);
    for (int k = 0; k < e->ch.n; k++) keys[k] = e->ch.c[k].key;
    words(keys, e->ch.n, e->m.data_patches ? "a game setting" : NULL, out, size);
    free(keys);
}

int mods_overlap(int i, int j, char *what, int size) {
    if (what && size) what[0] = 0;
    if (i < 0 || i >= count || j < 0 || j >= count || i == j) return 0;
    const Entry *a = &list[i], *b = &list[j];
    const char **keys = malloc((size_t)(a->ch.n + 1) * sizeof *keys);
    int n = 0;
    for (int k = 0; k < a->ch.n; k++) {
        const ModChange *o = find_change(b, a->ch.c[k].key);
        if (o && o->hash != a->ch.c[k].hash) keys[n++] = a->ch.c[k].key;
    }
    if (n && what) words(keys, n, NULL, what, size);
    free(keys);
    return n;
}

int mods_overridden(int i, int *total) {
    *total = 0;
    if (i < 0 || i >= count) return 0;
    const Entry *a = &list[i];
    int n = 0;
    *total = a->ch.n;
    for (int k = 0; k < a->ch.n; k++)
        for (int j = 0; j < count; j++) {
            const ModChange *o = j != i && list[j].m.on && list[j].rank > a->rank ? find_change(&list[j], a->ch.c[k].key) : NULL;
            if (o && o->hash != a->ch.c[k].hash) { n++; break; }
        }
    return n;
}

/* ---- merged files: where several mods that are on change parts of the same file ---- */

static void remove_stale(const char *dir, const char *rel, char **keep, int nkeep) {
    DIR *h = opendir(dir);
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) continue;
        char *full = join(dir, d->d_name), *r = *rel ? join(rel, d->d_name) : strdup(d->d_name);
        if (is_dir(full)) { remove_stale(full, r, keep, nkeep); rmdir(full); }
        else {
            int k = 0;
            while (k < nkeep && strcmp(keep[k], r) != 0) k++;
            if (k == nkeep) unlink(full);
        }
        free(full);
        free(r);
    }
    if (h) closedir(h);
}

static void make_parents(const char *path) {
    char p[4600];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
}

int mods_merge(char *root, int size) {
    snprintf(root, (size_t)size, "%s/.merged/romfs", folder);
    rank_order();
    char **files = NULL;
    int nfiles = 0;
    for (int r = 0; r < count; r++) {                    /* the files some mod that is on changes only a part of */
        const Entry *e = &list[by_rank[r]];
        if (!e->m.on) continue;
        for (int k = 0; k < e->ch.n; k++) {
            const char *key = e->ch.c[k].key, *bar = strchr(key, '|');
            if (!bar) continue;
            int seen = 0;
            for (int f = 0; f < nfiles && !seen; f++) seen = strlen(files[f]) == (size_t)(bar - key) && strncasecmp(files[f], key, (size_t)(bar - key)) == 0;
            if (!seen) { files = realloc(files, (size_t)(nfiles + 1) * sizeof *files); files[nfiles++] = strndup(key, (size_t)(bar - key)); }
        }
    }
    char **keep = NULL;
    int nkeep = 0, made = 0;
    for (int f = 0; f < nfiles; f++) {
        const char *srcs[MAX_MODS];
        char *own[MAX_MODS], sig[16384], game[4600], out[4600], line[4800];
        int n = 0;
        for (int r = 0; r < count; r++) {                /* every mod that is on with this file, first turned on first */
            const Entry *e = &list[by_rank[r]];
            const char *p = files[f];
            char **hit = e->m.on && e->npaths ? bsearch(&p, e->paths, (size_t)e->npaths, sizeof *e->paths, cmp_str) : NULL;
            if (hit) { own[n] = join(e->m.romfs, *hit); srcs[n] = own[n]; n++; }
        }
        if (n >= 2 && game_file(files[f], game, sizeof game) == 0) {
            struct stat st;
            snprintf(sig, sizeof sig, "%s", game);
            for (int k = 0; k <= n; k++) {
                const char *p = k ? srcs[k - 1] : game;
                if (stat(p, &st) != 0) memset(&st, 0, sizeof st);
                snprintf(line, sizeof line, "\n%s\t%lld\t%lld", p, (long long)st.st_size, (long long)st.st_mtime);
                strncat(sig, line, sizeof sig - strlen(sig) - 1);
            }
            snprintf(out, sizeof out, "%s/%s", root, files[f]);
            char sigpath[4700], old[16384] = "";
            snprintf(sigpath, sizeof sigpath, "%s/.merged/%s", folder, files[f]);
            for (char *s = sigpath + strlen(folder) + 9; *s; s++) if (*s == '/') *s = '_';
            strncat(sigpath, ".txt", sizeof sigpath - strlen(sigpath) - 1);
            FILE *sf = fopen(sigpath, "r");
            if (sf) { size_t l = fread(old, 1, sizeof old - 1, sf); old[l] = 0; fclose(sf); }
            int fresh = strcmp(old, sig) == 0 && access(out, R_OK) == 0;
            if (!fresh) {
                make_parents(out);
                make_parents(sigpath);
                if (mod_file_merge(game, srcs, n, out) == 0) {
                    if ((sf = fopen(sigpath, "w")) != NULL) { fputs(sig, sf); fclose(sf); }
                    fresh = 1;
                    printf("mods: merged %s from %d mods\n", files[f], n);
                } else printf("mods: %s can't be merged: the mod turned on last is used\n", files[f]);
            }
            if (fresh) { keep = realloc(keep, (size_t)(nkeep + 1) * sizeof *keep); keep[nkeep++] = files[f]; made++; }
        }
        for (int k = 0; k < n; k++) free(own[k]);
    }
    remove_stale(root, "", keep, nkeep);                 /* (merged files no combination of mods needs now) */
    for (int f = 0; f < nfiles; f++) free(files[f]);
    free(files);
    free(keep);
    return made;
}

/* Every file under dir as "relative path<TAB>size", sorted */
static void tree(const char *dir, const char *rel, char ***out, int *n) {
    DIR *h = opendir(dir);
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) continue;
        char *full = join(dir, d->d_name);
        char *r = *rel ? join(rel, d->d_name) : strdup(d->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) tree(full, r, out, n);
        else if (stat(full, &st) == 0) {
            if (*n % 64 == 0) *out = realloc(*out, (size_t)(*n + 64) * sizeof **out);
            char *line = malloc(strlen(r) + 24);
            sprintf(line, "%s\t%lld", r, (long long)st.st_size);
            (*out)[(*n)++] = line;
        }
        free(r);
        free(full);
    }
    if (h) closedir(h);
    if (!*rel && *n) qsort(*out, (size_t)*n, sizeof **out, cmp_str);
}

static void free_tree(char **t, int n) { for (int k = 0; k < n; k++) free(t[k]); free(t); }

const char *mods_same(const char *dir) {
    char **a = NULL;
    int na = 0;
    tree(dir, "", &a, &na);
    const char *found = NULL;
    for (int i = 0; i < count && !found && na; i++) {
        char *mdir = join(folder, list[i].m.name), **b = NULL;
        int nb = 0;
        tree(mdir, "", &b, &nb);
        if (nb == na) {
            int k = 0;
            while (k < na && strcmp(a[k], b[k]) == 0) k++;
            if (k == na) found = list[i].m.name;
        }
        free_tree(b, nb);
        free(mdir);
    }
    free_tree(a, na);
    return found;
}

int mods_romfs_roots(const char **roots, int *which, int max) {
    int n = 0;
    rank_order();
    for (int r = count - 1; r >= 0 && n < max; r--) {   /* (the last turned on first: the first layer wins) */
        int i = by_rank[r];
        if (list[i].m.on && list[i].m.romfs) { roots[n] = list[i].m.romfs; which[n++] = i; }
    }
    return n;
}

/* ---- patches ---- */

typedef struct { uint64_t off; uint8_t *bytes; size_t len; } Patch;
typedef struct { Patch *p; int n; char build_id[65]; } PatchFile;

static void add_patch(PatchFile *f, uint64_t off, const uint8_t *b, size_t len) {
    if (!len) return;
    if (f->n % 32 == 0) f->p = realloc(f->p, (size_t)(f->n + 32) * sizeof *f->p);
    f->p[f->n].off = off;
    f->p[f->n].bytes = malloc(len);
    memcpy(f->p[f->n].bytes, b, len);
    f->p[f->n++].len = len;
}

static uint8_t *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) { b[n] = 0; *len = (size_t)n; }
    return b;
}

static int hexval(int c) { return isdigit(c) ? c - '0' : isxdigit(c) ? tolower(c) - 'a' + 10 : -1; }

/* IPSwitch text patches: "@nsobid-<id>", "@flag offset_shift n", "@enabled"/"@disabled", "@stop",
 * "@little-endian"/"@big-endian", lines "<hex offset> <hex bytes | "text">", // comments. The offsets are the
 * NSO file's (its 0x100-byte header included) after the shift. */
static int parse_pchtxt(char *text, PatchFile *f) {
    int enabled = 0, little = 0;
    long shift = 0;
    for (char *line = strtok(text, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        while (isspace((unsigned char)*line)) line++;
        if (!*line || (line[0] == '/' && line[1] == '/')) continue;
        if (strncasecmp(line, "@nsobid-", 8) == 0) {
            int k = 0;
            for (char *p = line + 8; isxdigit((unsigned char)*p) && k < 64; p++) f->build_id[k++] = (char)toupper(*p);
            f->build_id[k] = 0;
        } else if (strncasecmp(line, "@flag", 5) == 0) {
            char key[64]; char val[64];
            if (sscanf(line + 5, "%63s %63s", key, val) == 2 && strcmp(key, "offset_shift") == 0) shift = strtol(val, NULL, 0);
        } else if (strncasecmp(line, "@enabled", 8) == 0) enabled = 1;
        else if (strncasecmp(line, "@disabled", 9) == 0) enabled = 0;
        else if (strncasecmp(line, "@stop", 5) == 0) break;
        else if (strncasecmp(line, "@little-endian", 14) == 0) little = 1;
        else if (strncasecmp(line, "@big-endian", 11) == 0) little = 0;
        else if (line[0] == '@') continue;
        else if (enabled && isxdigit((unsigned char)line[0])) {
            char *p;
            uint64_t off = strtoull(line, &p, 16);
            if (!isspace((unsigned char)*p)) continue;      /* (not a patch line) */
            while (isspace((unsigned char)*p)) p++;
            uint8_t bytes[4096];
            size_t n = 0;
            if (*p == '"') {
                for (p++; *p && *p != '"' && n < sizeof bytes; p++) {
                    int c = (unsigned char)*p;
                    if (c == '\\' && p[1]) {
                        p++;
                        c = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'r' ? '\r' : *p == '0' ? 0 : (unsigned char)*p;
                    }
                    bytes[n++] = (uint8_t)c;
                }
            } else {
                while (hexval(p[0]) >= 0 && hexval(p[1]) >= 0 && n < sizeof bytes) {
                    bytes[n++] = (uint8_t)(hexval(p[0]) << 4 | hexval(p[1]));
                    p += 2;
                }
                if (little)
                    for (size_t a = 0, b = n ? n - 1 : 0; a < b; a++, b--) { uint8_t t = bytes[a]; bytes[a] = bytes[b]; bytes[b] = t; }
            }
            if ((long)off + shift < 0x100) return -1;
            add_patch(f, (uint64_t)((long)off + shift) - 0x100, bytes, n);
        }
    }
    return 0;
}

/* IPS ("PATCH" ... "EOF": 24-bit offsets) and IPS32 ("IPS32" ... "EEOF"); offsets in the NSO file */
static int parse_ips(const uint8_t *b, size_t len, PatchFile *f) {
    int wide = len >= 5 && memcmp(b, "IPS32", 5) == 0;
    if (!wide && !(len >= 5 && memcmp(b, "PATCH", 5) == 0)) return -1;
    size_t at = 5, ow = wide ? 4 : 3;
    for (;;) {
        if (at + ow > len) return -1;
        if (!wide && memcmp(b + at, "EOF", 3) == 0) return 0;
        if (wide && at + 4 <= len && memcmp(b + at, "EEOF", 4) == 0) return 0;
        uint64_t off = 0;
        for (size_t k = 0; k < ow; k++) off = off << 8 | b[at + k];
        at += ow;
        if (at + 2 > len) return -1;
        size_t size = (size_t)b[at] << 8 | b[at + 1];
        at += 2;
        if (off < 0x100) return -1;
        if (size) {
            if (at + size > len) return -1;
            add_patch(f, off - 0x100, b + at, size);
            at += size;
        } else {                                       /* run: a count and one byte */
            if (at + 3 > len) return -1;
            size_t run = (size_t)b[at] << 8 | b[at + 1];
            uint8_t *fill = malloc(run ? run : 1);
            memset(fill, b[at + 2], run);
            add_patch(f, off - 0x100, fill, run);
            free(fill);
            at += 3;
        }
    }
}

static const GameModule *module_for(const GameImage *img, const char *id) {
    size_t l = strlen(id);
    while (l > 0 && id[l - 1] == '0') l--;           /* (ids are often written without their trailing zeros) */
    if (l < 8) return NULL;
    for (int k = 0; k < img->count; k++) {
        char hex[65];
        for (int b = 0; b < 32; b++) sprintf(hex + 2 * b, "%02X", img->mods[k].build_id[b]);
        if (strncasecmp(hex, id, l) == 0) return &img->mods[k];
    }
    return NULL;
}

/* Code patches ZLAA recognises and doesn't need: "Stable 60fps" (GameBanana) turns the two calls that count missed
 * vsyncs into NOPs, so the game never drops into its 30 fps mode; ZLAA keeps the game at 60 fps anyway */
static const struct { const char *build; uint64_t off[2]; } fps60[] = {
    { "AE16F71E002AF8CB", { 0x1019608, 0x1019628 } },     /* 1.0.0 */
    { "909E904AF78AC1B8", { 0x10196D8, 0x10196F8 } },     /* 1.0.1 (and 1.1.0: the same main) */
};

static int is_fps60(const GameModule *gm, const PatchFile *f) {
    char id[17];
    for (int b = 0; b < 8; b++) sprintf(id + 2 * b, "%02X", gm->build_id[b]);
    for (size_t k = 0; k < sizeof fps60 / sizeof *fps60; k++) {
        if (strcmp(id, fps60[k].build) != 0 || f->n != 2) continue;
        int hits = 0;
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++)
                hits += f->p[i].off == fps60[k].off[j] && f->p[i].len == 4 && !memcmp(f->p[i].bytes, "\x1f\x20\x03\xd5", 4);
        if (hits == 2) return 1;
    }
    return 0;
}

/* Patches that set the game's width themselves (the GameBanana Ultrawide mods): they change the instruction that loads
 * the projection's aspect, the one Fill Screen reads (recomp.py WIDE_SITES). Still built in: the help says Fill Screen
 * does the same */
static int sets_width(const GameModule *gm, const PatchFile *f) {
    char id[17];
    for (int b = 0; b < 8; b++) sprintf(id + 2 * b, "%02X", gm->build_id[b]);
    if (strcmp(id, "AE16F71E002AF8CB") != 0 && strcmp(id, "909E904AF78AC1B8") != 0) return 0;
    for (int k = 0; k < f->n; k++)
        if (f->p[k].off < 0x1092C + 4 && f->p[k].off + f->p[k].len > 0x1092C) return 1;
    return 0;
}

/* What a patch file does with these game files */
enum { PF_DATA, PF_CODE, PF_NOT_NEEDED, PF_OTHER, PF_BAD };

static int cmp_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* The .pchtxt / .ips files in dir, sorted by name (the order they are applied in): n names, each malloc'd */
static char **patch_names(const char *dir, int *n) {
    char **names = NULL;
    *n = 0;
    DIR *h = dir ? opendir(dir) : NULL;
    struct dirent *d;
    while (h && (d = readdir(h)) != NULL) {
        size_t l = strlen(d->d_name);
        if (!(l > 7 && strcasecmp(d->d_name + l - 7, ".pchtxt") == 0) && !(l > 4 && strcasecmp(d->d_name + l - 4, ".ips") == 0)) continue;
        if (*n % 16 == 0) names = realloc(names, (size_t)(*n + 16) * sizeof *names);
        names[(*n)++] = strdup(d->d_name);
    }
    if (h) closedir(h);
    if (*n) qsort(names, (size_t)*n, sizeof *names, cmp_name);
    return names;
}

/* Reads and sorts out one patch file: PF_*, its patches in f, its module in *gm, its bytes in *raw (freed by the caller,
 * with f's patches). Code = a patch in the module's .text (the 60 fps patch aside); a patch past the module's data
 * can't be placed: the whole file is PF_BAD. tools/pc/zlaa_build.py (recompiler/patches.py) sorts them the same way. */
static int read_patch_file(const char *dir, const char *name, const GameImage *img, PatchFile *f, const GameModule **gm,
                           uint8_t **raw, size_t *rawlen) {
    size_t l = strlen(name);
    int txt = l > 7 && strcasecmp(name + l - 7, ".pchtxt") == 0;
    char *path = join(dir, name);
    uint8_t *b = read_all(path, rawlen);
    free(path);
    *raw = b;
    *gm = NULL;
    memset(f, 0, sizeof *f);
    if (!b) return PF_BAD;
    int ok;
    if (txt) {
        char *text = malloc(*rawlen + 1);             /* (strtok writes into it: the bytes stay as they were) */
        memcpy(text, b, *rawlen + 1);
        ok = parse_pchtxt(text, f);
        free(text);
    } else {
        ok = parse_ips(b, *rawlen, f);
        int k = 0;                                     /* the build id is the file's name */
        for (const char *p = name; isxdigit((unsigned char)*p) && k < 64; p++) f->build_id[k++] = (char)toupper(*p);
        f->build_id[k] = 0;
    }
    if (ok != 0) return PF_BAD;
    if (!(*gm = module_for(img, f->build_id))) return PF_OTHER;
    int code = 0;
    uint64_t data_end = (uint64_t)(*gm)->data_off + (*gm)->data_size, text_end = (uint64_t)(*gm)->text_off + (*gm)->text_size;
    for (int k = 0; k < f->n; k++) {
        uint64_t a = f->p[k].off, len = f->p[k].len;
        if (a > data_end || len > data_end - a) return PF_BAD;   /* (never a + len: it could wrap) */
        if (a < text_end && a + len > (*gm)->text_off) code++;
    }
    return !code ? PF_DATA : is_fps60(*gm, f) ? PF_NOT_NEEDED : PF_CODE;
}

static void free_patch_file(PatchFile *f, uint8_t *raw) {
    for (int k = 0; k < f->n; k++) free(f->p[k].bytes);
    free(f->p);
    free(raw);
}

static int code_built_in = -1;                       /* the game code loaded has the code patches of the mods that are on */
void mods_code_built_in(int yes) { code_built_in = yes; }

/* One mod's patch files against the game's modules: data patches written into memory (dry = 0), or only counted (the menu) */
static void patch_mod(Mod *m, const GameImage *img, int dry) {
    m->data_patches = m->code_files = m->other_files = m->not_needed = m->sets_width = 0;
    int n;
    char **names = patch_names(m->exefs, &n);
    for (int i = 0; i < n; i++) {
        PatchFile f;
        const GameModule *gm;
        uint8_t *raw;
        size_t len;
        int kind = read_patch_file(m->exefs, names[i], img, &f, &gm, &raw, &len);
        if (kind == PF_BAD) {
            m->other_files++;
            if (!dry) printf("mods: %s: %s can't be read (or patches outside its module): skipped\n", m->name, names[i]);
        } else if (kind == PF_OTHER) {
            m->other_files++;                          /* (another version's patches: quietly not ours) */
        } else if (kind == PF_NOT_NEEDED) {
            m->not_needed++;
            if (!dry) printf("mods: %s: %s is the 60 fps patch: not needed (ZLAA keeps the game at 60 fps)\n", m->name, names[i]);
        } else if (kind == PF_CODE) {
            m->code_files++;
            m->sets_width += sets_width(gm, &f);
            if (!dry) printf("mods: %s: %s changes the game's code (%d patches): %s\n", m->name, names[i], f.n,
                             code_built_in == 1 ? "built into the game code" : "not built into the game code yet "
                             "(Build Game): skipped");
        } else {
            if (!dry) for (int k = 0; k < f.n; k++) memcpy(guest_mem + gm->base + f.p[k].off, f.p[k].bytes, f.p[k].len);
            m->data_patches += f.n;
            if (!dry) printf("mods: %s: %s: %d data patches in %s\n", m->name, names[i], f.n, gm->name);
        }
        free_patch_file(&f, raw);
        free(names[i]);
    }
    free(names);
}

void mods_patch(const GameImage *img) {
    rank_order();
    for (int r = 0; r < count; r++)                      /* (the last turned on writes last) */
        if (list[by_rank[r]].m.on && list[by_rank[r]].m.exefs) patch_mod(&list[by_rank[r]].m, img, 0);
}

/* The modules' headers only (names, segments, build ids) of the game files in exefs_dir */
static void read_headers(const char *exefs_dir, GameImage *img) {
    static const char *const names[] = { "rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5",
                                         "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk" };
    memset(img, 0, sizeof *img);
    for (size_t k = 0; k < sizeof names / sizeof *names && exefs_dir && img->count < MAX_MODULES; k++) {
        char *path = join(exefs_dir, names[k]);
        FILE *f = fopen(path, "rb");
        uint8_t h[0x100];
        if (f && fread(h, 1, sizeof h, f) == sizeof h && memcmp(h, "NSO0", 4) == 0) {
            GameModule *m = &img->mods[img->count++];
            snprintf(m->name, sizeof m->name, "%s", names[k]);
            uint32_t v[6];
            for (int s = 0; s < 3; s++) { memcpy(&v[2 * s], h + 0x14 + 0x10 * s, 4); memcpy(&v[2 * s + 1], h + 0x18 + 0x10 * s, 4); }
            m->text_off = v[0]; m->text_size = v[1]; m->ro_off = v[2]; m->ro_size = v[3]; m->data_off = v[4]; m->data_size = v[5];
            memcpy(m->build_id, h + 0x40, 32);
        }
        if (f) fclose(f);
        free(path);
    }
}

/* The menu: what each mod's patches would do with the game files in exefs_dir (only the modules' headers read) */
void mods_check(const char *exefs_dir) {
    GameImage img;
    read_headers(exefs_dir, &img);
    for (int i = 0; i < count; i++)
        if (list[i].m.exefs) patch_mod(&list[i].m, &img, 1);
}

/* FNV-1a, 64 bits (recompiler/patches.py has the same) */
static uint64_t fnv1a(const void *p, size_t n, uint64_t h) {
    for (size_t k = 0; k < n; k++) h = (h ^ ((const uint8_t *)p)[k]) * 0x100000001b3ull;
    return h;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int last_code_mods, last_code_cheats;
void mods_code_counts(int *code_mods, int *code_cheats) { *code_mods = last_code_mods; *code_cheats = last_code_cheats; }
int mods_code_is_built_in(void) { return code_built_in; }

int mods_code(const char *exefs_dir, char **paths, int max, char key[9]) {
    GameImage img;
    read_headers(exefs_dir, &img);
    rank_order();
    uint64_t hashes[256];
    int n = 0, total = 0;
    for (int r = 0; r < count; r++) {                  /* (the first turned on first: a later one's bytes win) */
        Mod *m = &list[by_rank[r]].m;
        if (!m->on || !m->exefs) continue;
        int nn;
        char **names = patch_names(m->exefs, &nn);
        for (int i = 0; i < nn; i++) {
            PatchFile f;
            const GameModule *gm;
            uint8_t *raw;
            size_t len;
            if (read_patch_file(m->exefs, names[i], &img, &f, &gm, &raw, &len) == PF_CODE && total < 256) {
                hashes[total++] = fnv1a(raw, len, 0xcbf29ce484222325ull);
                if (paths && n < max) paths[n++] = join(m->exefs, names[i]);
            }
            free_patch_file(&f, raw);
            free(names[i]);
        }
        free(names);
    }
    last_code_mods = total;
    char dir[4300], id[17];                            /* the code cheats that are on (cheats.c), after the mods */
    for (int b = 0; b < 8; b++) sprintf(id + 2 * b, "%02X", img.count > 1 ? img.mods[1].build_id[b] : 0);
    cheats_code_folder(id, dir, sizeof dir);
    int nn;
    char **names = img.count > 1 && strcmp(img.mods[1].name, "main") == 0 ? patch_names(dir, &nn) : NULL;
    for (int i = 0; names && i < nn; i++) {
        PatchFile f;
        const GameModule *gm;
        uint8_t *raw;
        size_t len;
        if (read_patch_file(dir, names[i], &img, &f, &gm, &raw, &len) == PF_CODE && total < 256) {
            hashes[total++] = fnv1a(raw, len, 0xcbf29ce484222325ull);
            if (paths && n < max) paths[n++] = join(dir, names[i]);
        }
        free_patch_file(&f, raw);
        free(names[i]);
    }
    free(names);
    last_code_cheats = total - last_code_mods;
    key[0] = 0;
    if (total) {                                       /* (the files' contents, in any order: the same key) */
        qsort(hashes, (size_t)total, sizeof *hashes, cmp_u64);
        uint64_t h = 0xcbf29ce484222325ull;
        for (int k = 0; k < total; k++) {
            char hex[18];
            snprintf(hex, sizeof hex, "%016llX,", (unsigned long long)hashes[k]);
            h = fnv1a(hex, 17, h);
        }
        snprintf(key, 9, "%08X", (unsigned)(h >> 32));
    }
    return n;
}
