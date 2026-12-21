/*
 * hle.h - running our own C code in place of a game function.
 *
 * Two ways, both for calls made through a pointer (or to a function of another program file):
 *   hle_function()  makes a made-up game address that runs a C function when the game calls it.
 *                   E.g. our nvnDeviceGetProcAddress hands these out for NVN's functions.
 *   hle_replace()   makes calls to an existing game function run C instead.
 *                   (Only calls through a pointer: a direct call inside the same program
 *                   file still reaches the translated game code.)
 * The C function gets the CPU's registers: arguments in c->x[0..7] / c->V[0..7], result in c->x[0].
 */
#ifndef HLE_H
#define HLE_H

#include "recomp_runtime.h"
#include "nso_loader.h"

typedef void (*HleFunc)(CPU *c);

/* The made-up addresses are here: there is no memory there, so reading or writing them crashes (on purpose). */
#define HLE_BASE 0x0E00000000ull
#define HLE_MAX  8192

extern int hle_trace;                      /* print every call to a made-up address */

void hle_init(const GameImage *img);
/* A new made-up address for `fn` (named for error messages). fn == NULL: stop with the name
 * when the game calls it (a function we haven't written yet). */
uint64_t hle_function(const char *name, HleFunc fn);
int hle_replace(uint64_t guest_addr, HleFunc fn);
int hle_replace_symbol(const char *symbol, HleFunc fn);   /* 0 on success */
/* Name of the made-up function at addr, or NULL. */
const char *hle_name(uint64_t addr);

/* Call a game function from C, on this thread's CPU state: up to 4 whole-number arguments, returns x0.
 * The registers are put back afterwards, so the caller's own arguments can still be read. */
uint64_t hle_call(CPU *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
/* Game memory for our own C code to use (zeroed, in whole pages, never freed). Exits if it runs out. */
uint64_t hle_alloc(uint64_t size);

#endif
