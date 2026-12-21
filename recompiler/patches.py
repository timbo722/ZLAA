"""
patches.py - mods' code patches (.pchtxt text patches, .ips binary patches) applied to the loaded game before it is
translated.

The game's code is translated ahead of time, so a patch that changes instructions (an aspect ratio, a "do nothing"
instruction) only works if it is in the code the recompiler reads: recomp.py --patch FILE. The formats are read as the
app reads data patches (runtime/mods.c): positions count from the start of the program file, its 0x100-byte header
included, so the position in memory is offset + offset_shift - 0x100; a .pchtxt names its program file with
"@nsobid-<build id>", an .ips by its own file name.

code_files() picks a mod's files that change code exactly as mods.c does, and key() names a set of them as mods_code
does: the game library built with them is libgame-<main id>-<key>.so, and the app looks for that name.
"""
import os
import struct


def _hexval(c):
    return int(c, 16) if c in "0123456789abcdefABCDEF" else -1


def _leading_hex(s):
    """The hex digits s starts with (a build id), upper case, at most 64"""
    out = ""
    for c in s:
        if _hexval(c) < 0 or len(out) >= 64:
            break
        out += c
    return out.upper()


def parse_pchtxt(text):
    """(build id, [(module offset, bytes)]) of the @enabled lines; None when a line can't be read"""
    build_id, patches, enabled, little, shift = "", [], False, False, 0
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("//"):
            continue
        low = line.lower()
        if low.startswith("@nsobid-"):
            build_id = _leading_hex(line[8:])
        elif low.startswith("@flag"):
            parts = line[5:].split()
            if len(parts) >= 2 and parts[0] == "offset_shift":
                shift = int(parts[1], 0)
        elif low.startswith("@enabled"):
            enabled = True
        elif low.startswith("@disabled"):
            enabled = False
        elif low.startswith("@stop"):
            break
        elif low.startswith("@little-endian"):
            little = True
        elif low.startswith("@big-endian"):
            little = False
        elif line.startswith("@"):
            continue
        elif enabled and _hexval(line[0]) >= 0:
            head, _, rest = line.partition(" ")
            if not rest and "\t" in line:
                head, _, rest = line.partition("\t")
            try:
                off = int(head, 16)
            except ValueError:
                continue                                  # (not a patch line)
            rest = rest.strip()
            if rest.startswith('"'):
                end = rest.find('"', 1)
                data = rest[1:end if end > 0 else None].encode("latin-1").decode("unicode_escape").encode("latin-1")
            else:
                hexs = ""
                for c in rest:
                    if _hexval(c) < 0:
                        break
                    hexs += c
                data = bytes.fromhex(hexs[:len(hexs) // 2 * 2])
                if little:
                    data = data[::-1]
            if off + shift < 0x100:
                return None
            if data:
                patches.append((off + shift - 0x100, data))
    return build_id, patches


def parse_ips(b, name):
    """(build id from the file name, [(module offset, bytes)]); None if it isn't IPS/IPS32"""
    wide = b[:5] == b"IPS32"
    if not wide and b[:5] != b"PATCH":
        return None
    at, ow, patches = 5, 4 if wide else 3, []
    while True:
        if at + ow > len(b):
            return None
        if (not wide and b[at:at + 3] == b"EOF") or (wide and b[at:at + 4] == b"EEOF"):
            break
        off = int.from_bytes(b[at:at + ow], "big")
        at += ow
        if at + 2 > len(b) or off < 0x100:
            return None
        size = int.from_bytes(b[at:at + 2], "big")
        at += 2
        if size:
            if at + size > len(b):
                return None
            patches.append((off - 0x100, b[at:at + size]))
            at += size
        else:                                             # a run: a count and one byte
            if at + 3 > len(b):
                return None
            run = int.from_bytes(b[at:at + 2], "big")
            patches.append((off - 0x100, bytes([b[at + 2]]) * run))
            at += 3
    return _leading_hex(os.path.basename(name)), patches


def _module_for(img, build_id):
    want = build_id.rstrip("0")                           # (ids are often written without their trailing zeros)
    if len(want) < 8:
        return None
    for m in img.modules:
        if m.build_id.hex().upper().startswith(want):
            return m
    return None


def apply(img, paths):
    """Write each patch file's bytes into img (only into its own program file, inside it); a line per file"""
    report = []
    for path in paths:
        with open(path, "rb") as f:
            raw = f.read()
        parsed = parse_ips(raw, path) if raw[:5] in (b"PATCH", b"IPS32") else parse_pchtxt(raw.decode("utf-8", "replace"))
        if parsed is None:
            raise ValueError(f"{path}: not a patch file this recompiler can read")
        build_id, patches = parsed
        mod = _module_for(img, build_id)
        if mod is None:
            report.append(f"{os.path.basename(path)}: for another game version ({build_id[:16] or 'no build id'}): skipped")
            continue
        for off, data in patches:
            if off < 0 or off + len(data) > mod.size:
                raise ValueError(f"{path}: patch at 0x{off:x} is outside {mod.name}")
            addr = mod.base + off
            seg = img.find(addr)
            if seg is None or addr + len(data) > seg.end:
                raise ValueError(f"{path}: patch at 0x{off:x} crosses a segment of {mod.name}")
            seg.data[addr - seg.vaddr:addr - seg.vaddr + len(data)] = data
        report.append(f"{os.path.basename(path)}: {len(patches)} patches in {mod.name}")
    return report


# ---- which files change code, and their key (as runtime/mods.c: read_patch_file, mods_code) ----

MODULES = ("rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7",
           "subsdk8", "subsdk9", "sdk")

# "Stable 60fps": two "do nothing" instructions over the calls that count missed screen refreshes; ZLAA keeps 60 fps
# anyway, so it isn't built in
FPS60 = {"AE16F71E002AF8CB": (0x1019608, 0x1019628), "909E904AF78AC1B8": (0x10196D8, 0x10196F8)}


class _Header:
    def __init__(self, name, h):
        self.name = name
        self.build_id = h[0x40:0x60].hex().upper()
        text_off, text_size = struct.unpack_from("<II", h, 0x14)
        data_off, data_size = struct.unpack_from("<II", h, 0x34)
        self.text = (text_off, text_off + text_size)
        self.data_end = data_off + data_size


def headers(exefs_dir):
    """The program files' headers in exefs_dir (names, build ids, where the code is, where the data ends)"""
    out = []
    for name in MODULES:
        try:
            with open(os.path.join(exefs_dir, name), "rb") as f:
                h = f.read(0x100)
        except OSError:
            continue
        if len(h) == 0x100 and h[:4] == b"NSO0":
            out.append(_Header(name, h))
    return out


def _header_for(hdrs, build_id):
    want = build_id.rstrip("0")
    if len(want) < 8:
        return None
    return next((m for m in hdrs if m.build_id.startswith(want)), None)


def is_code(path, hdrs):
    """True if the patch file changes code in one of these program files (and isn't the 60 fps patch)"""
    try:
        with open(path, "rb") as f:
            raw = f.read()
    except OSError:
        return False
    parsed = parse_ips(raw, path) if path.lower().endswith(".ips") else parse_pchtxt(raw.decode("utf-8", "replace"))
    if parsed is None:
        return False
    build_id, ps = parsed
    m = _header_for(hdrs, build_id)
    if m is None:
        return False
    code = 0
    for off, data in ps:
        if off < 0 or off > m.data_end or len(data) > m.data_end - off:
            return False                                  # (can't be placed: the whole file is left out)
        if off < m.text[1] and off + len(data) > m.text[0]:
            code += 1
    if not code:
        return False
    fps = FPS60.get(m.build_id[:16])
    if fps and len(ps) == 2 and all(len(d) == 4 and d == b"\x1f\x20\x03\xd5" and o in fps for o, d in ps):
        return False
    return True


def _find_dir(root, want, depth=6):
    """The first folder named want (any case), breadth first, a few levels down (as mods.c find_dir)"""
    level = [(root, 0)]
    while level:
        nxt = []
        for d, dep in level:
            try:
                names = sorted(n for n in os.listdir(d) if not n.startswith("."))
            except OSError:
                continue
            for n in names:
                full = os.path.join(d, n)
                if not os.path.isdir(full):
                    continue
                if n.lower() == want:
                    return full
                if dep < depth:
                    nxt.append((full, dep + 1))
        level = nxt
    return None


def _patch_names(d):
    return sorted(f for f in os.listdir(d) if f.lower().endswith((".pchtxt", ".ips")))


def mod_patch_files(mod_dir):
    """A mod folder's .pchtxt / .ips files (its exefs folder, or exefs_patches/<name>), sorted by name"""
    found = _find_dir(mod_dir, "exefs")
    if not found:
        found = _find_dir(mod_dir, "exefs_patches")
        if found and not _patch_names(found):
            subs = [os.path.join(found, d) for d in sorted(os.listdir(found))
                    if not d.startswith(".") and os.path.isdir(os.path.join(found, d))]
            found = next((d for d in subs if _patch_names(d)), None)
    return [os.path.join(found, f) for f in _patch_names(found)] if found else []


def _fnv1a(b, h=0xcbf29ce484222325):
    for c in b:
        h = ((h ^ c) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def key(paths):
    """8 hex digits naming these patch files by their contents (in any order); "" for none"""
    if not paths:
        return ""
    hashes = []
    for p in paths:
        with open(p, "rb") as f:
            hashes.append(_fnv1a(f.read()))
    h = 0xcbf29ce484222325
    for v in sorted(hashes):
        h = _fnv1a(b"%016X," % v, h)
    return "%08X" % (h >> 32)
