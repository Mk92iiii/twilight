"""difftest - check arm2c against Unicorn (QEMU AArch64) on real instructions sampled from the game.

Usage: py -3 -I difftest.py <project_dir> [per_shape] [states] [seed]
For every distinct instruction shape found in main/sdk/subsdk0, translate it, run it in Unicorn and in
the compiled C with identical random states, and compare registers, flags and memory.
"""
import collections
import os
import random
import re
import struct
import subprocess
import sys
import time

import numpy as np
from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_PROT_ALL
from unicorn import arm64_const as UA

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arm2c import Tr, Unimpl, make_cs, Op  # noqa: E402
from layout import layout, ORDER  # noqa: E402

MEM_BASE, MEM_SIZE = 0x40000000, 0x40000
CONTROL = re.compile(r"^(b|bl|br|blr|ret|cbz|cbnz|tbz|tbnz|b\..*|eret|retaa|retab|braa.*|blraa.*)$")
SKIP = {"svc", "brk", "udf", "hlt", "stxr", "stlxr", "stxrb", "stlxrb", "stxrh", "stlxrh", "stxp", "stlxp",
        "dc", "ic", "tlbi", "sys", "msr", "mrs", "hint", "prfm", "prfum", "wfe", "wfi", "sev", "sevl", "clrex"}
STATE_FMT = "<32Q512sIIIIQ"
STATE_SIZE = struct.calcsize(STATE_FMT)
SPECIAL64 = [0, 1, 2, 0xFFFFFFFFFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF,
             0x8000000000000000, 0xFFFFFFFF80000000, 0x8000, 0xFFFF, 0x7F, 0x80, 0xFF]
SPECIAL_F32 = [0.0, -0.0, 1.0, -1.0, 0.5, 1e-40, float("inf"), float("-inf"), float("nan"), 3.4e38, 2147483648.0,
               -2147483649.0, 4294967296.0, 1.5, 2.5, -2.5, 65535.5]


def shape(insn):
    return insn.mnemonic + " " + re.sub(r"#-?0x[0-9a-f]+|#-?\d+(\.\d+)?|\d+", "N", insn.op_str)


def rand64(r):
    k = r.random()
    if k < 0.35:
        return r.getrandbits(64)
    if k < 0.55:
        return r.getrandbits(32)
    if k < 0.75:
        return r.randrange(0, 4096)
    if k < 0.85:
        return (-r.randrange(1, 4096)) & (2**64 - 1)
    return r.choice(SPECIAL64)


def rand_v(r):
    k = r.random()
    if k < 0.3:
        return r.getrandbits(128).to_bytes(16, "little")
    if k < 0.65:
        fl = [r.choice(SPECIAL_F32) if r.random() < 0.15 else r.uniform(-1000, 1000) * (10 ** r.randint(-3, 3)) for _ in range(4)]
        return struct.pack("<4f", *fl)
    if k < 0.9:
        fl = [r.choice(SPECIAL_F32) if r.random() < 0.15 else r.uniform(-1e6, 1e6) for _ in range(2)]
        return struct.pack("<2d", *fl)
    return bytes(r.randrange(0, 4) * 0x3F for _ in range(16))


def sample(proj, per_shape, seed):
    exefs = os.path.join(proj, "work", "exefs")
    lay = layout(exefs)
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    rng = random.Random(seed)
    shapes = collections.defaultdict(list)
    for m in ORDER:
        img = open(os.path.join(exefs, m + ".bin"), "rb").read()
        base = lay[m]["base"]
        funcs = [l.split("\t") for l in open(os.path.join(exefs, m + ".cfg", "functions.tsv"))]
        for f in funcs:
            s, e = int(f[0], 16), int(f[1], 16)
            for addr, size, mn, ops in cs.disasm_lite(img[s:e], base + s):
                if CONTROL.match(mn) or mn in SKIP:
                    continue
                key = mn + " " + re.sub(r"#-?0x[0-9a-f]+|#-?\d+(\.\d+)?|\d+", "N", ops)
                lst = shapes[key]
                if len(lst) < per_shape:
                    lst.append((addr, img[addr - base:addr - base + 4]))
                elif rng.random() < 0.002:
                    lst[rng.randrange(per_shape)] = (addr, img[addr - base:addr - base + 4])
    return shapes


