"""nxanalyze - survey a decompressed NSO image (step 2 of the SSBU recomp toolchain).

Usage: py -3 -I nxanalyze.py <exefs_dir> <module>   e.g.  work/exefs main
Writes <module>.analysis.json next to the image.
"""
import collections
import json
import os
import struct
import sys

DT = {1: "NEEDED", 5: "STRTAB", 6: "SYMTAB", 10: "STRSZ", 11: "SYMENT",
      7: "RELA", 8: "RELASZ", 23: "JMPREL", 2: "PLTRELSZ", 0x6ffffff9: "RELACOUNT"}


def main():
    d, mod = sys.argv[1:3]
    img = open(os.path.join(d, mod + ".bin"), "rb").read()
    meta = json.load(open(os.path.join(d, "modules.json")))[mod]
    text = meta["segments"]["text"]

    # MOD0 pointer lives at image+4
    mod0 = struct.unpack_from("<I", img, 4)[0]
    assert img[mod0:mod0 + 4] == b"MOD0", "no MOD0"
    dyn_off = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]

    dyn = {}
    needed = []
    o = dyn_off
    while True:
        tag, val = struct.unpack_from("<qQ", img, o)
        o += 16
        if tag == 0:
            break
        if tag == 1:
            needed.append(val)
        dyn[DT.get(tag, tag)] = val
    strtab, symtab = dyn["STRTAB"], dyn["SYMTAB"]
    nsyms = (strtab - symtab) // 24  # symtab precedes strtab in Nintendo's linker output

    def cstr(off):
        s = strtab + off
        return img[s:img.index(b"\0", s)].decode("ascii", "replace")

    imports, exports = [], []
    for i in range(1, nsyms):
        name_off, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", img, symtab + i * 24)
        name = cstr(name_off)
        if not name:
            continue
        (imports if shndx == 0 else exports).append(name)

    # rough function census: BL targets inside .text
    t0, tsz = text["offset"], text["size"]
    bl_targets = collections.Counter()
    blr = br = 0
    svc = collections.Counter()
    for pc in range(t0, t0 + tsz, 4):
        ins = struct.unpack_from("<I", img, pc)[0]
        if ins & 0xFC000000 == 0x94000000:  # BL
            imm = ins & 0x3FFFFFF
            if imm & 0x2000000:
                imm -= 1 << 26
            bl_targets[pc + imm * 4] += 1
        elif ins & 0xFFFFFC1F == 0xD63F0000:  # BLR
            blr += 1
        elif ins & 0xFFFFFC1F == 0xD61F0000:  # BR
            br += 1
        elif ins & 0xFFE0001F == 0xD4000001:  # SVC
            svc[(ins >> 5) & 0xFFFF] += 1

    def prefix(n):
        for p in ("_ZN2nn3gfx", "_ZN2nn3nvn", "nvn", "_ZN2nn2fs", "_ZN2nn3hid", "_ZN2nn5audio", "_ZN2nn2os",
                  "_ZN2nn3ldn", "_ZN2nn3nex", "_ZN2nn3ssl", "_ZN2nn6socket", "_ZN2nn"):
            if n.startswith(p):
                return p
        return "other(libc/c++/...)"

    cats = collections.Counter(prefix(n) for n in imports)
    out = {
        "module": mod,
        "image_size": len(img),
        "segments": meta["segments"],
        "dynamic_needed_count": len(needed),
        "symbols": {"imports": len(imports), "exports": len(exports)},
        "import_categories": dict(cats.most_common()),
        "text_instructions": tsz // 4,
        "distinct_bl_targets": len(bl_targets),
        "indirect_calls_BLR": blr,
        "indirect_jumps_BR": br,
        "svc_in_module": dict(svc),
        "sample_imports": sorted(imports)[:40],
    }
    json.dump(out, open(os.path.join(d, mod + ".analysis.json"), "w"), indent=2)
    with open(os.path.join(d, mod + ".imports.txt"), "w") as w:
        w.write("\n".join(sorted(imports)))
    with open(os.path.join(d, mod + ".exports.txt"), "w") as w:
        w.write("\n".join(sorted(exports)))
    for k, v in out.items():
        if k != "sample_imports":
            print(f"{k}: {v}")


if __name__ == "__main__":
    main()
