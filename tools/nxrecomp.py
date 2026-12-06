"""nxrecomp - emit C for a whole module from the step-3 CFG (step 4 of the SSBU recomp).

Usage: py -3 -I nxrecomp.py <project_dir> <module> [jobs]
Output: work/recomp/<module>/{funcs.h, table.c, chunk_NNNN.c, report.txt}
"""
import collections
import multiprocessing as mp
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arm2c import Tr, Unimpl, make_cs, CC  # noqa: E402
from layout import layout  # noqa: E402

FUNCS_PER_CHUNK = 400
BRANCH = {"b", "bl", "br", "blr", "ret", "cbz", "cbnz", "tbz", "tbnz"}

G = {}  # per-worker globals


def init_worker(proj, mod):
    exefs = os.path.join(proj, "work", "exefs")
    lay = layout(exefs)[mod]
    G["base"] = lay["base"]
    G["img"] = open(os.path.join(exefs, mod + ".bin"), "rb").read()
    cfg = os.path.join(exefs, mod + ".cfg")
    G["funcs"] = []
    for l in open(os.path.join(cfg, "functions.tsv")):
        p = l.rstrip("\n").split("\t")
        G["funcs"].append((int(p[0], 16), int(p[1], 16)))
    # functions with exception tables extend to their FDE end (landing pads follow the last return)
    fp = os.path.join(exefs, mod + ".fde")
    if os.path.exists(fp):
        fde_end = {}
        for l in open(fp):
            p = l.split()
            if len(p) == 2:
                fde_end[int(p[0], 16) - G["base"]] = int(p[1], 16) - G["base"]
        G["funcs"] = [(s, max(e, fde_end.get(s, e))) for s, e in G["funcs"]]
    G["fset"] = {G["base"] + s for s, _ in G["funcs"]}
    G["jt"] = {}
    for l in open(os.path.join(cfg, "jumptables.tsv")):
        p = l.rstrip("\n").split("\t")
        G["jt"][G["base"] + int(p[0], 16)] = [G["base"] + int(t, 16) for t in p[5].split(",")]
    G["unres"] = set()
    up = os.path.join(cfg, "br_unresolved.txt")
    if os.path.exists(up):
        for l in open(up):
            if l.strip():
                G["unres"].add(G["base"] + int(l.strip(), 16))
    G["setjmp"] = set()
    sj = os.path.join(exefs, mod + ".setjmp")       # tools/find_setjmp.py
    if os.path.exists(sj):
        G["setjmp"] = {int(l.strip(), 16) for l in open(sj) if l.strip()}
    # hand-written guest patches (tools/patches/<module>.txt): pc -> (target, C condition)
    G["patches"] = {}
    # a tree with its own work/patches/ (another game build, e.g. v13/) uses those instead of tools/patches
    pp = os.path.join(exefs, "..", "patches", mod + ".txt")
    if not os.path.isdir(os.path.join(exefs, "..", "patches")):
        pp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "patches", mod + ".txt")
    if os.path.exists(pp):
        for l in open(pp):
            l = l.split("#")[0].strip()
            if l:
                pc, tgt, cond = l.split(None, 2)
                G["patches"][int(pc, 16)] = (None if tgt == "-" else int(tgt, 16), cond)   # "-": raw C statement
    # C++ exception call sites (tools/find_eh.py): sorted (start, end, landing pad)
    G["eh"] = []
    ehp = os.path.join(exefs, mod + ".eh")
    if os.path.exists(ehp):
        for l in open(ehp):
            p = l.split()
            if len(p) == 4:
                G["eh"].append((int(p[0], 16), int(p[1], 16), int(p[2], 16)))
        G["eh"].sort()
    G["eh_starts"] = [e[0] for e in G["eh"]]
    G["cs"] = make_cs()
    G["tr"] = Tr()


def fname(a):
    return f"f_{a:x}"


def call_direct(t):
    return f"{fname(t)}(c)" if t in G["fset"] else f"rt_call(c, {t:#x}ULL)"


