"""nro_seed - give every module extracted from data.arc (work/nro_aot) a fixed load slot in work/nro.

Modules that already have a slot keep it (code recompiled for a slot only runs at that address); new ones get the
next free slots in module-id order, so the layout is the same on every machine for the same set of modules.
Usage: py -3 -I nro_seed.py <project_dir>"""
import os, shutil, sys

proj = sys.argv[1]
src, dst = os.path.join(proj, "work", "nro_aot"), os.path.join(proj, "work", "nro")
os.makedirs(dst, exist_ok=True)
used = {}
lay = os.path.join(dst, "layout.txt")
if os.path.exists(lay):
    for line in open(lay):
        p = line.split()
        if len(p) == 2:
            used[p[0]] = int(p[1])
for fn in os.listdir(dst):
    if fn.endswith(".slot"):
        used[fn[:-5]] = int(open(os.path.join(dst, fn)).read().split()[0])
taken = set(used.values())
nxt, added = 0, 0
for fn in sorted(os.listdir(src)):
    if not fn.endswith(".nro"):
        continue
    mid = fn[:-4]
    out = os.path.join(dst, fn)
    if not os.path.exists(out):
        shutil.copyfile(os.path.join(src, fn), out)
    if mid not in used:
        while nxt in taken:
            nxt += 1
        open(os.path.join(dst, mid + ".slot"), "w").write(f"{nxt}\n")
        used[mid] = nxt; taken.add(nxt); added += 1
print(f"modules: {len(used)} with a load slot ({added} new)")
