/*
 * game_lib.h - the game's translated code is a library of its own, built from the player's
 * own game files (never shipped with the app): libgame-<main build id>.so. See game_lib.c.
 */
#ifndef GAME_LIB_H
#define GAME_LIB_H

#include <stddef.h>
#include <stdint.h>

/* Read the build id of <exefs_dir>/main, open the game library made from it in lib_dir
 * (copying it there first if another one that fits was put in an import folder: import_dir's
 * folders, separated by ':', or the folder holding exefs_dir; import_dir may be NULL), check
 * it was built for this app's version of recomp_runtime.h, and hand its tables to
 * the app. 0 = ok; otherwise it says why on stderr. */
int game_lib_load(const char *exefs_dir, const char *lib_dir, const char *import_dir);

/* Without loading anything: <exefs_dir>/main's build id (16 hex digits) into id, and whether the
 * game library made from it (with the code mods that are on: mods.h) is there (in lib_dir or an import
 * folder). 0 = there, 1 = not built yet, 2 = built for another version of the app (an older one: build it
 * again), 3 = only without the code mods that are on (it runs without them), -1 = no main in exefs_dir. */
int game_lib_find(const char *exefs_dir, const char *lib_dir, const char *import_dir, char id[17]);

/* <exefs_dir>/main's build id (16 hex digits): 0, or -1 if there is no main */
int game_lib_build_id(const char *exefs_dir, char id[17]);

/* Fill Screen: whether the game library has the sites that read the screen's aspect (recomp.py WIDE_SITES): the one
 * game_lib_find found last, the one loaded. Libraries made before Fill Screen haven't (Build Game again). */
int game_lib_found_wide(void);
int game_lib_has_wide(void);
extern float recomp_wide_aspect;                     /* the aspect the game's 3D view uses; 0 = its own 16:9 */
/* Game options (recomp.py OPTION_SITES): the same for Text Speed's and 360 Movement's sites */
int game_lib_found_text(void);
int game_lib_has_text(void);
int game_lib_found_move(void);
int game_lib_has_move(void);
int game_lib_found_walk(void);
int game_lib_has_walk(void);
extern int recomp_text_speed;                        /* 0 the game's own, 1 Fast, 2 Instant */
extern int recomp_move_360;                          /* 1: the stick's own direction, not one of 8 */
extern float recomp_walk_speed;                      /* Link's walking speed x this (0: the game's own) */

/* 1 if the file is a game library built for another version of the app (an older one's: of no use) */
int game_lib_outdated(const char *path);

/* "f_<game address>" (written into buf) if pc is inside the game library's code, else NULL;
 * *offset (if not NULL) = pc's distance from that function's start. (The game's functions
 * have no public names in the library, so the system can't name them in a crash report.) */
const char *game_lib_symbol(uintptr_t pc, char *buf, size_t size, unsigned long *offset);

#endif
