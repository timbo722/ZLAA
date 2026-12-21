#!/usr/bin/env python3
"""
recomp.py - statically recompile ARM64 code into C.

Input can be:
  * a linked ARM64 ELF (our test programs; uses the symbol table)
  * a single .nso file
  * an ExeFS folder (rtld, main, subsdk*, sdk): the game

Examples:
  python recompiler/recomp.py build/test.elf -o build/recomp.c --embed-image
  python recompiler/recomp.py D:/LADump/exefs --report build/la_report.txt
  python recompiler/recomp.py D:/LADump/exefs -o build/la_c/ --report build/la_report.txt

With -o ending in ".c" everything goes in one file; otherwise -o is a folder and the
output is split into chunks (the game is far too big for one C file).
"""
import re
import argparse
import os
import sys
import time
import marshal
import zlib
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arm64 import Translator, Unsupported, bl_over_literal, branch_info, hx  # noqa: E402
from discover import discover  # noqa: E402
from simd import VEC_HELPERS  # noqa: E402

try:
    import capstone
    _cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
except ImportError:
    _cs = None

STACK_SIZE = 1 << 20          # 1 MiB stack for tests
CHUNK_INSNS = 30000           # instructions per chunk file (~1.8 MB of C, ~10 s to compile)
COLD = set()                  # functions going to cold_*.c (--hot)
HOT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "hot")
CALLS_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "calls")
CACHE_MAX_INSNS = 20000       # registers in locals only in functions up to this size (all of the game: the
                              # largest has 11430; uncached, a big one took clang minutes, see cache_registers)


def disasm(word, pc):
    """Human-readable disassembly (capstone is only used for comments and the report)."""
    if not _cs:
        return ""
    for ins in _cs.disasm(word.to_bytes(4, "little"), pc):
        return f"{ins.mnemonic} {ins.op_str}".strip()
    return "<invalid>"


# --record: the marks and a thread that saves them every 20 s to $LAA_RECORD_FILE (ZLAAREC1, main's build id, the
# count, a byte per function), merged with the file's marks from earlier sessions; written to a new file and renamed
RECORD_C = r"""
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
unsigned char recomp_record[@N@];
static void *record_saver(void *arg) {
    (void)arg;
    const char *path = getenv("LAA_RECORD_FILE");
    if (!path) return NULL;
    static const char head[24] = "ZLAAREC1@ID@";
    static unsigned char was[@N@];
    FILE *f = fopen(path, "rb");
    char h[24];
    unsigned n;
    if (f && fread(h, 1, 24, f) == 24 && memcmp(h, head, 24) == 0 && fread(&n, 4, 1, f) == 1 && n == @N@)
        if (fread(was, 1, @N@, f) != @N@) memset(was, 0, @N@);
    if (f) fclose(f);
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    for (;;) {
        sleep(20);
        static unsigned char now[@N@];
        for (unsigned i = 0; i < @N@; i++) now[i] = was[i] | recomp_record[i];
        n = @N@;
        if ((f = fopen(tmp, "wb"))) {
            int ok = fwrite(head, 1, 24, f) == 24 && fwrite(&n, 4, 1, f) == 1 && fwrite(now, 1, @N@, f) == @N@;
            if (fclose(f) == 0 && ok) rename(tmp, path);
        }
    }
    return NULL;
}
__attribute__((constructor)) static void record_start(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, record_saver, NULL) == 0) pthread_detach(t);
}
"""


def read_hot(spec, img):
    """The set of hot function addresses (--hot), or None: no list, every chunk compiled as usual."""
    if spec == "none":
        return None
    if spec == "auto":
        main_id = next((m.build_id[:8].hex().upper() for m in img.modules if m.name == "main"), None)
        spec = os.path.join(HOT_DIR, f"{main_id}.txt")
        if not os.path.isfile(spec):
            return None
    with open(spec) as f:
        return {int(w, 16) for line in f for w in line.split("#")[0].split()}


TAIL_TARGETS = {}               # function -> where its indirect tail calls nearly always go (--calls)


def read_calls(spec, img):
    """Indirect calls and the function each nearly always calls (--calls): ({BLR address: target},
    {function: target of its indirect tail calls}), or empty ones. Lines "site target" and "tail function target"."""
    if spec == "none":
        return {}, {}
    if spec == "auto":
        main_id = next((m.build_id[:8].hex().upper() for m in img.modules if m.name == "main"), None)
        spec = os.path.join(CALLS_DIR, f"{main_id}.txt")
        if not os.path.isfile(spec):
            return {}, {}
    calls, tails = {}, {}
    with open(spec) as f:
        for line in f:
            w = line.split("#")[0].split()
            if len(w) == 2:
                calls[int(w[0], 16)] = int(w[1], 16)
            elif len(w) == 3 and w[0] == "tail":
                tails[int(w[1], 16)] = int(w[2], 16)
    return calls, tails


def load(path, base):
    with open(path, "rb") if os.path.isfile(path) else open(os.devnull, "rb") as f:
        magic = f.read(4)
    if magic == b"\x7fELF":
        from elf_loader import load_elf
        return load_elf(path)
    from nso_loader import load_exefs
    return load_exefs(path, base=base)


