"""nxfuncs - function discovery + CFG for a decompressed NSO image (step 3 of the SSBU recomp).

Usage: py -3 -I nxfuncs.py <exefs_dir> <module>      e.g.  work/exefs main
Outputs (in <exefs_dir>/<module>.cfg/):
  functions.tsv   start  end  nblocks  flags  name
  blocks.bin      int64 pairs (start, end) for every basic block, sorted
  jumptables.tsv  br_addr  table_addr  base  count  elem  targets...
  stats.json      coverage + counts
  mnemonics.tsv   instruction histogram over discovered code
"""
import collections
import json
import os
import struct
import sys
import time

import numpy as np
from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs

R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE = 257, 1025, 1026, 1027

# instruction kinds
K_NONE, K_B, K_BL, K_BCOND, K_CB, K_TB, K_BR, K_BLR, K_RET, K_TRAP = range(10)
TERMINATORS = (K_B, K_BCOND, K_CB, K_TB, K_BR, K_RET, K_TRAP)

F_JT_UNRESOLVED = 1   # contains a BR we could not resolve
F_FALLTHROUGH = 2     # a block runs into the next function's start
F_PLT = 4             # import stub
F_TAILCALL = 8        # ends in at least one tail call


def sext(v, bits):
    v = v & ((1 << bits) - 1)
    return v - (1 << bits) if v >> (bits - 1) else v


# ------------------------------------------------------------------ image + dynamic info
class Module:
    def __init__(self, d, mod):
        self.img = open(os.path.join(d, mod + ".bin"), "rb").read()
        meta = json.load(open(os.path.join(d, "modules.json")))[mod]
        self.text = meta["segments"]["text"]
        self.t0, self.tsz = self.text["offset"], self.text["size"]
        self.t1 = self.t0 + self.tsz
        img = self.img
        mod0 = struct.unpack_from("<I", img, 4)[0]
        dyn = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
        tags = {}
        while True:
            tag, val = struct.unpack_from("<qQ", img, dyn)
            dyn += 16
            if tag == 0:
                break
            tags.setdefault(tag, val)
        self.tags = tags
        strtab, symtab = tags[5], tags[6]
        self.syms = []
        nsyms = (strtab - symtab) // 24
        for i in range(nsyms):
            no, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", img, symtab + i * 24)
            s = strtab + no
            name = img[s:img.index(b"\0", s)].decode("ascii", "replace")
            self.syms.append((name, info, shndx, value, size))
        self.relocs = []
        for tag_off, tag_sz in ((7, 8), (23, 2)):  # RELA/RELASZ, JMPREL/PLTRELSZ
            if tag_off in tags:
                o, n = tags[tag_off], tags[tag_sz]
                for k in range(0, n, 24):
                    r_off, r_info, r_add = struct.unpack_from("<QQq", img, o + k)
                    self.relocs.append((r_off, r_info & 0xFFFFFFFF, r_info >> 32, r_add))

    def u32(self, a):
        return struct.unpack_from("<I", self.img, a)[0]


