/*
 * test_cheats.c - the cheat code interpreter (runtime/cheats.c) on a pretend game memory:
 *   cc -I runtime tests/test_cheats.c runtime/cheats.c -o /tmp/test_cheats -lpthread && /tmp/test_cheats
 * Memory: 0x8000000.. "code" (read + execute), then data (read + write); everything else unmapped.
 */
#include "cheats.h"
#include "guest_memory.h"
#include "game_lib.h"
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *guest_mem;
uint64_t guest_mem_size;

#define MAIN 0x8000000ull
#define CODE_SIZE 0x10000ull
#define DATA (MAIN + CODE_SIZE)
#define DATA_SIZE 0x10000ull

void kmem_query(uint64_t addr, uint64_t *base, uint64_t *size, int *state, int *perm) {
    if (addr >= MAIN && addr < DATA) { *base = MAIN; *size = CODE_SIZE; *state = MEM_CODE; *perm = PERM_RX; }
    else if (addr >= DATA && addr < DATA + DATA_SIZE) { *base = DATA; *size = DATA_SIZE; *state = MEM_CODE_DATA; *perm = PERM_RW; }
    else { *base = addr; *size = 1; *state = MEM_FREE; *perm = PERM_NONE; }
}

int game_lib_build_id(const char *exefs_dir, char id[17]) { (void)exefs_dir; strcpy(id, "0123456789ABCDEF"); return 0; }

static int fails;
static uint64_t get(uint64_t off, int w) { uint64_t v = 0; memcpy(&v, guest_mem + DATA + off, (size_t)w); return v; }
static void put(uint64_t off, uint64_t v, int w) { memcpy(guest_mem + DATA + off, &v, (size_t)w); }
#define EXPECT(what, got, want) do { uint64_t g_ = (got), w_ = (want); if (g_ != w_) { \
    printf("FAIL %s: %#llx, wanted %#llx\n", what, (unsigned long long)g_, (unsigned long long)w_); fails++; } } while (0)

/* one cheat, on, run once with these buttons */
static Cheat *run(const char *text, uint64_t buttons) {
    cheats_clear();
    cheats_add_text(text, "test", 0);
    for (int i = 0; i < cheats_count(); i++) cheats_set_on(i, 1);
    cheats_run(MAIN, buttons);
    return cheats_get(cheats_count() - 1);
}

