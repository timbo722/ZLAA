/*
 * mods.h - the player's mods, as Switch emulators load them: one folder per mod in LAA_MODS_DIR (Android:
 * <app folder>/mods; desktop: ~/.local/share/ZLAA/mods).
 *
 * A mod's "romfs" folder (found anywhere inside it: <mod>/romfs, <mod>/atmosphere/contents/<title>/romfs, ...)
 * lies over the game's files: a file there replaces the game's file with the same path, or is added
 * (romfs.c builds the game's data from the layers). Its "exefs" folder may hold patches (.pchtxt or .ips files)
 * for the game's program files: those that change the game's data are written into memory when the game is loaded;
 * those that change code are built into the game's code (the code is translated ahead of time): Build Game makes
 * libgame-<id>-<key>.so with the code patches of the mods that are on (game_lib.c picks it by their key).
 *
 * Which mods are on: LAA_MODS = "1:name|0:name|...", kept by the settings (Mods page), in the order they were turned on:
 * where two mods change the same thing, the one turned on later wins. Mods not listed are new: on, the latest. Where
 * mods change different parts of one file (pictures of the HUD's texture file, entries of an archive), the parts are
 * merged into one file (mod_files.h, mods_merge), so both mods work.
 */
#ifndef MODS_H
#define MODS_H

#include "nso_loader.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[256];
    char *romfs, *exefs;          /* folders inside the mod, or NULL */
    int on;
    int files;                    /* files in its romfs */
    int patch_files;              /* .pchtxt / .ips files for any version */
    /* filled when the game is loaded (romfs.c, mods_patch) */
    int replaced, added, lost;    /* game files it replaced; files it added; its files another mod won */
    int data_patches, code_files; /* data patches applied; patch files that change code (built into the game code) */
    int other_files;              /* patch files for another version of the game (or unreadable) */
    int not_needed;               /* code patch files ZLAA recognises and doesn't need (the 60 fps patch) */
    int sets_width;               /* code patch files that set the game's width (Ultrawide mods: Fill Screen does it) */
} Mod;

const char *mods_folder(void);
int mods_scan(void);              /* (re)reads the folder and LAA_MODS: the number of mods */
int mods_count(void);
Mod *mods_get(int i);
void mods_set_on(int i, int on);  /* turned on: it becomes the latest */
const char *mods_order(void);     /* LAA_MODS's value for the current switches and order */
int mods_later(int i, int j);     /* mod i was turned on after mod j */

/* What the mods' romfs files change, against the game's files in romfs_dir (cached in <mods>/.cache) */
void mods_analyse(const char *romfs_dir);
void mods_describe(int i, char *out, int size);      /* "Link's model, the shield and 2 HUD pictures" */
int mods_overlap(int i, int j, char *what, int size); /* things both change differently: count, in words */
int mods_overridden(int i, int *total);              /* its changes a mod turned on later replaces (of total) */
/* Merged files in <mods>/.merged/romfs (root) for the files mods that are on share: how many (romfs layer first) */
int mods_merge(char *root, int size);
const char *mods_same(const char *dir);              /* a mod holding exactly dir's files (paths and sizes), or NULL */

/* The romfs folders of the mods that are on, the last turned on first; then romfs_open's counts go back to them */
int mods_romfs_roots(const char **roots, int *which, int max);

/* Applies the data patches of the mods that are on to the loaded program files (before the game starts) */
void mods_patch(const GameImage *img);
/* Counts only (data_patches, code_files, other_files), for the menu: the program files are read from exefs_dir */
void mods_check(const char *exefs_dir);
/* The code patch files of the mods that are on for the game files in exefs_dir, in the order they are applied (the
 * first turned on first): up to max paths (each allocated; paths may be NULL) and their key: 8 hex digits made from
 * the files' contents (in any order), "" when there are none. Returns the number of paths. */
int mods_code(const char *exefs_dir, char **paths, int max, char key[9]);
/* Whether the game code loaded has those code patches built in (game_lib.c), for mods_patch's log lines */
void mods_code_built_in(int yes);
int mods_code_is_built_in(void);
/* The last mods_code's patch files: from mods, from code cheats (cheats.h) */
void mods_code_counts(int *code_mods, int *code_cheats);

#ifdef __cplusplus
}
#endif

#endif