# ------------------------------------------------------------------ vectorised decode
def classify(words, base):
    n = len(words)
    w = words.astype(np.int64)
    pc = base + np.arange(n, dtype=np.int64) * 4
    kind = np.zeros(n, dtype=np.int8)
    tgt = np.full(n, -1, dtype=np.int64)

    def s(x, bits):
        return np.where(x >> (bits - 1) & 1, x - (1 << bits), x)

    m = (w & 0xFC000000) == 0x14000000
    kind[m] = K_B; tgt[m] = pc[m] + s(w[m] & 0x3FFFFFF, 26) * 4
    m = (w & 0xFC000000) == 0x94000000
    kind[m] = K_BL; tgt[m] = pc[m] + s(w[m] & 0x3FFFFFF, 26) * 4
    m = (w & 0xFF000010) == 0x54000000
    kind[m] = K_BCOND; tgt[m] = pc[m] + s((w[m] >> 5) & 0x7FFFF, 19) * 4
    m = (w & 0x7E000000) == 0x34000000
    kind[m] = K_CB; tgt[m] = pc[m] + s((w[m] >> 5) & 0x7FFFF, 19) * 4
    m = (w & 0x7E000000) == 0x36000000
    kind[m] = K_TB; tgt[m] = pc[m] + s((w[m] >> 5) & 0x3FFF, 14) * 4
    kind[(w & 0xFFFFFC1F) == 0xD61F0000] = K_BR
    kind[(w & 0xFFFFFC1F) == 0xD63F0000] = K_BLR
    kind[(w & 0xFFFFFC1F) == 0xD65F0000] = K_RET
    kind[((w & 0xFFE0001F) == 0xD4200000) | (w == 0) | (w == 0xE7FFDEFE)] = K_TRAP  # BRK / UDF / trap filler
    # B.AL / B.NV are unconditional
    al = (kind == K_BCOND) & ((w & 0xE) == 0xE)
    kind[al] = K_B
    return kind, tgt, pc


def adrp_add_targets(words, base, lo, hi):
    """Function pointers built in code: ADRP Xd,page ; (≤3 insns) ADD Xd',Xd,#imm."""
    w = words.astype(np.int64)
    n = len(w)
    idx = np.nonzero((w & 0x9F000000) == 0x90000000)[0]
    imm = ((w[idx] >> 29) & 3) | (((w[idx] >> 5) & 0x7FFFF) << 2)
    imm = np.where(imm >> 20 & 1, imm - (1 << 21), imm)
    page = ((base + idx * 4) & ~0xFFF) + (imm << 12)
    rd = w[idx] & 31
    out = []
    for k in range(1, 4):
        j = idx + k
        ok = j < n
        jj, ii, pg, r = j[ok], idx[ok], page[ok], rd[ok]
        a = w[jj]
        m = ((a & 0xFFC00000) == 0x91000000) & (((a >> 5) & 31) == r)
        t = pg[m] + ((a[m] >> 10) & 0xFFF)
        out.append(t[(t >= lo) & (t < hi) & ((t & 3) == 0)])
    return np.unique(np.concatenate(out)) if out else np.array([], dtype=np.int64)


# ------------------------------------------------------------------ jump tables
JT_INDIRECT_TAIL = "indirect_tail"   # BR Xn of a loaded pointer (virtual/function-pointer tail call)
JT_UNRESOLVED = "jt_unresolved"      # looks like a jump table, could not compute it


