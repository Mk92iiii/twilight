"""anchors - find the v0-specific guest addresses used by the runtime in another build of the game (13.0.x update).

Usage:
  py -3 -I anchors.py record <exefs_v0_dir> <out.json>     signatures of every anchor in v0 (+ uniqueness check)
  py -3 -I anchors.py find   <out.json> <exefs_new_dir>     locate each anchor in the new modules

A signature is a window of instructions around the address; the bits that change when code moves are masked
(branch/literal/ADR(P) offsets, and the lo12 immediate of ADD/LDR/STR that use a register set by ADRP in the window).
An anchor is only trusted when its signature matches exactly once.
"""
import json
import struct
import sys

# (name, module, absolute guest address in v0, where it is used)
BASES = {"rtld": 0x07E00000, "main": 0x08000000, "subsdk0": 0x0E600000, "sdk": 0x0EE00000}
ANCHORS = [
    ("fiber_init_a",   "sdk", 0x0EE00000 + 0xB3130,  "runtime/fiber.c"),
    ("fiber_dispatch_a", "sdk", 0x0EE00000 + 0xB318C, "runtime/fiber.c"),
    ("fiber_init_b",   "sdk", 0x0EE00000 + 0x4D1450, "runtime/fiber.c"),
    ("fiber_dispatch_b", "sdk", 0x0EE00000 + 0x4D1470, "runtime/fiber.c"),
    ("abort",          "sdk", 0x0EE00000 + 0x487C34, "runtime/kernel.c"),
    ("unwind_jumpto",  "sdk", 0x0EE00000 + 0x47C6A8, "runtime/kernel.c"),
    ("terminate",      "sdk", 0x0EE00000 + 0x47531C, "runtime/kernel.c"),
    ("nvn_bootstrap",  "sdk", 0x0EE00000 + 0x3E95B0, "runtime/nvn.c"),
    ("font_override",  "sdk", 0xF08F410, "tools/patches/sdk.txt"),
    ("font_result_a",  "sdk", 0xF08F314, "tools/patches/sdk.txt"),
    ("font_result_b",  "sdk", 0xF0909BC, "tools/patches/sdk.txt"),
    ("font_scale",     "sdk", 0xF08DF10, "tools/patches/sdk.txt"),
    ("sub_patch_from", "subsdk0", 0xE677914, "tools/patches/subsdk0.txt"),
    ("sub_patch_to",   "subsdk0", 0xE677988, "tools/patches/subsdk0.txt"),
    ("font_probe_a",   "main", 0x907DB40, "tools/patches/main.txt"),
    ("font_probe_b",   "main", 0x90835B0, "tools/patches/main.txt"),
    ("font_probe_c",   "main", 0xA94BF80, "tools/patches/main.txt"),
    ("font_probe_d",   "main", 0xAE621A0, "tools/patches/main.txt"),
]
WINDOWS = [(0, 24), (-8, 16), (-16, 16), (0, 48), (-24, 24)]   # (first instr, count) relative to the address


def masks(words):
    """per-instruction masks: 1 bits = must match"""
    m = []
    adrp_regs = set()
    for w in words:
        mk = 0xFFFFFFFF
        if (w & 0x7C000000) == 0x14000000: mk = 0xFC000000                      # B / BL
        elif (w & 0xFF000010) == 0x54000000: mk = 0xFF00001F                    # B.cond
        elif (w & 0x7E000000) == 0x34000000: mk = 0xFF00001F                    # CBZ / CBNZ
        elif (w & 0x7E000000) == 0x36000000: mk = 0xFFF8001F                    # TBZ / TBNZ
        elif (w & 0x1F000000) == 0x10000000:                                    # ADR / ADRP
            mk = 0x9F00001F
            if w & 0x80000000: adrp_regs.add(w & 31)
        elif (w & 0x3B000000) == 0x18000000: mk = 0xFF00001F                    # LDR literal
        elif (w & 0x7F800000) == 0x11000000 and ((w >> 5) & 31) in adrp_regs:   # ADD imm (lo12)
            mk = 0xFFC003FF
        elif (w & 0x3B000000) == 0x39000000 and ((w >> 5) & 31) in adrp_regs:   # LDR/STR unsigned offset
            mk = 0xFFC003FF
        m.append(mk)
    return m


def load(exefs, mod):
    meta = json.load(open(f"{exefs}/modules.json"))[mod]
    img = open(f"{exefs}/{mod}.bin", "rb").read()
    t = meta["segments"]["text"]
    return img, t["offset"], t["offset"] + t["size"], meta["build_id"]


# ---------------------------------------------------------------- PLT stubs (adrp x16 / ldr x17,[x16,#o] / add / br x17)
def dyn(img):
    """dynamic info from the MOD0 header: {tag: value}, plus the JMPREL entries as {got_offset: symbol name}"""
    mod0 = struct.unpack_from("<I", img, 4)[0]
    dynoff = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
    tags, i = {}, dynoff
    while True:
        t, v = struct.unpack_from("<qQ", img, i); i += 16
        if t == 0: break
        tags[t] = v
    symtab, strtab, jmprel, pltsz = tags[6], tags[5], tags[23], tags[2]
    slots = {}
    for r in range(jmprel, jmprel + pltsz, 24):
        off, info, _ = struct.unpack_from("<QQq", img, r)
        nm = struct.unpack_from("<I", img, symtab + 24 * (info >> 32))[0]
        e = img.index(bytes(1), strtab + nm)
        slots[off] = img[strtab + nm:e].decode()
    return slots


