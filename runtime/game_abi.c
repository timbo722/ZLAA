/*
 * game_abi.c - built into the game library (not the app): a fingerprint of the recomp_runtime.h the game code
 * was compiled with. The app (game_lib.c) won't load a game library made for a different version of that file.
 */
#include "recomp_runtime.h"

RECOMP_EXPORT const char recomp_game_abi[] = RECOMP_ABI;