def resolve_jump_table(M, br_pc, fstart, flimit=None):
    """Clang AArch64 jump tables.
    Returns (table, base, count, elem, targets), or JT_INDIRECT_TAIL / JT_UNRESOLVED."""
    rt = (M.u32(br_pc) >> 5) & 31
    lo = max(fstart, br_pc - 4 * 4096)  # table base may be hoisted far above the dispatch
    win = [(a, M.u32(a)) for a in range(br_pc - 4, lo - 4, -4)]

    def defines(x, r):
        """does instruction x write register r? (conservative: any op with Rd==r except stores/branches/cmp)"""
        if (x & 31) != r:
            return False
        if (x >> 25) & 7 == 7:
            return False  # SIMD / FP data processing: Rd is a V register
        if (x >> 25) & 5 == 4 and (x >> 26) & 1:
            return False  # SIMD / FP load or store (V bit set)
        if (x & 0x3A000000) == 0x28000000 and (x >> 22) & 1 == 0:
            return False  # STP / STNP
        if (x & 0x3B000000) in (0x38000000, 0x39000000) and (x >> 22) & 3 == 0:
            return False  # STR/STRB/STRH (opc == 00)
        if (x & 0x7F80001F) == 0x7100001F or (x & 0x7F20001F) == 0x6B00001F:
            return False  # cmp
        return True

    def last_def(r, before):
        for a, x in win:
            if a < before and defines(x, r):
                return a, x
        return None, None

    loads = {0x38600800: (1, False), 0x78600800: (2, False), 0xB8600800: (4, False),
             0x38A00800: (1, True), 0x78A00800: (2, True), 0xB8A00800: (4, True),
             0x38E00800: (1, True), 0x78E00800: (2, True)}

    # ADD Xt, Xn, Xm {,LSL #s | ,SXTW/UXTW #s}  — one operand is the loaded entry, the other the base
    a_add, w = last_def(rt, br_pc)
    if a_add is None or not ((w & 0xFF200000) == 0x8B000000 or (w & 0xFFE00000) == 0x8B200000):
        return JT_INDIRECT_TAIL
    rn, rm = (w >> 5) & 31, (w >> 16) & 31
    shift = (w >> 10) & 0x3F if (w & 0xFF200000) == 0x8B000000 else (w >> 10) & 7
    a_ld = wl = None
    for r_ent, r_base in ((rm, rn), (rn, rm)):
        a_ld, wl = last_def(r_ent, a_add)
        if a_ld is not None and (wl & 0xFFE00C00) in loads:
            break
        a_ld = None
    if a_ld is None:
        return JT_INDIRECT_TAIL
    if r_ent == rn and shift:  # shift applies to Rm only
        return JT_UNRESOLVED
    elem, signed = loads[wl & 0xFFE00C00]
    rtab, ridx = (wl >> 5) & 31, (wl >> 16) & 31

    def reg_value(r, before, depth=0):
        """ADR / ADRP+ADD / MOV-alias defining register r before `before`."""
        if depth > 4:
            return None
        a, x = last_def(r, before)
        if a is None:
            return None
        if (x & 0x9F000000) == 0x10000000:  # ADR
            return a + sext(((x >> 29) & 3) | (((x >> 5) & 0x7FFFF) << 2), 21)
        if (x & 0xFFE0FFE0) == 0xAA0003E0:  # MOV Xd, Xm
            return reg_value((x >> 16) & 31, a, depth + 1)
        if (x & 0xFFC00000) == 0x91000000:  # ADD Xd, Xn, #imm
            sh = 12 if (x >> 22) & 1 else 0
            v = reg_value((x >> 5) & 31, a, depth + 1)
            return None if v is None else v + (((x >> 10) & 0xFFF) << sh)
        if (x & 0x9F000000) == 0x90000000:  # ADRP
            imm = sext(((x >> 29) & 3) | (((x >> 5) & 0x7FFFF) << 2), 21)
            return (a & ~0xFFF) + (imm << 12)
        return None

    def unique_value(r):
        """fallback: the only ADR / ADRP+ADD value ever given to r in this function (hoisted table base)"""
        vals = set()
        for a in range(fstart, br_pc, 4):
            x = M.u32(a)
            if (x & 31) != r:
                continue
            if (x & 0x9F000000) == 0x10000000:
                vals.add(a + sext(((x >> 29) & 3) | (((x >> 5) & 0x7FFFF) << 2), 21))
            elif (x & 0xFFC00000) == 0x91000000:
                pa, px = a - 4, M.u32(a - 4)
                if (px & 0x9F000000) == 0x90000000 and (px & 31) == ((x >> 5) & 31):
                    imm = sext(((px >> 29) & 3) | (((px >> 5) & 0x7FFFF) << 2), 21)
                    sh = 12 if (x >> 22) & 1 else 0
                    vals.add((pa & ~0xFFF) + (imm << 12) + (((x >> 10) & 0xFFF) << sh))
        return vals.pop() if len(vals) == 1 else None

    table = reg_value(rtab, a_ld)
    if table is None:
        table = unique_value(rtab)
    base = reg_value(r_base, a_add)
    if base is None:
        base = table if r_base == rtab else unique_value(r_base)
    if table is None or base is None:
        return JT_UNRESOLVED
    win_add = [(a, x) for a, x in win if a < a_add and a > br_pc - 4 * 64]
    # the index may be a copy (MOV Wd, Wm) of the register that was range-checked
    idx_regs = {ridx}
    a_i, x_i = last_def(ridx, a_ld)
    while a_i is not None and (x_i & 0x7FE0FFE0) == 0x2A0003E0:
        src = (x_i >> 16) & 31
        idx_regs.add(src)
        a_i, x_i = last_def(src, a_i)
    # bound: CMP Widx,#imm  then  B.HI / B.HS (or B.LS/B.LO to the table block)
    count = None
    blk = a_ld                                        # first instruction of the dispatch block
    while blk - 4 >= fstart:
        c = M.u32(blk - 4)
        if ((c & 0x7C000000) == 0x14000000 or (c & 0xFF000010) == 0x54000000 or (c & 0x7E000000) in (0x34000000, 0x36000000)
                or (c & 0xFE1F0000) == 0xD61F0000):  # B/BL, B.cond, CBZ/CBNZ/TBZ/TBNZ, BR/BLR/RET
            break
        blk -= 4
    for i, (a, x) in enumerate(win_add):
        if (x & 0x7F800000) == 0x71000000 and ((x >> 5) & 31) in idx_regs:  # CMP or SUBS Wd, Widx, #imm
            imm = (x >> 10) & 0xFFF
            if (x >> 22) & 1:
                imm <<= 12
            for a2 in range(a + 4, br_pc, 4):
                c = M.u32(a2)
                if (c & 0xFF000010) == 0x54000000:
                    cond = c & 0xF
                    # only a check that guards this dispatch counts: B.LS/B.LO must land in the dispatch block
                    # (just before the table load), B.HI/B.HS must fall through to it with no B in between.
                    # (13.0.5 sdk std::__sort: an unrelated "cmp w8,#4" of a loop sat in the window -> 5 of 6 cases)
                    tgt = a2 + sext(((c >> 5) & 0x7FFFF) << 2, 21)
                    if cond in (9, 3) and not (blk <= tgt <= a_ld):
                        break
                    if cond in (8, 2) and any((M.u32(a3) & 0xFC000000) == 0x14000000 for a3 in range(a2 + 4, br_pc, 4)):
                        break
                    count = imm + 1 if cond in (8, 9) else imm if cond in (2, 3) else None
                    break
            if count is not None:
                break
    fmt = {1: "b", 2: "h", 4: "i"}[elem] if signed else {1: "B", 2: "H", 4: "I"}[elem]
    if count is None:
        # bound check lives in another block: read entries while they land inside this function.
        # Over-reading is harmless for the recompiler (an extra case label that is never taken).
        hi = flimit if flimit else fstart + 0x40000
        count = 0
        while count < 1024 and table + (count + 1) * elem <= len(M.img):
            e = struct.unpack_from("<" + fmt, M.img, table + count * elem)[0]
            t = base + (e << shift)
            if not (fstart <= t < hi) or t & 3:
                break
            count += 1
        if count < 2:
            return JT_UNRESOLVED
    if not (0 < count <= 4096):
        return JT_UNRESOLVED
    if not (0 <= table < len(M.img) - count * elem):
        return JT_UNRESOLVED
    targets = []
    for k in range(count):
        e = struct.unpack_from("<" + fmt, M.img, table + k * elem)[0]
        t = base + (e << shift)
        if not (M.t0 <= t < M.t1) or t & 3:
            return JT_UNRESOLVED
        targets.append(t)
    return table, base, count, elem, targets


