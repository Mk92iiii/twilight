"""nro_import - turn NRO images captured at runtime (work/nro/<module id>.nro) into recompilable modules.

For each captured module with slot N (work/nro/layout.txt) it writes work/exefs/nro_N.bin / .seg and adds
"nro_N" to work/exefs/modules.json; it also writes work/recomp/extra_tables.c, the list of NRO dispatch tables
linked into the runtime.  Usage: py -3 -I nro_import.py <project_dir>
Then for each new module: nxfuncs.py, nxrecomp.py, build_module.sh (tools/rebuild_nro.sh does all of it)."""
import json, os, struct, sys

proj = sys.argv[1]
nro_dir = os.path.join(proj, "work", "nro")
exefs = os.path.join(proj, "work", "exefs")
recomp = os.path.join(proj, "work", "recomp")
mods_path = os.path.join(exefs, "modules.json")
modules = json.load(open(mods_path))

slots = {}
lay = os.path.join(nro_dir, "layout.txt")
if os.path.exists(lay):
    for line in open(lay):
        p = line.split()
        if len(p) == 2:
            slots[p[0]] = int(p[1])

for fn in os.listdir(nro_dir) if os.path.isdir(nro_dir) else []:
    if fn.endswith(".slot"):
        slots[fn[:-5]] = int(open(os.path.join(nro_dir, fn)).read().split()[0])
names = []
def write_if_changed(path, data):
    if os.path.exists(path) and open(path, "rb").read() == data:
        return
    open(path, "wb").write(data)


for mid, slot in sorted(slots.items(), key=lambda kv: kv[1]):
    path = os.path.join(nro_dir, mid + ".nro")
    if not os.path.exists(path):
        continue
    img = open(path, "rb").read()
    assert img[0x10:0x14] == b"NRO0", path
    (to, ts, ro, rs, do, ds) = struct.unpack_from("<6I", img, 0x20)
    bss = struct.unpack_from("<I", img, 0x38)[0]
    name = f"nro_{slot}"
    names.append(name)
    # write only when the content changes: rebuild_nro.sh retranslates every module whose .bin is newer than its build
    write_if_changed(os.path.join(exefs, name + ".bin"), img)
    write_if_changed(os.path.join(exefs, name + ".seg"), (" ".join(hex(x) for x in (to, ts, ro, rs, do, ds, bss)) + os.linesep).encode())
    modules[name] = {
        "build_id": mid,
        "segments": {"text": {"offset": to, "size": ts}, "rodata": {"offset": ro, "size": rs},
                     "data": {"offset": do, "size": ds}},
        "bss_size": bss, "image_size": len(img), "nro_slot": slot,
    }
    print(f"{name}: module {mid[:16]}..  text {ts:#x}  rodata {rs:#x}  data {ds:#x}  bss {bss:#x}")
json.dump(modules, open(mods_path, "w"), indent=2)

os.makedirs(recomp, exist_ok=True)
with open(os.path.join(recomp, "extra_tables.c"), "w") as w:
    w.write('#include "rt_table.h"\n')
    for n in names:
        w.write(f"extern const RtFunc rt_table_{n}[]; extern const unsigned rt_table_{n}_count;\n")
    w.write("const RtFunc *const rt_extra_tables[] = {" + "".join(f"rt_table_{n}, " for n in names) + "0};\n")
    w.write("const unsigned *const rt_extra_counts[] = {" + "".join(f"&rt_table_{n}_count, " for n in names) + "0};\n")
print(f"{len(names)} NRO module(s) registered")