def reg_read(tr, insn, idx):
    from arm2c import Op
    o = Op(insn, insn.operands[idx])
    return tr.R(o)


def eh_pad_for(pc):
    """landing pad of the call-site entry covering pc, or None"""
    import bisect
    k = bisect.bisect_right(G["eh_starts"], pc) - 1
    while k >= 0 and G["eh"][k][0] <= pc:
        s, e, lp = G["eh"][k]
        if s <= pc < e:
            return lp
        if pc - s > 0x100000:
            break
        k -= 1
    return None


def emit_function(start, end):
    base, img, cs, tr = G["base"], G["img"], G["cs"], G["tr"]
    fs, fe = base + start, base + end
    code = img[start:end]
    insns = []
    off = 0
    while off < len(code):
        got = False
        for i in cs.disasm(code[off:], fs + off):
            insns.append(i)
            off += 4
            got = True
        if off < len(code):
            insns.append(int.from_bytes(code[off:off + 4], "little") | (1 << 40))  # undecodable word marker
            insns[-1] = (fs + off, insns[-1] & 0xFFFFFFFF)
            off += 4
    # labels
    labels = set()
    for i in insns:
        if isinstance(i, tuple):
            continue
        mn = i.mnemonic.split(".")[0]
        if mn in ("b", "cbz", "cbnz", "tbz", "tbnz"):
            t = i.operands[-1].imm
            if fs <= t < fe:
                labels.add(t)
        elif mn == "br" and i.address in G["jt"]:
            labels.update(t for t in G["jt"][i.address] if fs <= t < fe)
    # C++ exceptions: calls covered by a call-site entry whose landing pad is in this function
    eh_calls = {}
    for i in insns:
        if not isinstance(i, tuple) and i.mnemonic in ("bl", "blr"):
            lp = eh_pad_for(i.address)
            if lp is not None and fs <= lp < fe:
                eh_calls[i.address] = lp
    eh_pads = sorted(set(eh_calls.values()))
    labels.update(eh_pads)
    labels.update(t for pc, (t, _) in G["patches"].items() if fs <= pc < fe and t is not None and fs <= t < fe)
    # functions with an unresolved computed jump: every instruction is a possible target
    anyjump = any(not isinstance(i, tuple) and i.mnemonic == "br" and i.address in G["unres"] for i in insns)
    all_pcs = [i[0] if isinstance(i, tuple) else i.address for i in insns]
    if anyjump:
        labels.update(all_pcs)
    out = [f"void {fname(fs)}(Ctx *c) {{"]
    if eh_pads:
        # one native resume point per invocation, taken at the first protected call (sp is the frame's sp there,
        # which is what the unwinder restores); the guest unwinder's jump to a landing pad comes back through it
        out.append("  volatile int eh_reg_ = 0;")
    stats = collections.Counter()
    last_uncond = False
    for i in insns:
        if isinstance(i, tuple):
            pc, word = i
            if pc in labels:
                out.append(f"L_{pc:x}:;")
            out.append(f"  rt_trap(c, {pc:#x}ULL, {word:#x}); return;")
            stats["undecodable"] += 1
            last_uncond = True
            continue
        pc = i.address
        if pc in labels:
            out.append(f"L_{pc:x}:;")
        if pc in G["patches"]:
            t, cond = G["patches"][pc]
            out.append(f"  {cond}   /* tools/patches */" if t is None else f"  if ({cond}) goto L_{t:x};   /* tools/patches */")
        mn = i.mnemonic
        head = mn.split(".")[0]
        last_uncond = False

        def br(t):
            if fs <= t < fe:
                return f"goto L_{t:x};"
            stats["tailcall_direct"] += 1
            return f"{{ {call_direct(t)}; return; }}"

        if head in BRANCH:
            if mn == "b":
                out.append(f"  {br(i.operands[0].imm)}")
                last_uncond = True
            elif head == "b":  # b.cond
                out.append(f"  if (C_{CC[i.cc]}) {br(i.operands[0].imm)}")
            elif mn in ("cbz", "cbnz"):
                r = reg_read(tr, i, 0)
                out.append(f"  if ({r} {'==' if mn == 'cbz' else '!='} 0) {br(i.operands[1].imm)}")
            elif mn in ("tbz", "tbnz"):
                r = reg_read(tr, i, 0)
                bit = i.operands[1].imm
                out.append(f"  if (((uint64_t){r} >> {bit} & 1) {'==' if mn == 'tbz' else '!='} 0) {br(i.operands[2].imm)}")
            if mn in ("bl", "blr") and pc in eh_calls:
                out.append(f"  if (!eh_reg_) {{ eh_reg_ = 1; if (RT_EH_FRAME(c, {fs:#x}ULL)) goto L_eh_dispatch_; }}")
                stats["eh_protected_calls"] += 1
            if mn == "bl":
                t = i.operands[0].imm
                if t in G["setjmp"]:
                    # setjmp returns twice: a later longjmp to (pc + 4, this sp) resumes here natively
                    out.append(f"  c->x[30] = {pc + 4:#x}ULL; if (!RT_SETJMP(c, {pc + 4:#x}ULL)) {call_direct(t)};")
                    stats["setjmp_sites"] += 1
                else:
                    out.append(f"  c->x[30] = {pc + 4:#x}ULL; {call_direct(t)};")
                stats["bl"] += 1
                # "bl over a literal": the word after the BL is data (read through x30), so the callee never
                # comes back here -> the call ends this path like a tail call
                nxt_word = int.from_bytes(img[pc + 4 - base:pc + 8 - base], "little") if pc + 8 - base <= len(img) else 0
                nxt_ok = next(cs.disasm(img[pc + 4 - base:pc + 8 - base], pc + 4), None) if pc + 4 < fe else None
                if pc + 4 < fe and (nxt_ok is None or nxt_ok.mnemonic in ("udf", "brk", "hlt")):
                    out.append("  return;")
                    stats["bl_over_literal"] += 1
                    last_uncond = True
            elif mn == "blr":
                r = reg_read(tr, i, 0)
                out.append(f"  {{ uint64_t t = {r}; c->x[30] = {pc + 4:#x}ULL; rt_call(c, t); }}")
                stats["blr"] += 1
            elif mn == "br":
                r = reg_read(tr, i, 0)
                if pc in G["jt"]:
                    cases = []
                    for t in sorted(set(G["jt"][pc])):
                        cases.append(f"case {t:#x}ULL: {br(t)}")
                    out.append(f"  {{ uint64_t t = {r}; switch (t) {{ {' '.join(cases)} default: rt_call(c, t); return; }} }}")
                    stats["jumptable"] += 1
                elif pc in G["unres"]:
                    cases = " ".join(f"case {t:#x}ULL: goto L_{t:x};" for t in all_pcs)
                    out.append(f"  {{ uint64_t t = {r}; switch (t) {{ {cases} default: rt_call(c, t); return; }} }}")
                    stats["br_any_target"] += 1
                else:
                    out.append(f"  {{ uint64_t t = {r}; rt_call(c, t); return; }}")
                    stats["br_indirect"] += 1
                last_uncond = True
            elif mn == "ret":
                out.append("  return;")
                last_uncond = True
            continue
        try:
            body = tr.translate(i, pc)
        except Unimpl as e:
            stats[f"unimpl:{mn}"] += 1
            body = f'rt_unimpl(c, {pc:#x}ULL, "{mn} {i.op_str}");'
        out.append(f"  {body}")
        if mn in ("brk", "udf", "hlt"):
            out.append("  return;")
            last_uncond = True
    if not last_uncond:
        out.append(f"  {call_direct(fe)}; return;")
        stats["fallthrough"] += 1
    if eh_pads:
        cases = " ".join(f"case {lp:#x}ULL: goto L_{lp:x};" for lp in eh_pads)
        out.append(f"L_eh_dispatch_:; switch (rt_eh_target()) {{ {cases} default: rt_eh_bad(c); return; }}")
        stats["eh_functions"] += 1
    out.append("}")
    stats["instructions"] += len(insns)
    stats["_anyjump"] = 1 if anyjump else 0
    return "\n".join(out), stats


