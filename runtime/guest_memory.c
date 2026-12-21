/*
 * guest_memory.c - reserve the game's memory and change what may be done with each part of it.
 * Uses mmap/mprotect, which Linux and Android both have.
 */
#define _GNU_SOURCE          /* mremap */
#include "guest_memory.h"
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

uint8_t *guest_mem;
uint64_t guest_mem_size;

int gmem_reserve(void) {
    /* No access, and nothing set aside: only the addresses are reserved, no RAM.
     * Touching a page we haven't opened up crashes immediately, which is what we want:
     * it means the game used an address it was never given. */
    void *p = mmap(NULL, GUEST_SPACE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        perror("gmem_reserve: mmap");
        return -1;
    }
    guest_mem = p;
    guest_mem_size = GUEST_SPACE_SIZE;
    return 0;
}

int gmem_protect(uint64_t addr, uint64_t size, int perm) {
    /* The phone's memory pages can be bigger than the Switch's 4 KiB (some Android systems use 16 KiB).
     * mprotect works on whole pages, so the range is widened to whole pages; callers set the most
     * open range last, so it wins where two ranges share a page. */
    uint64_t hp = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t start = addr & ~(hp - 1), end = (addr + size + hp - 1) & ~(hp - 1);
    if (end > guest_mem_size || end < start) {
        fprintf(stderr, "gmem_protect: 0x%llx + 0x%llx is outside guest memory\n",
                (unsigned long long)addr, (unsigned long long)size);
        return -1;
    }
    int prot = PROT_NONE;
    if (perm & GMEM_READ) prot |= PROT_READ;
    if (perm & GMEM_WRITE) prot |= PROT_READ | PROT_WRITE;
    if (mprotect(guest_mem + start, end - start, prot) != 0) {
        perror("gmem_protect: mprotect");
        return -1;
    }
    return 0;
}

int gmem_decommit(uint64_t addr, uint64_t size) {
    /* Putting fresh empty memory over the range drops the old pages (and their RAM).
     * Only whole pages can be dropped: where pages are bigger than 4 KiB, a page at the edge
     * that is shared with the neighbouring range is left as it is. With 4 KiB pages it is exact. */
    uint64_t hp = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t start = (addr + hp - 1) & ~(hp - 1), end = (addr + size) & ~(hp - 1);
    if (addr + size > guest_mem_size || addr + size < addr) return -1;
    if (end <= start) return 0;
    void *p = mmap(guest_mem + start, end - start, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        perror("gmem_decommit: mmap");
        return -1;
    }
    return 0;
}

int gmem_map_fd(uint64_t addr, uint64_t size, int fd, int writable) {
    if (addr + size > guest_mem_size || addr + size < addr) return -1;
    void *p = mmap(guest_mem + addr, size, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED | MAP_FIXED, fd, 0);
    if (p == MAP_FAILED) {
        perror("gmem_map_fd: mmap");
        return -1;
    }
    return 0;
}

int gmem_place(uint64_t addr, uint64_t size, void *pages) {
    if (addr + size > guest_mem_size || addr + size < addr) return -1;
    if (mremap(pages, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, guest_mem + addr) == MAP_FAILED) {
        perror("gmem_place: mremap");
        return -1;
    }
    return 0;
}

int gmem_move(uint64_t dst, uint64_t src, uint64_t size) {
    uint64_t hp = (uint64_t)sysconf(_SC_PAGESIZE);
    if (dst + size > guest_mem_size || src + size > guest_mem_size || dst + size < dst || src + size < src)
        return -1;
    if (((dst | src | size) & (hp - 1)) == 0) {
        /* mremap moves the pages themselves: no copying, and pages never used stay free.
         * MREMAP_DONTUNMAP leaves src reserved (but empty) instead of leaving a gap there: in a
         * gap, memory another thread asks for (the GPU driver's, say) could be placed, and we
         * would later overwrite it. With src always reserved, nothing else can ever be placed
         * inside the game's memory. (Linux 5.7 or newer; otherwise we copy, below.) */
        void *p = mremap(guest_mem + src, size, size, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, guest_mem + dst);
        if (p != MAP_FAILED) return gmem_protect(src, size, GMEM_NONE);
        if (errno != EINVAL) {
            perror("gmem_move: mremap");
            return -1;
        }
    }
    /* Pages bigger than 4 KiB, or an older Linux: copy instead */
    if (gmem_protect(dst, size, GMEM_READ | GMEM_WRITE) != 0) return -1;
    memcpy(guest_mem + dst, guest_mem + src, size);
    return gmem_decommit(src, size);
}
