/*
 * cheats.h - cheat codes in the Switch's usual format (Atmosphère's cheat VM, also read by Ryujinx and yuzu):
 *
 *     [Infinite Rupees]
 *     02000000 01CC0760 0000270F
 *
 * A file holds cheats for one game version (main's build id). ZLAA's own (res/cheats/<build id>.txt) and the player's
 * (LAA_CHEATS_DIR/<build id>/ *.txt files, added in Settings > Cheats) are listed together; the ones that are on run once a
 * frame, at each present. A "{name}" section is a master code: it runs before the others whenever any cheat is on.
 * Cheats that write into the game's code (most "on/off" patches of instructions) can't change it while it runs (it is
 * translated ahead of time). Those made only of fixed writes (0TMR00AA... stores) are code cheats: the ones that are
 * on are written as patch files (<cheats folder>/.code/<build id>/ *.pchtxt) that Build Game builds into the game code,
 * as a code mod's (mods.c mods_code); their other writes run as usual. Others that write code are turned off.
 */
#ifndef CHEATS_H
#define CHEATS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[96];
    char source[128];             /* "ZLAA" or the player's file name */
    char desc[192];               /* the "# ..." lines right under its name ("" if none) */
    int builtin;                  /* from ZLAA's own file */
    int master;                   /* a {master} code */
    int on;
    int writes_code;              /* it wrote into the game's code (seen when it ran): turned off */
    int bad;                      /* it couldn't be read (an unknown instruction): never runs */
    int code_cheat;               /* only fixed writes, some into main's code: built in by Build Game */
    int code_built_in;            /* ... and the game code running has it */
} Cheat;

/* The player's cheat files: LAA_CHEATS_DIR (Android: <app folder>/cheats; desktop: ~/.local/share/ZLAA/cheats) */
const char *cheats_folder(void);
/* Reads the cheats for the game files in exefs_dir: ZLAA's (<LAA_RES_DIR>/cheats/<id>.txt, through read_res: a
 * malloc'd, 0-terminated copy of a resource file, or NULL) and the player's (<cheats folder>/<id>/ *.txt), then
 * LAA_CHEATS. Again for the same game files: nothing to do unless force. The number of cheats. */
typedef char *(*CheatsReadFn)(const char *path);
int cheats_load(const char *exefs_dir, CheatsReadFn read_res, int force);
const char *cheats_build_id(void);       /* the game version loaded ("" if none) */
int cheats_reload(const char *exefs_dir);   /* cheats_load again (forced), with the last call's read_res */
void cheats_set_reader(CheatsReadFn read_res);   /* read_res for cheats_reload before any cheats_load (the menu) */

void cheats_clear(void);
/* Adds the cheats in a file's text (source: shown with them; builtin: ZLAA's own): how many */
int cheats_add_text(const char *text, const char *source, int builtin);
int cheats_count(void);
Cheat *cheats_get(int i);
/* LAA_CHEATS = "source/name|source/name|...": the cheats that are on (the others off) */
void cheats_set_on_list(const char *list);
const char *cheats_on_list(void);  /* LAA_CHEATS's value now */
void cheats_set_on(int i, int on);

/* The folder of the code cheats' patch files for the game version with this main build id (16 hex digits) */
void cheats_code_folder(const char *build_id, char *out, size_t size);
/* The game code that runs has the code cheats that are on built in (game_lib.c chose the library with them) */
void cheats_set_code_built_in(int yes);

/* Runs the cheats that are on (nvn_present, once a frame, with the game running): main_base = the main module's
 * address; buttons = the held buttons (NpadButton bits, sticks' directions included) */
void cheats_run(uint64_t main_base, uint64_t buttons);

#ifdef __cplusplus
}
#endif

#endif