# ------------------------------------------------------------------ main pass
def main():
    d, modname = sys.argv[1:3]
    T = time.time()
    M = Module(d, modname)
    out_dir = os.path.join(d, modname + ".cfg")
    os.makedirs(out_dir, exist_ok=True)
    words = np.frombuffer(M.img, dtype="<u4", count=M.tsz // 4, offset=M.t0)
    kind, tgt, pcs = classify(words, M.t0)
    n = len(kind)

    def idx(a):
        return (a - M.t0) >> 2

    # next control-flow terminator at or after each index
    is_term = np.isin(kind, TERMINATORS)
    nxt = np.full(n + 1, n, dtype=np.int64)
    pos = np.nonzero(is_term)[0]
    nxt[:n] = pos[np.searchsorted(pos, np.arange(n), side="left").clip(max=len(pos) - 1)]
    nxt[:n][np.arange(n) > pos[-1]] = n

    # ---- names: exported symbols + PLT/import stubs
    names = {}
    for name, info, shndx, value, size in M.syms:
        if shndx and name and M.t0 <= value < M.t1:
            names.setdefault(value, name)
    sym_by_got = {}
    for r_off, typ, sym, add in M.relocs:
        if typ in (R_AARCH64_JUMP_SLOT, R_AARCH64_GLOB_DAT) and sym < len(M.syms):
            sym_by_got[r_off] = M.syms[sym][0]
    plt = {}
    for i in np.nonzero((words & 0xFFFFFFFF) == 0xD61F0220)[0]:  # BR X17
        if i < 3:
            continue
        a = M.t0 + i * 4
        w0, w1, w2 = M.u32(a - 12), M.u32(a - 8), M.u32(a - 4)
        if (w0 & 0x9F00001F) == 0x90000010 and (w1 & 0xFFC003FF) == 0xF9400211:
            imm = sext(((w0 >> 29) & 3) | (((w0 >> 5) & 0x7FFFF) << 2), 21)
            got = ((a - 12) & ~0xFFF) + (imm << 12) + ((w1 >> 10) & 0xFFF) * 8
            plt[a - 12] = sym_by_got.get(got, f"plt_{got:x}")
    for a, nm in plt.items():
        names[a] = nm

    # ---- seeds
    seeds = set([M.t0])
    seeds.update(int(t) for t in np.unique(tgt[kind == K_BL]) if M.t0 <= t < M.t1)
    src = collections.Counter()
    src["bl_targets"] = len(seeds)
    rel_ptrs = set()
    for r_off, typ, sym, add in M.relocs:
        if typ == R_AARCH64_RELATIVE and M.t0 <= add < M.t1 and add % 4 == 0:
            rel_ptrs.add(add)
        elif typ == R_AARCH64_ABS64 and sym < len(M.syms):
            _, info, shndx, value, _ = M.syms[sym]
            if shndx and M.t0 <= value + add < M.t1:
                rel_ptrs.add(value + add)
    # JUMP_SLOT GOT entries initially point into the PLT (lazy binding -> PLT0 -> resolver)
    for r_off, typ, sym, add in M.relocs:
        if typ == R_AARCH64_JUMP_SLOT and 0 <= r_off < len(M.img) - 8:
            v = struct.unpack_from("<Q", M.img, r_off)[0]
            if M.t0 <= v < M.t1 and v % 4 == 0:
                rel_ptrs.add(v)
    # PLT0: "stp x16, x30, [sp, #-16]!" followed by "adrp x16, ..."
    for i in np.nonzero(words == 0xA9BF7BF0)[0]:
        if i + 1 < n and (int(words[i + 1]) & 0x9F00001F) == 0x90000010:
            rel_ptrs.add(M.t0 + int(i) * 4)
    for tag in (12, 13):  # DT_INIT / DT_FINI: called by rtld after linking
        if tag in M.tags and M.t0 <= M.tags[tag] < M.t1:
            rel_ptrs.add(M.tags[tag])
    src["reloc_ptrs"] = len(rel_ptrs - seeds)
    seeds |= rel_ptrs
    exp = set(names) - seeds
    src["exports_plt"] = len(exp)
    seeds |= set(names)
    code_ptrs = set(int(x) for x in adrp_add_targets(words, M.t0, M.t0, M.t1))
    # ADRP+ADD into .text is also used for jump-table bases; only keep ones that look like code starts
    code_ptrs = {p for p in code_ptrs if kind[idx(p)] != K_TRAP}
    src["adrp_add_ptrs"] = len(code_ptrs - seeds)
    seeds |= code_ptrs
    # drop seeds that land on padding
    seeds = {s for s in seeds if words[idx(s)] != 0}

    # ---- noreturn callees: a BL directly followed (after NOP padding) by a function start / trap
    NOP = 0xD503201F
    noreturn = set()
    bl_idx = np.nonzero(kind == K_BL)[0]
    for i in bl_idx:
        j = i + 1
        while j < n and words[j] == NOP:
            j += 1
        if j >= n or kind[j] == K_TRAP:  # only BL followed by padding/trap; "followed by a function start" misfires (e.g. mutex unlock)
            noreturn.add(int(tgt[i]))
    # confirm on the callee itself: a function whose body (up to the next known function) contains a RET
    # does return (e.g. nn::os::UnlockMutex once looked noreturn because a literal word followed the call)
    sorted_all = np.array(sorted(seeds), dtype=np.int64)
    # A candidate may return if its body has a RET or an indirect BR, or a direct B leaving its body to a
    # function that is not itself a (still) noreturn candidate (tail call, e.g. UnlockMutex -> impl).
    # Fixed point: drop candidates until stable.
    body = {}
    for t in noreturn:
        if M.t0 <= t < M.t1:
            k = np.searchsorted(sorted_all, t, side="right")
            body[t] = (idx(t), idx(int(sorted_all[k]) if k < len(sorted_all) else M.t1))
    confirmed = set(body)
    changed = True
    while changed:
        changed = False
        for t in list(confirmed):
            i0, i1 = body[t]
            kk = kind[i0:i1]
            ret = np.any((kk == K_RET) | (kk == K_BR))
            if not ret:
                bmask = kk == K_B
                outs = tgt[i0:i1][bmask]
                outs = outs[(outs < M.t0 + i0 * 4) | (outs >= M.t0 + i1 * 4)]
                ret = any(int(o) not in confirmed for o in outs)
            if ret:
                confirmed.discard(t)
                changed = True
    noreturn = confirmed
    K_BLNR = K_TRAP  # treat "BL noreturn" as a block terminator with no successor
    nr_mask = (kind == K_BL) & np.isin(tgt, np.array(sorted(noreturn), dtype=np.int64))
    kind = kind.copy()
    kind[nr_mask] = K_BLNR
    is_term = np.isin(kind, TERMINATORS)
    pos = np.nonzero(is_term)[0]
    nxt = np.full(n + 1, n, dtype=np.int64)
    nxt[:n] = pos[np.searchsorted(pos, np.arange(n), side="left").clip(max=len(pos) - 1)]
    nxt[:n][np.arange(n) > pos[-1]] = n
    src["noreturn_callees"] = len(noreturn)
    with open(os.path.join(out_dir, "noreturn.txt"), "w") as w:
        w.write("\n".join(f"{a:x}\t{names.get(a, '')}" for a in sorted(noreturn)))

    # ---- recursive descent (iterate: out-of-range branches become new seeds = tail calls)
    jt_cache = {}

    def descend(f, sorted_seeds):
        k = np.searchsorted(sorted_seeds, f, side="right")
        limit = int(sorted_seeds[k]) if k < len(sorted_seeds) else M.t1
        blocks = {}
        work = [f]
        flags = 0
        new_seeds = []
        while work:
            b = work.pop()
            if b in blocks:
                continue
            i = idx(b)
            j = int(nxt[i])
            lim_i = idx(limit) if b < limit else n
            if j >= lim_i:  # ran into next function
                blocks[b] = limit
                flags |= F_FALLTHROUGH
                continue
            end = M.t0 + (j + 1) * 4
            blocks[b] = end
            kd, t = kind[j], int(tgt[j])

            def edge(t):
                nonlocal flags
                if t < f or t >= limit:
                    flags |= F_TAILCALL
                    if t not in seed_set:
                        new_seeds.append(t)
                else:
                    work.append(t)

            if kd == K_B:
                edge(t)
            elif kd in (K_BCOND, K_CB, K_TB):
                edge(t)
                work.append(end)
            elif kd == K_BR:
                bra = end - 4
                if bra - 12 in plt:
                    flags |= F_PLT
                else:
                    if bra not in jt_cache:
                        jt_cache[bra] = resolve_jump_table(M, bra, f, limit)
                    jt = jt_cache[bra]
                    if jt == JT_UNRESOLVED:
                        flags |= F_JT_UNRESOLVED
                    elif jt == JT_INDIRECT_TAIL:
                        flags |= F_TAILCALL
                    else:
                        for t2 in jt[4]:
                            edge(t2)
        # split overlapping blocks (a branch into the middle of an existing block)
        starts = sorted(blocks)
        final = []
        for k2, s in enumerate(starts):
            e = blocks[s]
            if k2 + 1 < len(starts) and starts[k2 + 1] < e:
                e = starts[k2 + 1]
            final.append((s, e))
        return final, flags, new_seeds

    seed_set = set(seeds)
    # Fixed point: every out-of-range branch target becomes a function (tail call), and every uncovered
    # run of code right after covered code becomes a function (reached only through a runtime pointer,
    # e.g. rtld's lazy-binding entry). One descent per iteration feeds both.
    FILLER = {0, 0xD503201F, 0xE7FFDEFE}
    mod0 = struct.unpack_from("<I", M.img, 4)[0]   # module header (MOD0) and its pointer word are data, not code

    def is_header(a):
        return a - M.t0 == 4 or mod0 <= a - M.t0 < mod0 + 0x1C
    for rnd in range(48):
        sorted_seeds = np.array(sorted(seed_set), dtype=np.int64)
        tails = set()
        cov = np.zeros(n, dtype=bool)
        inside = np.zeros(n, dtype=bool)   # within some function's [start, end) extent
        for f in sorted_seeds:
            blocks, _, ns = descend(int(f), sorted_seeds)
            tails.update(t for t in ns if M.t0 <= t < M.t1)
            for s0, e0 in blocks:
                cov[idx(s0):idx(e0)] = True
            if blocks:
                inside[idx(int(f)):idx(max(e0 for _, e0 in blocks))] = True
        tails -= seed_set
        gaps = set()
        unc = np.nonzero(~cov)[0]
        prev = -2
        for j in unc:
            j = int(j)
            if j != prev + 1:
                k = j
                while k < n and not cov[k] and (int(words[k]) in FILLER or is_header(M.t0 + k * 4)):
                    k += 1
                # only between functions: uncovered code inside a function's extent is dead code there
                # (after a noreturn call / unresolved switch), and seeding it would split that function
                if k < n and not cov[k] and not inside[k] and kind[k] != K_TRAP and not is_header(M.t0 + k * 4):
                    gaps.add(M.t0 + k * 4)
            prev = j
        gaps -= seed_set
        gaps -= tails
        if not tails:  # only add gap functions once the tail-call closure is stable
            new = gaps
        else:
            new = tails
        print(f"  round {rnd}: {len(sorted_seeds):,d} functions, +{len(tails):,d} tail-call targets, "
              f"{len(gaps):,d} gap candidates, coverage {100 * cov.sum() / max(1, np.count_nonzero(words)):.3f}%")
        src[f"round{rnd}_tail"] = len(tails)
        src[f"round{rnd}_gap"] = len(gaps) if not tails else 0
        if not new:
            break
        seed_set |= new

    sorted_seeds = np.array(sorted(seed_set), dtype=np.int64)
    funcs, all_blocks = [], []
    covered = np.zeros(n, dtype=bool)
    flag_count = collections.Counter()
    for f in sorted_seeds:
        f = int(f)
        blocks, flags, _ = descend(f, sorted_seeds)
        end = max(e for _, e in blocks)
        funcs.append((f, end, len(blocks), flags))
        for s, e in blocks:
            covered[idx(s):idx(e)] = True
            all_blocks.append((s, e))
        for bit, nm in ((1, "jt_unresolved"), (2, "fallthrough"), (4, "plt"), (8, "tailcall")):
            if flags & bit:
                flag_count[nm] += 1

    # ---- outputs
    with open(os.path.join(out_dir, "functions.tsv"), "w") as w:
        for f, e, nb, fl in funcs:
            w.write(f"{f:x}\t{e:x}\t{nb}\t{fl}\t{names.get(f, '')}\n")
    ab = np.array(sorted(set(all_blocks)), dtype=np.int64)
    ab.tofile(os.path.join(out_dir, "blocks.bin"))
    jts = {a: j for a, j in jt_cache.items() if isinstance(j, tuple)}
    with open(os.path.join(out_dir, "jumptables.tsv"), "w") as w:
        for a, (tab, base, cnt, el, ts) in sorted(jts.items()):
            w.write(f"{a:x}\t{tab:x}\t{base:x}\t{cnt}\t{el}\t" + ",".join(f"{t:x}" for t in ts) + "\n")
    unresolved = sorted(a for a, j in jt_cache.items() if j == JT_UNRESOLVED)
    indirect_tail = sum(1 for j in jt_cache.values() if j == JT_INDIRECT_TAIL)
    with open(os.path.join(out_dir, "br_unresolved.txt"), "w") as w:
        w.write("\n".join(f"{a:x}" for a in unresolved))

    # instruction histogram over covered code (capstone, lite mode)
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    hist = collections.Counter()
    undecodable = 0
    bad_samples = collections.Counter()
    cov_idx = np.nonzero(covered)[0]
    # contiguous runs
    if len(cov_idx):
        breaks = np.nonzero(np.diff(cov_idx) != 1)[0]
        run_s = np.concatenate(([cov_idx[0]], cov_idx[breaks + 1]))
        run_e = np.concatenate((cov_idx[breaks], [cov_idx[-1]])) + 1
        for s, e in zip(run_s, run_e):
            a = M.t0 + int(s) * 4
            buf = M.img[a:M.t0 + int(e) * 4]
            done = 0
            while done < len(buf):
                for _, size, mnem, _ in cs.disasm_lite(buf[done:], a + done):
                    hist[mnem] += 1
                    done += size
                if done < len(buf):  # capstone stops at an undecodable word: record it, skip it
                    wbad = struct.unpack_from("<I", buf, done)[0]
                    bad_samples[wbad & 0xFFC00000] += 1
                    undecodable += 1
                    done += 4
    with open(os.path.join(out_dir, "mnemonics.tsv"), "w") as w:
        for mn, c in hist.most_common():
            w.write(f"{mn}\t{c}\n")

    nonpad = int(np.count_nonzero(words))
    stats = {
        "module": modname,
        "functions": len(funcs),
        "seed_sources": dict(src),
        "basic_blocks": len(ab),
        "named_functions": sum(1 for f in funcs if f[0] in names),
        "plt_stubs": len(plt),
        "br_total": int(np.count_nonzero(kind == K_BR)),
        "jump_tables_resolved": len(jts),
        "br_indirect_tailcalls": indirect_tail,
        "br_jump_table_unresolved": len(unresolved),
        "function_flags": dict(flag_count),
        "text_words": n,
        "text_nonzero_words": nonpad,
        "covered_words": int(covered.sum()),
        "coverage_of_nonzero_text_pct": round(100 * covered.sum() / nonpad, 3),
        "distinct_mnemonics": len(hist),
        "undecodable_words_in_covered_code": undecodable,
        "undecodable_top_patterns": {f"{k:08x}": v for k, v in bad_samples.most_common(8)},
        "seconds": round(time.time() - T, 1),
    }
    json.dump(stats, open(os.path.join(out_dir, "stats.json"), "w"), indent=2)
    for k, v in stats.items():
        print(f"{k}: {v}")


if __name__ == "__main__":
    main()