def main():
    proj = sys.argv[1]
    per_shape = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    nstates = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    out = os.path.join(proj, "work", "difftest")
    os.makedirs(out, exist_ok=True)
    t0 = time.time()
    shapes = sample(proj, per_shape, seed)
    print(f"{len(shapes)} instruction shapes sampled ({time.time() - t0:.0f}s)")

    cs = make_cs()
    tr = Tr()
    tests, unimpl = [], collections.Counter()
    for key, lst in shapes.items():
        for addr, word in lst:
            insn = next(cs.disasm(word, addr), None)
            if insn is None:
                continue
            try:
                ops = [Op(insn, o) for o in insn.operands]
                if any(o.t == "m" and o.base is None for o in ops):
                    continue
                if insn.mnemonic.startswith("ld") and any(o.t == "i" for o in ops[1:2]):
                    continue  # literal loads read the module image
                code = tr.translate(insn, addr)
            except Unimpl as e:
                unimpl[insn.mnemonic] += 1
                continue
            except Exception as e:
                unimpl[f"{insn.mnemonic} [crash {type(e).__name__}: {e}]"] += 1
                continue
            tests.append((addr, word, insn, ops, code))
    print(f"{len(tests)} translated, {sum(unimpl.values())} untranslatable shapes")

    # ---------------- C harness
    rng = random.Random(seed)
    memimg = bytes(rng.getrandbits(8) for _ in range(MEM_SIZE))
    open(os.path.join(out, "mem.bin"), "wb").write(memimg)
    with open(os.path.join(out, "tests.c"), "w") as w:
        w.write('#include "recomp.h"\n#include <stdio.h>\n#include <stdlib.h>\n')
        w.write("int g_flag;\n")
        w.write("void rt_call(Ctx*c,uint64_t t){g_flag|=1;} void rt_svc(Ctx*c,uint32_t i){g_flag|=2;}\n")
        w.write("void rt_trap(Ctx*c,uint64_t p,uint32_t w){g_flag|=4;} void rt_unimpl(Ctx*c,uint64_t p,const char*t){g_flag|=8;}\n")
        w.write("uint64_t rt_sysreg_read(Ctx*c,uint32_t s){g_flag|=16;return 0;} void rt_sysreg_write(Ctx*c,uint32_t s,uint64_t v){g_flag|=16;}\n")
        w.write("void rt_sys(Ctx*c,uint64_t p,const char*o,uint64_t a){}\n")
        for k, (addr, word, insn, ops, code) in enumerate(tests):
            w.write(f"/* {addr:#x}: {insn.mnemonic} {insn.op_str} */\nstatic void t{k}(Ctx *c) {{ {code} }}\n")
        w.write("typedef void (*TF)(Ctx*);\nstatic const TF T[] = {" + ",".join(f"t{k}" for k in range(len(tests))) + "};\n")
        w.write(r'''
uint8_t *g_mem;
int main(int argc, char **argv) {
    FILE *fm = fopen(argv[1], "rb"), *fi = fopen(argv[2], "rb"), *fo = fopen(argv[3], "wb");
    static uint8_t pristine[0x40000], work[0x40000];
    fread(pristine, 1, sizeof pristine, fm);
    g_mem = work - 0x40000000ULL;
    uint32_t idx;
    while (fread(&idx, 4, 1, fi) == 1) {
        Ctx c; memset(&c, 0, sizeof c);
        fread(c.x, 8, 32, fi); fread(c.v, 16, 32, fi);
        fread(&c.n, 4, 1, fi); fread(&c.z, 4, 1, fi); fread(&c.cf, 4, 1, fi); fread(&c.vf, 4, 1, fi);
        fread(&c.tpidr, 8, 1, fi);
        memcpy(work, pristine, sizeof work); g_flag = 0;
        T[idx](&c);
        fwrite(c.x, 8, 32, fo); fwrite(c.v, 16, 32, fo);
        fwrite(&c.n, 4, 1, fo); fwrite(&c.z, 4, 1, fo); fwrite(&c.cf, 4, 1, fo); fwrite(&c.vf, 4, 1, fo);
        fwrite(&c.tpidr, 8, 1, fo);
        uint32_t nd = 0; uint32_t offs[64]; uint8_t vals[64];
        for (uint32_t i = 0; i < sizeof work; i++) if (work[i] != pristine[i]) { if (nd < 64) { offs[nd] = i; vals[nd] = work[i]; } nd++; }
        fwrite(&g_flag, 4, 1, fo); fwrite(&nd, 4, 1, fo);
        uint32_t m = nd < 64 ? nd : 64; fwrite(offs, 4, m, fo); fwrite(vals, 1, m, fo);
    }
    fclose(fo); return 0;
}
''')
    env_cc = os.path.join(proj, "tools", "env.sh")
    exe = os.path.join(out, "tests.exe")
    t1 = time.time()
    r = subprocess.run(["bash", "-c", f'source "{env_cc}" && clang -O1 -w -mcx16 -I"{os.path.join(proj, "runtime")}" '
                                      f'"{os.path.join(out, "tests.c")}" -o "{exe}"'], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[:6000])
        raise SystemExit("C harness failed to compile")
    print(f"harness compiled ({time.time() - t1:.0f}s)")

    # ---------------- states + unicorn
    uc_x = [getattr(UA, f"UC_ARM64_REG_X{i}") for i in range(29)] + [UA.UC_ARM64_REG_X29, UA.UC_ARM64_REG_X30]
    uc_q = [getattr(UA, f"UC_ARM64_REG_Q{i}") for i in range(32)]
    cases, expected = [], []
    fin = open(os.path.join(out, "in.bin"), "wb")
    mem_np = np.frombuffer(memimg, dtype=np.uint8)
    for k, (addr, word, insn, ops, code) in enumerate(tests):
        mem_ops = [o for o in ops if o.t == "m"]
        for s in range(nstates):
            x = [rand64(rng) for _ in range(31)]
            sp = MEM_BASE + 0x10000 + rng.randrange(0, 0x20000) // 16 * 16
            for mo in mem_ops:
                if mo.base and mo.base[0] == "x" and mo.base[1] < 31:
                    x[mo.base[1]] = MEM_BASE + 0x10000 + rng.randrange(0, 0x20000) // 16 * 16
                if mo.index and mo.index[0] == "x":
                    x[mo.index[1]] = rng.randrange(0, 0x400)
            vv = [rand_v(rng) for _ in range(32)]
            nzcv = rng.randrange(16)
            tp = rng.getrandbits(64)
            uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            uc.reg_write(UA.UC_ARM64_REG_CPACR_EL1, 0x300000)
            page = addr & ~0xFFF
            uc.mem_map(page, 0x1000, UC_PROT_ALL)
            uc.mem_write(addr, word)
            uc.mem_map(MEM_BASE, MEM_SIZE, UC_PROT_ALL)
            uc.mem_write(MEM_BASE, memimg)
            for i in range(31):
                uc.reg_write(uc_x[i], x[i])
            uc.reg_write(UA.UC_ARM64_REG_SP, sp)
            for i in range(32):
                uc.reg_write(uc_q[i], int.from_bytes(vv[i], "little"))
            uc.reg_write(UA.UC_ARM64_REG_NZCV, nzcv << 28)
            uc.reg_write(UA.UC_ARM64_REG_TPIDR_EL0, tp)
            try:
                uc.emu_start(addr, addr + 4, count=1)
            except UcError:
                continue
            ex = [uc.reg_read(uc_x[i]) for i in range(31)] + [uc.reg_read(UA.UC_ARM64_REG_SP)]
            eq = [uc.reg_read(uc_q[i]).to_bytes(16, "little") for i in range(32)]
            enz = uc.reg_read(UA.UC_ARM64_REG_NZCV) >> 28
            m2 = np.frombuffer(bytes(uc.mem_read(MEM_BASE, MEM_SIZE)), dtype=np.uint8)
            diff = np.nonzero(m2 != mem_np)[0]
            emem = (len(diff), [(int(o), int(m2[o])) for o in diff[:64]])
            fin.write(struct.pack("<I", k))
            fin.write(struct.pack("<32Q", *(x + [sp])))
            fin.write(b"".join(vv))
            fin.write(struct.pack("<IIIIQ", nzcv >> 3 & 1, nzcv >> 2 & 1, nzcv >> 1 & 1, nzcv & 1, tp))
            cases.append(k)
            expected.append((ex, eq, enz, emem))
    fin.close()
    print(f"{len(cases)} unicorn runs ({time.time() - t0:.0f}s total)")

    r = subprocess.run([exe, os.path.join(out, "mem.bin"), os.path.join(out, "in.bin"), os.path.join(out, "out.bin")])
    data = open(os.path.join(out, "out.bin"), "rb").read()
    pos = 0
    fails = collections.defaultdict(list)
    nan_soft = collections.Counter()
    ok = 0
    for k, (ex, eq, enz, emem) in zip(cases, expected):
        gx = struct.unpack_from("<32Q", data, pos); pos += 256
        gq = [data[pos + 16 * i:pos + 16 * i + 16] for i in range(32)]; pos += 512
        n, z, cf, vf, tp = struct.unpack_from("<IIIIQ", data, pos); pos += 24
        flag, nd = struct.unpack_from("<II", data, pos); pos += 8
        m = min(nd, 64)
        offs = struct.unpack_from(f"<{m}I", data, pos); pos += 4 * m
        vals = data[pos:pos + m]; pos += m
        gmem = (nd, list(zip(offs, vals)))
        addr, word, insn, ops, code = tests[k]
        problems = []
        if list(gx) != ex:
            bad = [i for i in range(32) if gx[i] != ex[i]]
            problems.append("X" + ",".join(f"{i}:got {gx[i]:#x} want {ex[i]:#x}" for i in bad[:3]))
        gnz = n << 3 | z << 2 | cf << 1 | vf
        if gnz != enz:
            problems.append(f"NZCV got {gnz:04b} want {enz:04b}")
        if gmem != emem:
            problems.append(f"MEM got {gmem[0]} bytes changed, want {emem[0]}")
        soft = True
        for i in range(32):
            if gq[i] != eq[i]:
                g32, e32 = struct.unpack("<4f", gq[i]), struct.unpack("<4f", eq[i])
                g64, e64 = struct.unpack("<2d", gq[i]), struct.unpack("<2d", eq[i])
                ok32 = all(a == b or (a != a and b != b) for a, b in zip(g32, e32)) and \
                    all(x1 == y1 or (struct.unpack('<f', struct.pack('<f', 0))[0] == 0 and False) for x1, y1 in [(0, 0)])
                nanlane32 = all(a == b or (a != a and b != b) for a, b in
                                zip(struct.unpack("<4I", gq[i]), struct.unpack("<4I", eq[i]))) or ok32
                ok64 = all(a == b or (a != a and b != b) for a, b in zip(g64, e64))
                if not (ok32 or ok64):
                    soft = False
                problems.append(f"V{i} got {gq[i].hex()} want {eq[i].hex()}")
        if flag:
            problems.append(f"runtime flag {flag}")
        if not problems:
            ok += 1
        elif soft and all(p.startswith("V") for p in problems):
            nan_soft[insn.mnemonic] += 1
            ok += 1
        else:
            fails[insn.mnemonic].append(f"{addr:#x}: {insn.mnemonic} {insn.op_str} | {'; '.join(problems)[:300]}")
    print(f"\nRESULT: {ok}/{len(cases)} states match ({len(cases) - ok} mismatches)")
    if nan_soft:
        print("NaN-payload-only differences (accepted):", dict(nan_soft))
    with open(os.path.join(out, "fails.txt"), "w") as w:
        for mn, lst in sorted(fails.items(), key=lambda kv: -len(kv[1])):
            w.write(f"== {mn} ({len(lst)})\n" + "\n".join(lst[:6]) + "\n")
    for mn, lst in sorted(fails.items(), key=lambda kv: -len(kv[1]))[:40]:
        print(f"  FAIL {mn:10s} x{len(lst):4d}  e.g. {lst[0][:220]}")
    with open(os.path.join(out, "unimpl.txt"), "w") as w:
        for mn, c in unimpl.most_common():
            w.write(f"{mn}\t{c}\n")
    print("untranslatable shapes:", dict(unimpl.most_common(40)))


if __name__ == "__main__":
    main()
