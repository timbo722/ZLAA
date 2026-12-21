/*
 * mod_files.h - what a mod's file changes in the game's file, and one file made from several mods' versions.
 *
 * Mods replace whole files, but many change only a part of one: a few pictures of the HUD's texture file inside
 * ui/Game.arc, say. So a change is named down to what changed: "path" (the whole file), "path|entry" (a file inside a
 * SARC archive, the game's bundle format), "path|entry|texture" or "path|texture" (one picture inside a BNTX file,
 * the game's texture bundle). Two mods whose changes
 * have no name in common (or the same bytes under it) can be merged into one file that has both.
 */
#ifndef MOD_FILES_H
#define MOD_FILES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *key;
    uint64_t hash;                /* of the mod's version; 0: the mod leaves it out */
} ModChange;

typedef struct {
    ModChange *c;
    int n;
} ModChanges;

uint64_t mod_hash(const void *p, size_t n);

/* Adds what the mod's file changes in the game's file (game_path NULL or missing: a new file) */
void mod_file_changes(const char *rel, const char *game_path, const char *mod_path, ModChanges *out);
void mod_changes_add(ModChanges *out, const char *key, uint64_t hash);
void mod_changes_free(ModChanges *c);

/* One file from the game's and n mods' versions (the last wins where they change the same thing): 0, or -1 when the
 * files can't be merged (not SARC/BNTX, or laid out differently) */
int mod_file_merge(const char *game_path, const char *const *mods, int n, const char *out_path);

#ifdef __cplusplus
}
#endif

#endif