def write_if_changed(path, text):
    """Leave unchanged files alone, so the build system only recompiles chunks that really changed."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, "w") as f:
        f.write(text)


def cname(addr):
    return f"f_{addr:x}"


class Stats:
    def __init__(self):
        self.instructions = 0
        self.unsupported = Counter()       # mnemonic -> count
        self.unsupported_why = Counter()   # reason -> count
        self.unsupported_funcs = 0
        self.bad_jumps = 0                 # direct jumps to an address that isn't a known function start
        self.unknown_br_funcs = 0          # functions with a BR that could land anywhere (all instructions labels)

    def add(self, o):
        self.instructions += o.instructions
        self.unsupported.update(o.unsupported)
        self.unsupported_why.update(o.unsupported_why)
        self.unsupported_funcs += o.unsupported_funcs
        self.bad_jumps += o.bad_jumps
        self.unknown_br_funcs += o.unknown_br_funcs


class FuncContext:
    def __init__(self, funcs, start, size, labels):
        self.funcs, self.start, self.end, self.labels = funcs, start, start + size, labels

    def local_label(self, addr):
        if self.start <= addr < self.end:
            self.labels.add(addr)
            return f"L_{addr:x}"
        return None

    def func_name(self, addr):
        return cname(addr) if addr in self.funcs else None


# Where a BR goes. The compiler uses it for two things: switch statements (a jump table: the
# targets are in the function, listed in the table) and tail calls through a code pointer loaded
# from memory (links to other files, C++ virtual functions). Anything else could land on any instruction: then
# every instruction is a label and the dispatch lists them all (huge functions like that took
# clang minutes each: its loop optimizations see the whole function as one loop).
_WRITE_RE = re.compile(r"c->x\[(\d+)\] = (?!=)")


_WRITES = {}


# Fill Screen (wide screens): the loads of the game's aspect ratio for its 3D projection and for culling, per main
# (the first 8 bytes of its build id): (offset in main, the instruction expected there, its float register). After
# the load, ZLAA's aspect (recomp_wide_aspect, set by the runtime; 0 = the game's own) replaces the value. A site
# whose instruction is different (a mod changed it) is left alone.
WIDE_SITES = {
    "AE16F71E002AF8CB": [(0x1092C, 0xBD4BA520, 0), (0x852AD4, 0xBD457369, 9)],   # 1.0.0: ldr s0,[x9,#0xba4]; ldr s9,[x27,#0x570]
    "909E904AF78AC1B8": [(0x1092C, 0xBD4BA520, 0), (0x852AD4, 0xBD457369, 9)],   # 1.0.1 (and 1.1.0)
}
WIDE_FEATURE = "zlaa-features: wide-aspect"
_WIDE = {}                                           # game address -> float register (wide_sites)


# Game options built into the game code, read through variables the runtime sets (game_lib.c). Each site is checked
# against the version's code: a site whose instruction differs (a mod changed it) is left alone.
# - Text Speed (recomp_text_speed: 1 Fast, 2 Instant, 0 the game's own): "rate" = a message pane's text step (str w8,
#   [x0, #0x284], a float stored as the window opens): x3 for Fast; "snap" = its branch for text short of the page's
#   end (b.lt): not taken for Instant (the pane shows the page's end at once).
# - 360 Movement (recomp_move_360): "move" = the start (sub sp, sp, #0x40) of the function that turns Link's stick
#   vector (s1 = x, s2 = y) into one of 8 directions, as a 32-bit angle (a full turn = 2^32, 0 = down): with it on,
#   the stick's own angle is returned instead (recomp_stick_angle).
# - Walk Speed (recomp_walk_speed: a factor, 0 = the game's own): "walk0" = loads (ldr x8, [x19|x20, #0x1948]) right
#   after Link's walk and shield-walk states put their speed factor in s0 (1, or 1.15 with a Piece of Power): s0 is
#   multiplied first; "anim8" / "anim0" = the walk animation's play rate in s8 / s0 (walk / shield walk), the same.
#   The Pegasus Boots, swimming, ladders and jumps off ledges keep the game's speeds.
_WALK = [(0xDCDEA4, 0xF94CA668, "walk0"), (0xDCFF24, 0xF94CA668, "walk0"), (0xDB80A8, 0xF94CA688, "walk0"),
         (0xDB8EAC, 0xF94CA688, "walk0"), (0xDCE320, 0xF94AB668, "anim8"), (0xDB8168, 0xF94006C8, "anim0")]
OPTION_SITES = {
    "AE16F71E002AF8CB": [(0xF53CC0, 0xB9028408, "rate"), (0xF53568, 0x540002CB, "snap"),     # 1.0.0
                         (0xDED9F0, 0xD10103FF, "move")] + _WALK,
    "909E904AF78AC1B8": [(0xF53D90, 0xB9028408, "rate"), (0xF53638, 0x540002CB, "snap"),     # 1.0.1 (and 1.1.0)
                         (0xDED9F0, 0xD10103FF, "move")] + _WALK,
}
_OPTION = {}                                         # game address -> "rate" / "snap" / "move"


def option_sites(img):
    """Finds the game options' sites in img (after any code patches): the features they make ("text-speed" needs
    both of its sites)"""
    _OPTION.clear()
    for m in img.modules:
        found = {m.base + off: kind for off, word, kind in OPTION_SITES.get(m.build_id[:8].hex().upper(), [])
                 if img.word(m.base + off) == word}
        if sorted(k for k in found.values() if k in ("rate", "snap")) != ["rate", "snap"]:
            found = {a: k for a, k in found.items() if k not in ("rate", "snap")}
        if sum(k in ("walk0", "anim8", "anim0") for k in found.values()) != len(_WALK):   # (all of them, or none)
            found = {a: k for a, k in found.items() if k not in ("walk0", "anim8", "anim0")}
        _OPTION.update(found)
    kinds = set(_OPTION.values())
    return (["text-speed"] if "rate" in kinds else []) + (["move-360"] if "move" in kinds else []) + \
        (["walk-speed"] if "walk0" in kinds else [])


def option_site_c(kind, stmts):
    """The C of an option's site: stmts (the instruction's own) with the option around them"""
    ext = 'extern __attribute__((visibility("default")))'
    if kind == "rate":                               # (Fast: a larger step stored)
        return [f"{{ {ext} int recomp_text_speed; if (recomp_text_speed == 1) {{ "
                "union { uint32_t u; float f; } v = { (uint32_t)c->x[8] }; v.f *= 3.0f; c->x[8] = v.u; } }"] + stmts
    if kind == "snap":                               # (Instant: the branch not taken)
        return [f"{{ {ext} int recomp_text_speed; if (recomp_text_speed != 2) {{"] + stmts + ["} }"]
    if kind == "move":                               # (360 Movement: the stick's own angle, the function skipped)
        return [f"{{ {ext} int recomp_move_360; {ext} uint32_t recomp_stick_angle(float, float); if (recomp_move_360) {{ "
                "float x_, y_; memcpy(&x_, &c->V[1], 4); memcpy(&y_, &c->V[2], 4); "
                "c->x[0] = recomp_stick_angle(x_, y_); return; } }"] + stmts
    if kind in ("walk0", "anim8", "anim0"):          # (Walk Speed: the factor in s0 / s8 multiplied)
        v = 8 if kind == "anim8" else 0
        return [f"{{ {ext} float recomp_walk_speed; if (recomp_walk_speed > 0.0f) {{ float m_; memcpy(&m_, &c->V[{v}], 4); "
                f"set_s(c, {v}, m_ * recomp_walk_speed); }} }}"] + stmts
    return stmts


def wide_sites(img):
    """Finds the Fill Screen sites in img (after any code patches): their number"""
    _WIDE.clear()
    for m in img.modules:
        for off, word, reg in WIDE_SITES.get(m.build_id[:8].hex().upper(), []):
            if img.word(m.base + off) == word:
                _WIDE[m.base + off] = reg
    return len(_WIDE)


def _writes(tr, insn, pc):
    """The registers an instruction writes (from its C translation) and that C."""
    if pc not in _WRITES:
        try:
            text = " ".join(tr.translate(insn, pc))
            _WRITES[pc] = ({int(n) for n in _WRITE_RE.findall(text)}, text)
        except Unsupported:
            _WRITES[pc] = (None, "")
    return _WRITES[pc]


_BR_MEMO = {}


def br_targets(img, funcs, start, size, br_pc):
    if br_pc not in _BR_MEMO:                                # (both passes over the functions ask)
        _BR_MEMO[br_pc] = _br_targets(img, funcs, start, size, br_pc)
    return _BR_MEMO[br_pc]


def _br_targets(img, funcs, start, size, br_pc):
    """The jump table's targets (a list), [] for a tail call through a loaded code pointer, None if unknown.
    Two table forms (registers followed back through the function; xT may be set long before):
      older clang (the game): adrp xT; add xT, xT, #lo; ldrsw xE, [xT, xI, lsl #2]; add xD, xE, xT;
        br xD - entries are signed offsets from the table
      newer clang: ... ldrb/ldrh wE, [xT, xI(, lsl #1)]; adr xB, base; add xD, xB, xE, lsl #2; br xD -
        entries are base + 4 * entry
    How many: from the bound check (cmp wI, #N; ... b.hi/b.hs) or an index masked to 2^k values
    when in sight; otherwise (offset tables) entries are read while they land on an instruction of
    the function - all the real ones, maybe a few more (harmless: only more labels)."""
    tr = Translator(FuncContext(funcs, start, size, set()))

    def last_def(reg, before, near=True):
        """(pc, insn) of the last instruction before `before` that writes x<reg>: within 24
        instructions, or back to the function's start"""
        for pc in range(before - 4, max(start, before - 4 * 24) - 4 if near else start - 4, -4):
            w = img.word(pc)
            regs, _ = _writes(tr, w, pc)
            if regs is None:
                return None
            if reg in regs:
                return pc, w
        return None

    d = (img.word(br_pc) >> 5) & 31
    dd = last_def(d, br_pc)
    if not dd:
        return None
    if re.search(rf"c->x\[{d}\] = ld64\(", _writes(tr, dd[1], dd[0])[1]):
        return []                                            # a code pointer from memory: a tail call
    if any("c->x[30] = ld64(" in _writes(tr, img.word(pc), pc)[1] for pc in range(max(start, br_pc - 32), br_pc, 4)):
        return []                                            # after the function's ending (return address restored): a tail call

    def value(reg, before, depth=0):
        """x<reg>'s value at `before` if it is an address made by adrp/adr (+ add #imm, mov), and
        whether that was found nearby (else from far back in the function, past branches: less sure)"""
        if depth > 6:
            return None, False
        dv = last_def(reg, before)
        near = dv is not None
        dv = dv or last_def(reg, before, near=False)
        if not dv:
            return None, False
        pc, w = dv
        if (w & 0x1F000000) == 0x10000000:                   # adrp / adr
            imm = ((w >> 5) & 0x7FFFF) << 2 | (w >> 29) & 3
            if w >> 31:
                imm <<= 12
                return (pc & ~0xFFF) + (imm - (1 << 33) if imm & (1 << 32) else imm), near
            return pc + (imm - (1 << 21) if imm & (1 << 20) else imm), near
        if (w & 0xFF800000) == 0x91000000:                   # add xD, xN, #imm
            v, n = value((w >> 5) & 31, pc, depth + 1)
            return (None, False) if v is None else (v + (((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0)), near and n)
        if (w & 0xFFE0FFE0) == 0xAA0003E0:                   # mov xD, xM
            v, n = value((w >> 16) & 31, pc, depth + 1)
            return v, near and n
        return None, False

    def masked(r, before):
        """(the and's source register, its last writer, the mask) if x<r> is <source> & mask"""
        dr = last_def(r, before)
        m = dr and re.search(rf"c->x\[{r}\] = .*c->x\[(\d+)\] & (0x[0-9a-f]+)ull", _writes(tr, dr[1], dr[0])[1])
        return m and (int(m.group(1)), last_def(int(m.group(1)), dr[0]), m.group(2))

    def bound(i, load_pc):
        """how many entries the index x<i> (used at load_pc) can select, and whether that is sure (a
        compare) or a cap (a mask, maybe only a type conversion); (None, False) if not in sight"""
        idx = {i}
        di = last_def(i, load_pc)
        if di and (di[1] & 0x7FE0FFE0) == 0x2A0003E0:        # mov wI, wJ (orr wI, wzr, wJ)
            idx.add((di[1] >> 16) & 31)
        mi = masked(i, load_pc)
        for pc in range(load_pc - 4, max(start, load_pc - 4 * 24) - 4, -4):
            c = img.word(pc)
            if (c & 0x7F80001F) == 0x7100001F and ((c >> 5) & 31 in idx or     # cmp wJ/xJ, #N on the index,
                                                   mi and masked((c >> 5) & 31, pc) == mi):   # or the same and
                n = (c >> 10) & 0xFFF if not (c >> 22) & 1 else ((c >> 10) & 0xFFF) << 12
                for q in range(pc + 4, load_pc, 4):          # its b.cond
                    if (img.word(q) & 0xFF000010) == 0x54000000:
                        cond = img.word(q) & 15
                        count = n + 1 if cond == 8 else n if cond == 2 else None   # b.hi: 0..N; b.hs: 0..N-1
                        return count, count is not None
                return None, False
        mask = int(mi[2], 16) if mi else 0
        if mask and mask < 4096 and not mask & (mask + 1):  # index & (2^k - 1)
            return mask + 1, False
        return None, False

    def read_table(table, count, sure, entry):
        """the targets: `count` entries if sure, else (up to `count`) while they land on the function's
        instructions"""
        targets = []
        for k in range(count or 4096):
            target = entry(table, k)
            if not (start <= target < start + size) or target & 3:
                if sure:
                    return None                              # not this table
                break
            targets.append(target)
        return targets or None

    def offset_entry(table, k):
        off = img.word(table + 4 * k)
        return table + (off - (1 << 32) if off & (1 << 31) else off)

    w = dd[1]
    a, b = (w >> 5) & 31, (w >> 16) & 31
    if (w & 0xFFE0FC00) == 0x8B000800:                       # add xD, xB, xE, lsl #2: newer clang
        de = last_def(b, dd[0])
        base, _ = value(a, dd[0])
        if not de or base is None:
            return None
        if (de[1] & 0xFFE0FC00) == 0x38606800:               # ldrb wE, [xT, xI]
            size_log = 0
        elif (de[1] & 0xFFE0FC00) == 0x78607800:             # ldrh wE, [xT, xI, lsl #1]
            size_log = 1
        else:
            return None
        table, _ = value((de[1] >> 5) & 31, de[0])
        count, sure = bound((de[1] >> 16) & 31, de[0])
        if table is None or not count:
            return None
        def small_entry(t, k):
            word = img.word((t + (k << size_log)) & ~3)
            e = (word >> (8 * ((t + (k << size_log)) & 3))) & (0xFF if size_log == 0 else 0xFFFF)
            return base + 4 * e
        return read_table(table, count, sure, small_entry)
    if (w & 0xFFE0FC00) != 0x8B000000:                       # add xD, xA, xB (no shift): older clang
        return None
    for e, t in ((a, b), (b, a)):
        de = last_def(e, dd[0])
        if not de or (de[1] & 0xFFE0FC00) != 0xB8A07800:     # ldrsw xE, [xB, xI, lsl #2]
            continue
        table, near = value((de[1] >> 5) & 31, de[0])
        if table is not None and value(t, dd[0])[0] != table:   # (the add adds the same table address)
            continue
        count, sure = bound((de[1] >> 16) & 31, de[0])
        if not sure and (table is None or not near):
            return None                                      # (an unsure table address needs a bound)
        if table is None:
            # (the address went through the stack: every table address the function makes whose
            # `count` entries all land on its instructions - by chance none would)
            found = set()
            for pc in range(start, start + size, 4):
                if (img.word(pc) & 0x9F000000) == 0x90000000:
                    v = value(img.word(pc) & 31, pc + 8)[0]
                    if v is not None and v != pc & ~0xFFF:
                        found |= set(read_table(v, count, True, offset_entry) or ())
            return sorted(found) or None
        return read_table(table, count, sure, offset_entry)
    return None


def recompile_function(img, funcs, start, name, size, stats, comments=True):
    """The function's C (lines)"""
    return finish_function(translate_function(img, funcs, start, name, size, stats, comments))


def translate_function(img, funcs, start, name, size, stats, comments=True):
    """The function's instructions as C statements, before the register caching: (name, start, has_br, cache, body).
    Both passes need it: the chunked first pass keeps it for the second (main: emit), which then only finishes it."""
    words = [img.word(pc) for pc in range(start, start + size, 4)]
    # Pass 1: which addresses are branch targets inside this function? Where do its BRs go?
    labels, has_br, br_cases = set(), False, set()
    for k, w in enumerate(words):
        info = branch_info(w, start + 4 * k)
        if info and info[0] in ("b", "cond") and start <= info[1] < start + size:
            labels.add(info[1])
        if info and info[0] == "br":
            has_br = True
            if br_cases is not None:
                targets = br_targets(img, funcs, start, size, start + 4 * k)
                br_cases = None if targets is None else br_cases | set(targets)
    if has_br and br_cases is None:   # an indirect jump that could land on any instruction
        br_cases = set(range(start, start + size, 4))
        stats.unknown_br_funcs += 1
    labels |= br_cases

    # Pass 2: translate
    ctx = FuncContext(funcs, start, size, labels)
    tr = Translator(ctx)
    body, last_info, func_bad = [], None, False
    for k, insn in enumerate(words):
        pc = start + 4 * k
        if pc in labels:
            body.append(f"L_{pc:x}:;")
        try:
            stmts = tr.translate(insn, pc)
        except Unsupported as e:
            text = disasm(insn, pc)
            stats.unsupported[text.split(" ")[0] or f"0x{insn:08x}"] += 1
            stats.unsupported_why[str(e)] += 1
            func_bad = True
            stmts = [f"recomp_unimplemented(c, {hx(pc)}, 0x{insn:08x}u); /* {e} */"]
        if pc in _OPTION:                            # (Text Speed, 360 Movement: OPTION_SITES)
            stmts = option_site_c(_OPTION[pc], stmts)
        if pc in _WIDE:                              # (Fill Screen: the screen's aspect, when ZLAA sets one)
            stmts.append("{ extern __attribute__((visibility(\"default\"))) float recomp_wide_aspect; "
                         f"if (recomp_wide_aspect > 0.0f) set_s(c, {_WIDE[pc]}, recomp_wide_aspect); }}")
        if insn == 0x94000002 and bl_over_literal(img.word, pc) is not None:
            stmts.append("return;  /* the next word is data: the callee returned past it */")
        stats.instructions += 1
        stats.bad_jumps += sum(s.count("recomp_bad_jump") for s in stmts)
        if comments:
            body.append(f"    /* {pc:x}: {disasm(insn, pc)} */")
        body.extend("    " + s for s in stmts)
        last_info = branch_info(insn, pc)
    stats.unsupported_funcs += func_bad

    # If the last instruction can fall through, continue at the next address.
    if not last_info or last_info[0] in ("cond", "bl", "blr"):
        body.append("    " + tr.jump(start + size - 4, start + size))

    if has_br:
        body.append("dispatch:")
        body.append("    switch (jt) {")
        for pc in sorted(br_cases):
            body.append(f"    case {hx(pc)}: goto L_{pc:x};")
        tail = TAIL_TARGETS.get(start)           # (the function its indirect tail calls nearly always go to: --calls)
        if tail is not None and tail in funcs:
            body.append(f"    default: if (jt == {hx(tail)}) {{ {cname(tail)}(c); return; }} "
                        "recomp_call_addr(c, jt); return;  /* indirect tail call */")
        else:
            body.append("    default: recomp_call_addr(c, jt); return;  /* indirect tail call */")
        body.append("    }")
    # (not in big functions where an indirect jump could land on any instruction, where every
    # instruction is an entry point and the C compiler has to keep the locals in memory everywhere, nor in huge ones)
    # (nor in cold functions: compiled at -O0, where the locals are stack slots anyway: 20% smaller, 17% faster to
    # compile)
    cache = not os.environ.get("RECOMP_NO_REGISTER_CACHE") and size // 4 <= CACHE_MAX_INSNS and not (len(br_cases) > 300) \
        and start not in COLD
    return name, start, has_br, cache, body


_DISASM_RE = re.compile(r"    /\* [0-9a-f]+: ")       # (translate_function's comments=True lines)


def collect_info(t):
    """First pass: FUNC_INFO for one translated function (translate_function)"""
    _, start, _, _, body = t
    plain = [_REG_RE.sub(_local, l) for l in body if not _DISASM_RE.match(l)]   # (not the disassembly comments)
    text = "\n".join(plain)
    uses = first_uses(plain)
    FUNC_INFO[cname(start)] = (follows_abi(plain, uses), re.search(r"\bst64\(c, .*\bX(19|2[0-8])\)", text) is not None,
                               set(re.findall(r"\b(f_[0-9a-f]+)\(c\)", text)), reads_scratch(uses[0]))


def finish_function(t):
    """Second pass: a translated function's C, its registers cached in locals (needs NON_ABI / SCRATCH_IN)"""
    name, start, has_br, cache, body = t
    body = [unroll_lanes(l) for l in body]
    decls, body = cache_registers(body) if cache else ([], body)
    out = [f"/* {name} */", f"void {cname(start)}(CPU *c) {{"]
    out.extend(decls)
    if has_br:
        out.append("    uint64_t jt;")
    out.extend(body)
    out.append("}")
    return out


# The game's registers live in local variables inside each function (X0..X30, XSP) instead of the CPU
# struct: the C compiler can't tell that game memory (c->mem + address) never overlaps the
# struct, so with c->x[n] it stored every register write and reloaded registers after every
# store to game memory. Locals can't overlap memory: they stay in the CPU's registers, like normal
# code. The struct is brought up to date only where someone else can look: before calls that
# read or change registers (other game functions, calls through pointers, kernel calls, error reports) the
# registers a call may change (X0-X18, X30) this function wrote and SP are stored, and afterwards the
# ones of those it uses are reloaded; the same stores happen before each return. By the
# ARM64 calling convention (the rules every compiled function follows), X19-X29 and SP come back from a call unchanged, and a function
# doesn't depend on its caller's X19-X29 (it may save and restore them, which leaves our locals
# right). So X19-X29 in the struct can be stale (only crash reports show it). Not every called function
# keeps the convention: jumps into the middle of other code (B to another "function"), indirect
# jumps, and the compiler's outlined fragments (tiny functions that use whatever registers their
# call site had) - so for those all written registers are stored and all used ones reloaded.
# Which functions keep it is found by a first pass over all of them (follows_abi, NON_ABI).
NON_ABI = set()           # functions that read X19-X29 before saving or setting them, or change them unsaved
# By the convention a called function doesn't read the scratch registers X9-X17 (X16/X17 may even be changed on the way, by
# a small jump helper): before calling one that doesn't (not in SCRATCH_IN), they aren't stored. Fewer stores: less code to run
# and to compile (call sequences were a quarter of the generated C).
SCRATCH_IN = set()
SCRATCH_REGS = {f"X{n}" for n in range(9, 18)}
FUNC_INFO = {}            # first pass: name -> (keeps the convention itself, saves X19-X28, functions it calls directly)


def find_non_abi():
    """NON_ABI from FUNC_INFO: functions that break the convention themselves, and - repeated until
    nothing changes - functions that call one of those without having saved X19-X28 first (so they
    pass their caller's values on to it, like the startup code's trampolines)."""
    NON_ABI.clear()
    NON_ABI.update(n for n, (ok, _, _, _) in FUNC_INFO.items() if not ok)
    changed = True
    while changed:
        changed = False
        for n, (ok, saves, callees, _) in FUNC_INFO.items():
            if n not in NON_ABI and not saves and callees & NON_ABI:
                NON_ABI.add(n)
                changed = True
    # SCRATCH_IN: functions that read a scratch register (X9-X17) their caller set, and - repeated - functions that
    # call one of those (they may pass their caller's value on)
    SCRATCH_IN.clear()
    SCRATCH_IN.update(n for n, (_, _, _, scratch) in FUNC_INFO.items() if scratch)
    changed = True
    while changed:
        changed = False
        for n, (_, _, callees, _) in FUNC_INFO.items():
            if n not in SCRATCH_IN and callees & SCRATCH_IN:
                SCRATCH_IN.add(n)
                changed = True
FULL_SYNC_CALLS = ("recomp_trap", "recomp_bad_jump", "recomp_unimplemented")


_TOK_RE = re.compile(r"\bX(\d+)\b")
_ASSIGN_HEAD_RE = re.compile(r"\s*X(\d+) = (?!=)")
_SAVED_RE = re.compile(r"\bX(\d+)\)")


def first_uses(lines):
    """Walking a function's statements in order (body with X0..X30 locals): how each register is first used -
    'save' (st64 of it: saved to the stack), 'set' (X19 = ... not reading it) or 'read' - and which registers it
    saves anywhere. One pass for all registers (it was a search per register per statement: the slowest part of
    translating)."""
    first, saved_any = {}, set()
    for t in re.split(r"[;{}]", "\n".join(lines)):
        regs = {int(x) for x in _TOK_RE.findall(t)}
        if not regs:
            continue
        saves = set()
        k = t.find("st64(c, ")
        if k >= 0 and (k == 0 or not (t[k - 1].isalnum() or t[k - 1] == "_")):
            saves = {int(x) for x in _SAVED_RE.findall(t[k + 8:].split("\n")[0])}
            saved_any |= saves
        m = _ASSIGN_HEAD_RE.match(t)
        target = int(m.group(1)) if m else None
        rhs = {int(x) for x in _TOK_RE.findall(t[m.end():])} if m else ()
        for n in regs:
            if n not in first:
                first[n] = "save" if n in saves else "set" if n == target and n not in rhs else "read"
    return first, saved_any


def reads_scratch(first):
    """Does a function read one of X9-X17 before setting it (its caller's value)? (first: first_uses)"""
    return any(first.get(n) in ("read", "save") for n in range(9, 18))


def follows_abi(lines, uses=None):
    """Does a function keep the calling convention for X19-X29? The first use of each must save it (st64 of it to
    the stack) or set it, and one that is set must be saved somewhere (to be restored)."""
    first, saved_any = uses or first_uses(lines)
    for n in range(19, 30):
        how = first.get(n)
        if how is None or how == "save":
            continue
        if how == "set" and n in saved_any:
            continue
        return False                                    # read first, or changed and never saved
    # the condition flags: a function reading them before setting them uses its caller's (callers
    # then store their cached flags first: see cache_registers)
    for t in re.split(r"[;{}]", "\n".join(lines)):
        if not t.strip():
            continue
        if _FLAG_FN_RE.search(t):
            break
        if _FLAG_RE.search(t):
            return False
    return True


REG_CALLS = ("recomp_call_addr", "recomp_svc", "recomp_trap", "recomp_bad_jump", "recomp_unimplemented")
_REG_RE = re.compile(r"c->x\[(\d+)\]|c->sp\b")
_CALL_RE = re.compile(r"\b(f_[0-9a-f]+|" + "|".join(REG_CALLS) + r")\(c[,)]")


def _local(m):
    return "XSP" if m.group(0) == "c->sp" else f"X{m.group(1)}"


_FLAG_RE = re.compile(r"\bc->([nzcv])\b")
_FLAG_FNS = {"add64_flags": "add64_fl", "add32_flags": "add32_fl", "logic64_flags": "logic64_fl",
             "logic32_flags": "logic32_fl", "set_nzcv": "set_nzcv_fl", "fcmp": "fcmp_fl"}
_FLAG_FN_RE = re.compile(r"\b(" + "|".join(_FLAG_FNS) + r")\(c, ")


def _local_flags(l):
    l = _FLAG_RE.sub(lambda m: "F" + m.group(1).upper(), l)
    return _FLAG_FN_RE.sub(lambda m: _FLAG_FNS[m.group(1)] + "(&FN, &FZ, &FC, &FV, ", l)


# A vector instruction works on each lane in a small loop (for (int k = 0; k < 4; k++) { r.f[k] = ...; }), and
# math-heavy functions have thousands of them: the C compiler then spent a third of its time rotating loops before
# unrolling every one (funcs_0164: 71 s, the median file 8 s). Written out lane by lane here: the same code.
_LANE_LOOP_RE = re.compile(r"for \(int k = (\d+); k < (\d+); k\+\+\) \{")
_K_RE = re.compile(r"\bk\b")


def unroll_lanes(line):
    out, i = "", 0
    while True:
        m = _LANE_LOOP_RE.search(line, i)
        if not m:
            return out + line[i:]
        depth, j = 1, m.end()                        # the body: up to the matching }
        while j < len(line) and depth:
            depth += {"{": 1, "}": -1}.get(line[j], 0)
            j += 1
        body = line[m.end():j - 1]
        if depth or _LANE_LOOP_RE.search(body):      # (unbalanced or nested: left as it is)
            out += line[i:j]
        else:
            out += line[i:m.start()] + "{" + "".join("{" + _K_RE.sub(str(k), body) + "}"   # (each lane its own block:
                                                     for k in range(int(m.group(1)), int(m.group(2)))) + "}"   # locals in it)
        i = j


# The game memory's start in a local too (M = c->mem): read through c it is loaded again after every store to game
# memory (see mld64 in recomp_runtime.h). The atomic and vector helpers keep c (they use more of it).
_MEM_RE = re.compile(r"\b(ld|st)(8|16|32|64)\(c, ")
_USED_RE = re.compile(r"\b(X\d+|XSP)\b")
_ASSIGN_RE = re.compile(r"\b(X\d+|XSP) = (?!=)")
_LFLAG_RE = re.compile(r"\bF[NZCV]\b")


def cache_registers(lines):
    lines = [_MEM_RE.sub(r"m\1\2(M, ", _REG_RE.sub(_local, l)) for l in lines]
    mem_decl = ["    uint8_t *const M = c->mem;"] if any("(M, " in l for l in lines) else []
    used = sorted({n for l in lines for n in _USED_RE.findall(l)}, key=lambda n: 99 if n == "XSP" else int(n[1:]))
    if not used:
        return mem_decl, lines
    # The condition flags are locals too (FN FZ FC FV): a compare whose flags only a branch reads
    # becomes a plain compare, the rest of its flags never computed. By the calling convention a
    # call doesn't take or keep them, so they are stored only where everything is (jumps out,
    # functions that don't keep the convention: NON_ABI) and reloaded after each call (unused
    # reloads compile away).
    lines = [_local_flags(l) for l in lines]
    flags = any(_LFLAG_RE.search(l) for l in lines)
    flag_store = "c->n = FN; c->z = FZ; c->c = FC; c->v = FV; " if flags else ""
    flag_load = "FN = c->n; FZ = c->z; FC = c->c; FV = c->v; " if flags else ""
    assigned = {n for l in lines for n in _ASSIGN_RE.findall(l)}
    written = [n for n in used if n in assigned]
    field = lambda n: "c->sp" if n == "XSP" else f"c->x[{n[1:]}]"
    callee_saved = lambda n: n == "XSP" or 19 <= int(n[1:]) <= 29
    store = "".join(f"{field(n)} = {n}; " for n in written if n == "XSP" or not callee_saved(n))
    store_args = "".join(f"{field(n)} = {n}; " for n in written                 # (for called functions not in SCRATCH_IN)
                         if n == "XSP" or not (callee_saved(n) or n in SCRATCH_REGS))
    load = "".join(f"{n} = {field(n)}; " for n in used if not callee_saved(n))
    store_all = "".join(f"{field(n)} = {n}; " for n in written)
    load_all = "".join(f"{n} = {field(n)}; " for n in used)
    out = []
    for l in lines:
        # wrap each register-visible call: store before, reload after (scan for its closing ")")
        res, i = "", 0
        for m in _CALL_RE.finditer(l):
            if m.start() < i:
                continue
            depth, j = 0, l.index("(", m.start())
            while j < len(l):
                if l[j] == "(":
                    depth += 1
                elif l[j] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            end = j + 1
            if end < len(l) and l[end] == ";":
                end += 1
            callee, jump = m.group(1), l[end:].lstrip().startswith("return;")
            full = jump or callee in FULL_SYNC_CALLS or callee in NON_ABI
            pre = store_all + flag_store if full else \
                store_args if callee.startswith("f_") and callee not in SCRATCH_IN else store
            res += l[i:m.start()] + "{ " + pre + l[m.start():end] + " " + \
                (load_all if full else load) + flag_load + "}"
            i = end
        l = res + l[i:]
        out.append(re.sub(r"\breturn;", "{ " + store + "return; }", l) if store else l)
    decls = mem_decl + ["    uint64_t " + ", ".join(f"{n} = {field(n)}" for n in used) + ";"]
    if flags:
        decls.append("    uint8_t FN = c->n, FZ = c->z, FC = c->c, FV = c->v;")
    return decls, out


def emit_image(img):
    out = ["", "/* ---- program memory image (test builds only) ---- */", "#include <stdlib.h>"]
    for idx, seg in enumerate(img.segments):
        data = bytes(seg.data).rstrip(b"\0")   # trailing zeros (and the zeroed .bss part) come from calloc
        out.append(f"static const uint8_t seg{idx}[{max(len(data), 1)}] = {{")
        for k in range(0, len(data), 24):
            out.append("    " + ",".join(str(b) for b in data[k:k + 24]) + ",")
        out.append("};")
    mem_size = ((img.mem_end() + 0xFFFF) & ~0xFFFF) + STACK_SIZE
    out += [
        f"const uint64_t recomp_mem_size = {hx(mem_size)};",
        f"const uint64_t recomp_stack_top = {hx(mem_size - 16)};",
        "void recomp_init(CPU *c) {",
        "    memset(c, 0, sizeof *c);",
        "    c->mem = calloc(1, recomp_mem_size);",
        "    c->mem_size = recomp_mem_size;",
    ]
    for idx, seg in enumerate(img.segments):
        n = len(bytes(seg.data).rstrip(b"\0"))
        if n:
            out.append(f"    memcpy(c->mem + {hx(seg.vaddr)}, seg{idx}, {n});")
    out += ["    c->sp = recomp_stack_top;", "    c->excl_addr = ~0ull;", "}"]
    return out


# Build IDs of Link's Awakening's main executable (source: https://zeldamods.org/las/Versions)
KNOWN_BUILDS = {
    "ae16f71e002af8cb059a9a74c4d90f34ba984892": "Link's Awakening v1.0.0  <- the version we target",
    "909e904af78ac1b8deefe97ab2ccdb51968f0ec7": "Link's Awakening v1.0.1  (update applied! we target v1.0.0)",
}


def identify(build_id):
    return next((v for k, v in KNOWN_BUILDS.items() if build_id.hex().startswith(k)), None)


def write_report(path, img, fs, stats, seconds):
    lines = ["ZLAA recompiler report", "=" * 40, ""]
    lines.append("Modules:")
    for m in img.modules:
        bid = m.build_id.rstrip(bytes(1)).hex()
        lines.append(f"  {m.name:<10} base 0x{m.base:x}  size 0x{m.size:x}  "
                     f"text 0x{m.text[1] - m.text[0]:x}  build id {bid}")
        known = identify(m.build_id)
        if known:
            lines.append(f"             = {known}")
    lines.append("")
    counts = fs.counts()
    lines.append(f"Functions found: {len(fs.funcs)}")
    for src, n in counts.items():
        lines.append(f"  from {src:<9} {n}")
    lines.append("")
    total_bad = sum(stats.unsupported.values())
    pct = 100.0 * (stats.instructions - total_bad) / max(stats.instructions, 1)
    lines.append(f"Instructions: {stats.instructions}  translated: {stats.instructions - total_bad} ({pct:.2f}%)")
    lines.append(f"Functions containing an unsupported instruction: {stats.unsupported_funcs} of {len(fs.funcs)}")
    lines.append(f"Jumps into the middle of another function (need handling later): {stats.bad_jumps}")
    lines.append(f"Functions with a BR that could land anywhere (every instruction a label): {stats.unknown_br_funcs}")
    lines.append("")
    lines.append("Unsupported instructions by category:")
    for why, n in stats.unsupported_why.most_common():
        lines.append(f"  {n:>9}  {why}")
    lines.append("")
    lines.append("Unsupported instructions by mnemonic:")
    for mnem, n in stats.unsupported.most_common():
        lines.append(f"  {n:>9}  {mnem}")
    if img.notes:
        lines += ["", "Loader notes:"] + [f"  - {n}" for n in img.notes]
    lines += ["", f"Took {seconds:.1f} s"]
    text = "\n".join(lines) + "\n"
    if path:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
    return text


def fork_map(jobs, tasks, fn, progress, scratch):
    """[fn(t) for t in tasks], in `jobs` forked worker processes (tasks dealt out in turn), calling progress(share
    done) as they go. Not the multiprocessing module: Android's Python has no sem_open, which its locks need. The
    workers see everything this process had at the fork; each sends a byte per task done down a pipe, then its
    results (pickled) through a file in `scratch`."""
    if jobs <= 1 or len(tasks) < 2 or not hasattr(os, "fork"):
        out = []
        for k, t in enumerate(tasks):
            out.append(fn(t))
            progress((k + 1) / len(tasks))
        return out
    import pickle
    import select
    import traceback
    sys.stdout.flush()
    sys.stderr.flush()
    workers = []
    for j in range(min(jobs, len(tasks))):
        path = os.path.join(scratch, f".recomp-worker-{os.getpid()}-{j}.pickle")
        r, w = os.pipe()
        pid = os.fork()
        if pid == 0:                                 # the worker
            code = 1
            try:
                os.close(r)
                res = {}
                for i in range(j, len(tasks), jobs):
                    res[i] = fn(tasks[i])
                    os.write(w, b".")
                with open(path, "wb") as f:
                    pickle.dump(res, f, protocol=pickle.HIGHEST_PROTOCOL)
                code = 0
            except BaseException:
                traceback.print_exc()
                sys.stderr.flush()
            os._exit(code)
        os.close(w)
        workers.append((pid, r, path))
    done, pipes = 0, {r for _, r, _ in workers}
    while pipes:
        for r in select.select(list(pipes), [], [])[0]:
            got = os.read(r, 4096)
            if not got:
                pipes.discard(r)
                os.close(r)
            else:
                done += len(got)
                progress(done / len(tasks))
    out, failed = [None] * len(tasks), False
    for pid, _, path in workers:
        _, status = os.waitpid(pid, 0)
        if status != 0 or not os.path.exists(path):
            failed = True
            continue
        with open(path, "rb") as f:
            for i, v in pickle.load(f).items():
                out[i] = v
        os.remove(path)
    if failed:
        sys.exit("recomp.py: a worker process failed")
    return out


def main():
    ap = argparse.ArgumentParser(description="Recompile ARM64 code (ELF, NSO or ExeFS folder) into C")
    ap.add_argument("input")
    ap.add_argument("-o", "--output", help="output .c file, or a folder for chunked output")
    ap.add_argument("--report", help="write a coverage report here")
    ap.add_argument("--embed-image", action="store_true", help="embed memory image + recomp_init (tests)")
    ap.add_argument("--symbols", help="write a list of function name -> address here")
    ap.add_argument("--no-comments", action="store_true", help="don't put disassembly comments in the C")
    ap.add_argument("--chunk-insns", type=int, default=CHUNK_INSNS,
                    help="chunked output: about this many instructions per .c file")
    ap.add_argument("--jobs", "-j", type=int, default=1, help="worker processes for the two passes (chunked output)")
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0x8000000, help="load address for NSO modules")
    ap.add_argument("--patch", action="append", default=[], metavar="FILE",
                    help="a mod's code patch (.pchtxt or .ips) written into the game before translating (repeatable)")
    ap.add_argument("--hot", default="auto", metavar="FILE",
                    help="the functions that run in play (hex addresses, one per line): the others go to cold_*.c, "
                         "which the builders compile without optimizing (faster). auto: hot/<main build id>.txt if "
                         "there is one; none: all in funcs_*.c")
    ap.add_argument("--calls", default="auto", metavar="FILE",
                    help="indirect call sites and the function each nearly always calls (hex 'site target' lines, "
                         "tools/hot/make_calls.py): those sites call it directly when it is the target. auto: "
                         "calls/<main build id>.txt if there is one; none: no list")
    ap.add_argument("--record", action="store_true",
                    help="a library that records which functions run (to make a --hot list: tools/hot/make_hot.py): "
                         "every 20 s into $LAA_RECORD_FILE, added to what is there")
    ap.add_argument("--progress", action="store_true",
                    help="print 'progress <0..1>' lines (stdout) for a progress bar (the app's on-device build)")
    args = ap.parse_args()

    def progress(x):
        if args.progress:
            print(f"progress {x:.3f}", flush=True)

    # (the shares are the steps' times: loading ~2%, finding the functions ~6%, the first pass ~67%, writing the C ~24%)
    t0 = time.time()
    img = load(args.input, args.base)
    if args.patch:                                   # (before anything reads the code)
        import patches
        for line in patches.apply(img, args.patch):
            print(f"patch: {line}", file=sys.stderr)
    progress(0.02)
    wide = wide_sites(img)
    if wide:
        print(f"Fill Screen: {wide} aspect sites", file=sys.stderr)
    option_features = option_sites(img)
    if option_features:
        print(f"game options: {' '.join(option_features)} ({len(_OPTION)} sites)", file=sys.stderr)
    fs = discover(img)
    progress(0.08)
    funcs = fs.funcs
    import arm64
    calls, tails = read_calls(args.calls, img)
    arm64.CALL_TARGETS = {site: t for site, t in calls.items() if t in funcs}
    TAIL_TARGETS.update({f: t for f, t in tails.items() if f in funcs and t in funcs})
    if calls or tails:
        print(f"  direct calls to the usual target: {len(arm64.CALL_TARGETS)} indirect call sites, "
              f"{len(TAIL_TARGETS)} functions' indirect tail calls", file=sys.stderr)
    stats = Stats()
    comments = not args.no_comments

    single = args.output and args.output.endswith(".c")
    chunked = args.output and not single
    if chunked:
        os.makedirs(args.output, exist_ok=True)
        write_if_changed(os.path.join(args.output, "funcs.h"),
                         '#include "recomp_runtime.h"\n' + "".join(f"void {cname(a)}(CPU *c);\n" for a in funcs))

    # Chunks are cut by instruction count, not function count: function sizes vary wildly,
    # and a parallel build waits for its slowest file, so similar-sized chunks build fastest.
    # Each chunk declares only the functions it names, not all of funcs.h (~150,000 prototypes, 3.5 MB: parsing it in
    # every chunk was ~7% of the game's compile time; the code is the same)
    known = {cname(a) for a in funcs} if chunked else set()

    order = {a: i for i, a in enumerate(sorted(funcs))}   # (--record: one byte per function, in address order)
    entry = re.compile(r"^void f_([0-9a-f]+)\(CPU \*c\) \{$", re.M)

    def write_chunk(name, codes):
        body = "".join(codes)
        if args.record:
            body = "extern unsigned char recomp_record[];\n" + entry.sub(
                lambda m: m[0] + f" recomp_record[{order[int(m[1], 16)]}] = 1;", body)
        used = sorted(set(re.findall(r"\bf_[0-9a-f]+\b", body)) & known)
        write_if_changed(os.path.join(args.output, name),
                         '/* Generated by recomp.py - do not edit */\n#include "recomp_runtime.h"\n' + VEC_HELPERS + '\n'
                         + "".join(f"void {n}(CPU *c);\n" for n in used) + "\n" + body)

    out_f, items = None, list(funcs.items())
    jobs = max(1, args.jobs) if chunked else 1       # (the passes in worker processes: chunked output only)
    if single:
        out_f = open(args.output, "w")
        out_f.write(f"/* Generated by recomp.py from {os.path.basename(args.input)} - do not edit */\n")
        out_f.write('#include "recomp_runtime.h"\n' + VEC_HELPERS + '\n')
        out_f.writelines(f"void {cname(a)}(CPU *c);\n" for a in funcs)

    # The chunks of the C files (chunked output): both passes work through them. With a list of the functions that
    # run in play (hot/<main build id>.txt), the others go to their own chunks, cold_*.c, which Build Game compiles
    # at -O0: ~2.5x faster to compile, ~4x bigger and slower code, but code nobody's play has run
    groups, prefixes = [], []
    if chunked:
        hot = read_hot(args.hot, img)
        for prefix, part in (("funcs", [it for it in items if hot is None or it[0] in hot]),
                             ("cold", [it for it in items if hot is not None and it[0] not in hot])):
            cur, n = [], 0
            for item in part:
                cur.append(item)
                n += item[1][1] // 4
                if n >= args.chunk_insns:
                    groups.append(cur)
                    cur, n = [], 0
            if cur:
                groups.append(cur)
            prefixes += [prefix] * (len(groups) - len(prefixes))
        if hot is not None:
            COLD.update(a for a in funcs if a not in hot)
            print(f"  {sum(1 for a in funcs if a in hot)} of {len(funcs)} functions are hot, "
                  f"{prefixes.count('cold')} cold chunks", file=sys.stderr)

    run_id = os.getpid()                             # (this process's: the workers have their own)

    def kept(index):                                 # (a chunk's translation, from the first pass to the second)
        return os.path.join(args.output, f".recomp-translated-{run_id}-{index:04d}")

    # First pass: which functions keep the calling convention. Chunked, it keeps each chunk's translation in a file
    # (zlib: ~1/5 of the C's size) for the second pass, which then doesn't translate again: -25% time; the memory
    # stays one chunk per worker
    def collect(task):
        index, part = task
        FUNC_INFO.clear()
        st = Stats()
        ts = [translate_function(img, funcs, addr, name, size, st, comments if chunked else False) for addr, (name, size) in part]
        for t in ts:
            collect_info(t)
        if chunked:
            with open(kept(index), "wb") as f:
                f.write(zlib.compress(marshal.dumps(ts), 1))
        return dict(FUNC_INFO), st

    t_abi = time.time()
    tasks = list(enumerate(groups)) if chunked else list(enumerate(items[i:i + 500] for i in range(0, len(items), 500)))
    infos = fork_map(jobs, tasks, collect, lambda f: progress(0.08 + 0.67 * f), args.output)
    FUNC_INFO.clear()
    for d, _ in infos:
        FUNC_INFO.update(d)
    find_non_abi()
    FUNC_INFO.clear()
    print(f"  {len(NON_ABI)} functions don't keep the calling convention, {len(SCRATCH_IN)} may read a scratch "
          f"register their caller set ({time.time() - t_abi:.0f} s to find them)", file=sys.stderr)

    # Second pass: the C
    chunk_names = []
    if chunked:
        for _, st in infos:                          # (the instructions were counted in the first pass)
            stats.add(st)

        def emit(task):
            index, _ = task
            with open(kept(index), "rb") as f:
                ts = marshal.loads(zlib.decompress(f.read()))
            os.remove(kept(index))
            codes = ["\n".join(finish_function(t)) + "\n\n" for t in ts]
            name = f"{prefixes[index]}_{index:04d}.c"
            write_chunk(name, codes)
            return name

        chunk_names = fork_map(jobs, list(enumerate(groups)), emit, lambda f: progress(0.75 + 0.24 * f), args.output)
    else:
        for k, (addr, (name, size)) in enumerate(items):
            code = "\n".join(recompile_function(img, funcs, addr, name, size, stats, comments)) + "\n\n"
            if out_f:
                out_f.write(code)
            if k % 5000 == 0:
                progress(0.65 + 0.34 * k / len(items))

    if chunked:
        # Remove chunks left over from an earlier run that produced more of them
        for old in os.listdir(args.output):
            if (old.startswith(("funcs_", "cold_")) and old.endswith(".c") and old not in chunk_names) or \
                    old.startswith((".recomp-translated-", ".recomp-worker-")):   # (and an interrupted run's leftovers)
                os.remove(os.path.join(args.output, old))
        # The list of generated files, for CMakeLists.txt, and the build id of main (the first 8
        # bytes in hex): the game library is libgame-<that>.so, how the runtime finds it (game_lib.c)
        main_id = next((m.build_id[:8].hex().upper() for m in img.modules if m.name == "main"), "NOMAIN")
        write_if_changed(os.path.join(args.output, "sources.cmake"),
                         "set(GAME_SOURCES\n" + "".join(f"    ${{GAME_GEN_DIR}}/{n}\n" for n in chunk_names)
                         + "    ${GAME_GEN_DIR}/functable.c\n)\n" + f"set(GAME_BUILD_ID {main_id})\n")

    if args.output:
        table = ['#include "funcs.h"\n'] if chunked else []
        table.append("const RecompFuncEntry recomp_func_table[] = {\n")
        table += [f"    {{ {hx(a)}, {cname(a)} }},  /* {n} */\n" for a, (n, _) in funcs.items()]
        table.append("};\n")
        table.append(f"const uint64_t recomp_func_count = {len(funcs)};\n")
        if chunked:
            table.append("const RecompModuleInfo recomp_modules[] = {\n")
            for m in img.modules:
                bid = ",".join(f"0x{b:02x}" for b in m.build_id[:32].ljust(32, bytes(1)))
                table.append(f'    {{ "{m.name}", {hx(m.base)}, {hx(m.size)}, {{ {bid} }} }},\n')
            table.append("};\n")
            table.append(f"const uint64_t recomp_module_count = {len(img.modules)};\n")
        if args.record and chunked:
            main_id = next((m.build_id[:8].hex().upper() for m in img.modules if m.name == "main"), "NOMAIN")
            table.append(RECORD_C.replace("@N@", str(len(funcs))).replace("@ID@", main_id))
        features = (["wide-aspect"] if _WIDE else []) + option_features
        if features:                                 # (what the runtime looks for: game_lib.c, "zlaa-features: ...")
            table.append(f'__attribute__((visibility("default"))) const char recomp_game_features[] = '
                         f'"zlaa-features: {" ".join(features)}";\n')
        if args.embed_image:
            table.append("\n".join(emit_image(img)) + "\n")
        if chunked:
            write_if_changed(os.path.join(args.output, "functable.c"), "".join(table))
        else:
            out_f.writelines(table)
            out_f.close()

    if args.symbols:
        with open(args.symbols, "w") as f:
            for a, (n, _) in funcs.items():
                f.write(f"{n} {a:#x}\n")

    report = write_report(args.report, img, fs, stats, time.time() - t0)
    total_bad = sum(stats.unsupported.values())
    if args.report:
        print(f"Report written to {args.report}")
        print("\n".join(report.splitlines()[2:14]))
    else:
        print(f"{args.input}: {len(funcs)} functions, {stats.instructions - total_bad} instructions translated, "
              f"{total_bad} unsupported")
        for mnem, count in stats.unsupported.most_common(20):
            print(f"    unsupported: {mnem} x{count}")
    return 1 if total_bad else 0


if __name__ == "__main__":
    sys.exit(main())