def plt_got(img, off):
    """GOT offset loaded by the PLT stub at off, or None"""
    a, l = struct.unpack_from("<2I", img, off)
    if (a & 0x9F00001F) != 0x90000010 or (l & 0xFFC003FF) != 0xF9400211: return None
    imm = ((a >> 29) & 3) | (((a >> 5) & 0x7FFFF) << 2)
    if imm & (1 << 20): imm -= 1 << 21
    return ((off & ~0xFFF) + (imm << 12)) + ((l >> 10) & 0xFFF) * 8


def plt_find(img, lo, hi, got):
    out = []
    for off in range(lo, hi - 8, 4):
        g = plt_got(img, off)
        if g == got: out.append(off)
    return out


def matches(img, lo, hi, words, mk):
    """all instruction indexes in [lo,hi) where the masked window matches"""
    # anchor the search on the longest run of fully-significant instructions
    best, bs, run, rs = 0, 0, 0, 0
    for i, m in enumerate(mk):
        if m == 0xFFFFFFFF:
            if run == 0: rs = i
            run += 1
            if run > best: best, bs = run, rs
        else:
            run = 0
    if best < 3:
        return None
    key = b"".join(struct.pack("<I", w) for w in words[bs:bs + best])
    out, pos = [], lo
    n = len(words)
    while True:
        p = img.find(key, pos, hi)
        if p < 0: break
        pos = p + 4
        if p % 4: continue
        start = p - 4 * bs
        if start < lo or start + 4 * n > hi: continue
        cand = struct.unpack_from(f"<{n}I", img, start)
        if all((c & m) == (w & m) for c, w, m in zip(cand, words, mk)):
            out.append(start)
    return out


def record(exefs, outp):
    cache, res, ok = {}, {}, True
    for name, mod, addr, used in ANCHORS:
        if mod not in cache: cache[mod] = load(exefs, mod)
        img, lo, hi, bid = cache[mod]
        off = addr - BASES[mod]
        chosen = None
        for first, cnt in WINDOWS:
            s = off + 4 * first
            if s < lo or s + 4 * cnt > hi: continue
            words = list(struct.unpack_from(f"<{cnt}I", img, s))
            mk = masks(words)
            hits = matches(img, lo, hi, words, mk)
            if hits == [s]:
                chosen = {"first": first, "words": words, "masks": mk}
                break
        if chosen is None and plt_got(img, off) is not None:
            got = plt_got(img, off)
            name_sym = dyn(img).get(got)
            hits = plt_find(img, lo, hi, got)
            if name_sym and hits == [off]:
                chosen = {"plt_symbol": name_sym}
        status = ("unique PLT stub of " + chosen["plt_symbol"]) if chosen and "plt_symbol" in chosen else "unique" if chosen else "NOT UNIQUE"
        ok &= chosen is not None
        print(f"{name:18s} {mod:8s} {addr:#x} (+{off:#x}) {status}" + (f" window {chosen['first']},{len(chosen['words'])}" if chosen and "words" in chosen else ""))
        res[name] = {"module": mod, "v0_addr": addr, "used_in": used, "sig": chosen}
    for mod, (_, _, _, bid) in cache.items():
        res.setdefault("_build_ids", {})[mod] = bid
    json.dump(res, open(outp, "w"), indent=1)
    print("all anchors unique in v0" if ok else "SOME ANCHORS ARE NOT UNIQUE")


def find(sigp, exefs):
    sig = json.load(open(sigp))
    cache = {}
    for name, a in sig.items():
        if name.startswith("_"): continue
        mod = a["module"]
        if mod not in cache: cache[mod] = load(exefs, mod)
        img, lo, hi, bid = cache[mod]
        same = bid == sig["_build_ids"][mod]
        s = a["sig"]
        if s is None:
            print(f"{name:18s} no v0 signature"); continue
        if "plt_symbol" in s:
            gots = [g for g, n in dyn(img).items() if n == s["plt_symbol"]]
            new = [BASES[mod] + h for g in gots for h in plt_find(img, lo, hi, g)]
        else:
            hits = matches(img, lo, hi, s["words"], s["masks"]) or []
            new = [BASES[mod] + h - 4 * s["first"] for h in hits]
        tag = "same module build" if same else "new module build"
        if len(new) == 1:
            print(f"{name:18s} {mod:8s} v0 {a['v0_addr']:#x} -> {new[0]:#x} ({tag})")
        else:
            print(f"{name:18s} {mod:8s} v0 {a['v0_addr']:#x} -> {len(new)} matches, NEEDS MANUAL SEARCH ({tag})")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "record": record(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 4 and sys.argv[1] == "find": find(sys.argv[2], sys.argv[3])
    else: print(__doc__)
