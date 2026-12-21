/*
 * nso_loader.h - load the game's program files (its "ExeFS": rtld, main, subsdk*, sdk) into the game's memory.
 *
 * This does at start-up what the Switch's system does: put each program file at its address,
 * exactly as the recompiler's nso_loader.py does (same order, same addresses), but without fixing up
 * the addresses inside them: rtld, the game's own loader, does that when it runs.
 * The game files are read from the player's own dump; nothing is embedded in the build.
 */
#ifndef NSO_LOADER_H
#define NSO_LOADER_H

#include <stdint.h>

#define MAX_MODULES 13           /* rtld, main, subsdk0..9, sdk */

typedef struct {
    char     name[16];
    uint64_t base, size;         /* its address in the game's memory and total size (including the zeroed part, rounded up to whole pages) */
    uint64_t text_off, text_size;
    uint64_t ro_off, ro_size;
    uint64_t data_off, data_size, bss_size;
    uint8_t  build_id[32];
    uint32_t dynsym_off, dynsym_size, dynstr_off;   /* table of named functions and variables, relative to the read-only data */
} GameModule;

typedef struct {
    GameModule mods[MAX_MODULES];
    int count;
} GameImage;

/* Loads every program file found in exefs_dir, starting at `base`. Checks that they are the
 * same files the game code was made from. Needs gmem_reserve() first. 0 on success. */
int nso_load_exefs(const char *exefs_dir, uint64_t base, GameImage *out);

/* The address of a function or variable a program file makes public by name, or 0. */
uint64_t nso_find_symbol(const GameImage *img, const char *name);

#endif