def write_if_changed(path, text, stats):
    old = open(path).read() if os.path.exists(path) else None
    if old != text:  # keep timestamps of unchanged chunks so the build skips them
        with open(path, "w") as w:
            w.write(text)
        stats["chunks_rewritten"] += 1


def emit_chunk(args):
    k, items, out_dir = args
    normal = ['#include "funcs.h"\n']
    anyj = ['#include "funcs.h"\n']
    stats = collections.Counter()
    for s, e in items:
        txt, st = emit_function(s, e)
        (anyj if st.pop("_anyjump") else normal).append(txt)
        stats.update(st)
    write_if_changed(os.path.join(out_dir, f"chunk_{k:04d}.c"), "\n".join(normal), stats)
    # functions with an any-target computed jump (every instruction labelled) build at -O0: the optimiser is
    # extremely slow on them and they are rare
    apath = os.path.join(out_dir, f"anyjump_{k:04d}.c")
    if len(anyj) > 1:
        write_if_changed(apath, "\n".join(anyj), stats)
    elif os.path.exists(apath):
        os.remove(apath)
    return stats


def main():
    proj, mod = sys.argv[1:3]
    jobs = int(sys.argv[3]) if len(sys.argv) > 3 else max(1, os.cpu_count() - 1)
    t0 = time.time()
    init_worker(proj, mod)
    base = G["base"]
    out_dir = os.path.join(proj, "work", "recomp", mod)
    os.makedirs(out_dir, exist_ok=True)
    funcs = G["funcs"]
    # chunks by address range (256 KB of guest code each): adding a function only changes its own chunk
    by_chunk = collections.defaultdict(list)
    for s, e in funcs:
        by_chunk[s >> 18].append((s, e))
    keep = {f"chunk_{k:04d}.c" for k in by_chunk} | {f"anyjump_{k:04d}.c" for k in by_chunk}
    for f in os.listdir(out_dir):
        if (f.startswith("chunk_") or f.startswith("anyjump_")) and f not in keep:
            os.remove(os.path.join(out_dir, f))
    hdr = '#pragma once\n#include "recomp.h"\n' + "".join(f"void {fname(base + s)}(Ctx *c);\n" for s, _ in funcs)
    hpath = os.path.join(out_dir, "funcs.h")
    if not os.path.exists(hpath) or open(hpath).read() != hdr:
        open(hpath, "w").write(hdr)
    with open(os.path.join(out_dir, "table.c"), "w") as w:
        w.write('#include "funcs.h"\n#include "rt_table.h"\n')
        w.write(f"const RtFunc rt_table_{mod}[] = {{\n")
        for s, _ in funcs:
            w.write(f"  {{{base + s:#x}ULL, {fname(base + s)}}},\n")
        w.write("};\n")
        w.write(f"const unsigned rt_table_{mod}_count = {len(funcs)};\n")
    chunks = [(k, items, out_dir) for k, items in sorted(by_chunk.items())]
    total = collections.Counter()
    with mp.Pool(jobs, initializer=init_worker, initargs=(proj, mod)) as pool:
        for n, st in enumerate(pool.imap_unordered(emit_chunk, chunks)):
            total.update(st)
            if n % 20 == 0:
                print(f"  {n + 1}/{len(chunks)} chunks", flush=True)
    unimpl = {k: v for k, v in total.items() if k.startswith("unimpl:")}
    rep = [f"module {mod}: {len(funcs)} functions, {len(chunks)} chunks, {time.time() - t0:.0f}s"]
    rep += [f"{k}: {v}" for k, v in sorted(total.items()) if not k.startswith("unimpl:")]
    rep.append(f"untranslated instructions: {sum(unimpl.values())} {dict(sorted(unimpl.items(), key=lambda kv: -kv[1])[:30])}")
    open(os.path.join(out_dir, "report.txt"), "w").write("\n".join(rep) + "\n")
    print("\n".join(rep))


if __name__ == "__main__":
    main()