int main(void) {
    guest_mem_size = MAIN + 0x100000;
    guest_mem = calloc(1, guest_mem_size);

    /* 0: stores of each width (offsets from main: data starts at +0x10000) */
    run("[w]\n01000000 00010000 000000AB\n02000000 00010002 0000BEEF\n04000000 00010004 12345678\n"
        "08000000 00010008 11223344 55667788\n", 0);
    EXPECT("store 1", get(0, 1), 0xAB);
    EXPECT("store 2", get(2, 2), 0xBEEF);
    EXPECT("store 4", get(4, 4), 0x12345678);
    EXPECT("store 8", get(8, 8), 0x1122334455667788ull);

    /* 1 + 2: if/else on memory */
    put(0x20, 5, 4);
    run("[c]\n14050000 00010020 00000005\n04000000 00010024 00000001\n21000000\n04000000 00010024 00000002\n20000000\n", 0);
    EXPECT("if true", get(0x24, 4), 1);
    run("[c]\n14050000 00010020 00000006\n04000000 00010024 00000003\n21000000\n04000000 00010024 00000004\n20000000\n", 0);
    EXPECT("else", get(0x24, 4), 4);
    /* nested: the inner block is skipped with the outer one */
    run("[n]\n14050000 00010020 00000009\n14050000 00010020 00000005\n04000000 00010028 00000007\n20000000\n"
        "04000000 00010028 00000008\n20000000\n04000000 0001002C 00000009\n", 0);
    EXPECT("nested skipped", get(0x28, 4), 0);
    EXPECT("after nested", get(0x2C, 4), 9);

    /* 8: buttons (ZR = 0x200) */
    run("[k]\n80000200\n04000000 00010030 00000050\n20000000\n", 0);
    EXPECT("keys up", get(0x30, 4), 0);
    run("[k]\n80000200\n04000000 00010030 00000050\n20000000\n", 0x200 | 0x1);
    EXPECT("keys down", get(0x30, 4), 0x50);

    /* 4, 3, 6: a loop filling 4 words through an incremented register */
    run("[l]\n400F0000 00000000 08010040\n30000000 00000004\n640F1000 00000000 0000ABCD\n31000000\n", 0);
    EXPECT("loop 1", get(0x40, 4), 0xABCD);
    EXPECT("loop 4", get(0x4C, 4), 0xABCD);
    EXPECT("loop not 5", get(0x50, 4), 0);

    /* 5 (pointer chain), 7, 6: the "High Jump" shape: [main+0x10060] -> +0x18 -> float written */
    put(0x60, DATA + 0x100, 8);
    put(0x100 + 0x18, DATA + 0x200, 8);
    run("[p]\n580F0000 00010060\n580F1000 00000018\n780F0000 000000C8\n640F0000 00000000 C1800000\n", 0);
    EXPECT("pointer chain", get(0x200 + 0xC8, 4), 0xC1800000);

    /* 9 + A: arithmetic and storing a register */
    put(0x80, 40, 4);
    run("[a]\n540F0000 00010080\n9400F100 00000002\nA40F0400 00010084\n"
        "94A1F100 40000000\n", 0);  /* (last: float add, no store) */
    EXPECT("arith+store", get(0x84, 4), 42);

    /* C0: register compare with a static value */
    run("[r]\n400A0000 00000000 00000007\nC045A400 00000007\n04000000 00010090 00000001\n20000000\n", 0);
    EXPECT("C0 equal", get(0x90, 4), 1);

    /* C4 without auto-repeat: once per press */
    put(0x94, 0, 4);
    cheats_clear();
    cheats_add_text("[e]\nC4000000 00000000 00000001\n540F0000 00010094\n9400F100 00000001\nA40F0400 00010094\n20000000\n", "t", 0);
    cheats_set_on(0, 1);
    cheats_run(MAIN, 1); cheats_run(MAIN, 1); cheats_run(MAIN, 0); cheats_run(MAIN, 1);
    EXPECT("C4 edges", get(0x94, 4), 2);

    /* writing code: refused, the cheat turned off */
    uint32_t before;
    memcpy(&before, guest_mem + MAIN + 0x100, 4);
    Cheat *c = run("[code]\n04000000 00000100 D65F03C0\n", 0);
    uint32_t after;
    memcpy(&after, guest_mem + MAIN + 0x100, 4);
    EXPECT("code untouched", after, before);
    EXPECT("writes_code", c->writes_code, 1);
    EXPECT("turned off", c->on, 0);

    /* unmapped: no crash, nothing written */
    run("[u]\n580F0000 000F0000\n640F0000 00000000 00000001\n", 0);   /* (reads 0 -> writes to address 0: refused) */

    /* a cut-off instruction: bad, never runs */
    c = run("[bad]\n04000000 00010098\n", 0);
    EXPECT("bad", c->bad, 1);

    /* names, master codes, the on list */
    cheats_clear();
    cheats_add_text("junk before\n{Master}\n04000000 000100A0 00000001\n[  One ]\n04000000 000100A4 00000001\n[Two]\n"
                    "04000000 000100A8 00000001\n", "file.txt", 0);
    EXPECT("count", cheats_count(), 3);
    EXPECT("trimmed", strcmp(cheats_get(1)->name, "One"), 0);
    cheats_set_on_list("file.txt/Two");
    EXPECT("on list", cheats_get(2)->on, 1);
    EXPECT("off", cheats_get(1)->on, 0);
    EXPECT("list back", strcmp(cheats_on_list(), "file.txt/Two"), 0);
    cheats_run(MAIN, 0);
    EXPECT("master ran", get(0xA0, 4), 1);
    EXPECT("off didn't", get(0xA4, 4), 0);
    EXPECT("on did", get(0xA8, 4), 1);

    printf(fails ? "%d FAILED\n" : "all cheat tests passed\n", fails);
    return fails != 0;
}
