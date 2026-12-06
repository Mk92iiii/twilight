"""find_setjmp - list the entry points of setjmp in a module, for the recompiler.

A call to setjmp "returns twice": longjmp later resumes right after the call. Recompiled C cannot be re-entered in
the middle of a function, so nxrecomp turns every call to these addresses into a native resume point
(RT_SETJMP in runtime/recomp.h). Entry points are the module's own setjmp exports and its PLT stubs whose GOT slot
is relocated against setjmp (adrp x16 / ldr x17,[x16,#o] / add x16 / br x17).

Writes work/exefs/<module>.setjmp (absolute guest addresses, one per line).
Usage: py -3 -I find_setjmp.py <exefs_dir> <module>"""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from layout import layout

NAMES = {b"setjmp", b"_setjmp", b"__setjmp", b"sigsetjmp", b"__sigsetjmp"}


def main():
    d, mod = sys.argv[1:3]
    img = open(os.path.join(d, mod + ".bin"), "rb").read()
    base = layout(d)[mod]["base"]
    mod0 = struct.unpack_from("<I", img, 4)[0]
    dyn_off = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
    dyn, o = {}, dyn_off
    while True:
        tag, val = struct.unpack_from("<qQ", img, o); o += 16
        if tag == 0:
            break
        dyn[tag] = val
    strtab, symtab = dyn[5], dyn[6]
    nsyms = (strtab - symtab) // 24

    def sym(i):
        name_off, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", img, symtab + i * 24)
        s = strtab + name_off
        return img[s:img.index(b"\0", s)], shndx, value

    out = set()
    for i in range(1, nsyms):
        n, shndx, value = sym(i)
        if n in NAMES and shndx != 0 and value:
            out.add(base + value)
    # GOT slots relocated against setjmp (JUMP_SLOT 1026 / GLOB_DAT 1025 / ABS64 257)
    slots = set()
    for rel, relsz in ((dyn.get(23), dyn.get(2)), (dyn.get(7), dyn.get(8))):
        if not rel or not relsz:
            continue
        for k in range(rel, rel + relsz, 24):
            off, info, add = struct.unpack_from("<QQq", img, k)
            if (info & 0xFFFFFFFF) in (1025, 1026, 257) and sym(info >> 32)[0] in NAMES:
                slots.add(off)
    # PLT stubs: adrp x16, page ; ldr x17, [x16, #o] ; add x16, x16, #o ; br x17
    if slots:
        for pc in range(0, len(img) - 16, 4):
            a, l, ad, b = struct.unpack_from("<4I", img, pc)
            if (a & 0x9F00001F) != 0x90000010 or b != 0xD61F0220 or (l & 0xFFC003FF) != 0xF9400211:
                continue
            imm = ((a >> 29) & 3) | (((a >> 5) & 0x7FFFF) << 2)
            if imm & (1 << 20):
                imm -= 1 << 21
            page = (pc & ~0xFFF) + (imm << 12)
            got = page + ((l >> 10) & 0xFFF) * 8
            if got in slots:
                out.add(base + pc)
    path = os.path.join(d, mod + ".setjmp")
    with open(path, "w") as w:
        w.write("".join(f"{a:#x}\n" for a in sorted(out)))
    print(f"{mod}: {len(out)} setjmp entry point(s): {', '.join(hex(a) for a in sorted(out))}")


if __name__ == "__main__":
    main()
