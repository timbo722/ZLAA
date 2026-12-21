/*
 * guest_memory.h - the game's memory ("guest" memory: the memory the Switch game believes it has).
 *
 * The translated game code reads game address `a` at c->mem + a, so the game's memory has to be one
 * unbroken block of the phone's memory, starting at game address 0. We reserve a large block
 * at start-up with no access allowed, then open up only the parts the game is given
 * (its program files, then its heap, stacks and so on as it asks for them).
 * Reserving costs no RAM: the phone's system only provides a page when it is first used.
 */
#ifndef GUEST_MEMORY_H
#define GUEST_MEMORY_H

#include <stdint.h>
#include <string.h>

/* 64 GiB of game addresses. Everything the game gets lives below this, because
 * our kernel.c chooses every address the game is given. */
#define GUEST_SPACE_SIZE (1ull << 36)
#define GUEST_PAGE 0x1000ull

/* Access rights, numbered as the Switch's system numbers them */
#define GMEM_NONE  0
#define GMEM_READ  1
#define GMEM_WRITE 2

extern uint8_t *guest_mem;        /* where game address 0 is in our own memory */
extern uint64_t guest_mem_size;

int gmem_reserve(void);                                          /* 0 on success */
int gmem_protect(uint64_t addr, uint64_t size, int perm);        /* 0 on success */
int gmem_decommit(uint64_t addr, uint64_t size);   /* give the RAM back; reads 0 when mapped again */
/* Put a shared-memory file at addr: the same RAM is then seen there and wherever else
 * the file is put (e.g. by a service). Undo with gmem_decommit. */
int gmem_map_fd(uint64_t addr, uint64_t size, int fd, int writable);
/* Move pages of our memory (size bytes at `pages`, outside the game's memory) to game address addr,
 * replacing what was there in one step, so the range is never empty in between. Sizes in whole pages. */
int gmem_place(uint64_t addr, uint64_t size, void *pages);
/* Move the pages at src to dst (contents included); src is left reserved with no access. */
int gmem_move(uint64_t dst, uint64_t src, uint64_t size);

/* Reading and writing the game's memory from our own code (memcpy: the game's data needn't be aligned) */
static inline uint32_t g_ld32(uint64_t a) { uint32_t v; memcpy(&v, guest_mem + a, 4); return v; }
static inline uint64_t g_ld64(uint64_t a) { uint64_t v; memcpy(&v, guest_mem + a, 8); return v; }
static inline void g_st32(uint64_t a, uint32_t v) { memcpy(guest_mem + a, &v, 4); }
static inline void g_st64(uint64_t a, uint64_t v) { memcpy(guest_mem + a, &v, 8); }

#endif
