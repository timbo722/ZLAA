/*
 * romfs.h - the game's data files (its "RomFS": models, textures, sounds, text), from a folder.
 *
 * The game reads its RomFS as one big block of bytes and finds files in it by itself. The
 * player's files are a folder instead, so at start-up we build the block's index (the
 * header, the folder and file entries, and the lookup tables) in memory, and read a file's
 * contents from the player's folder when the game asks for that part of the block.
 * Format: switchbrew.org/wiki/RomFS
 */
#ifndef ROMFS_H
#define ROMFS_H

#include <stdint.h>

int romfs_open_dir(const char *host_dir);                 /* 0 on success */
/* The game's folder with mod folders laid over it (mods[0] wins over mods[1]...). Per mod (these may be NULL): how
 * many files it gave, how many of those replace the game's own, and how many lost to an earlier mod */
int romfs_open_layers(const char *host_dir, const char *const *mods, int nmods, int *taken, int *replaced, int *lost);
uint64_t romfs_size(void);
int romfs_read(uint64_t offset, void *dst, uint64_t size); /* 0 on success */
const char *romfs_file_at(uint64_t offset);   /* the real path of the file at that place in the block, or NULL (for debugging logs) */

#endif
