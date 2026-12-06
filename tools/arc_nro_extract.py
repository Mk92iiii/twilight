"""arc_nro_extract - extract chosen NRO versions from data.arc (list from arc_nro_table.py output, one
"<name> <module id> <arc offset> <size>" per line) into <out_dir>/<module id>.nro, skipping ids already in <skip_dir>.
For each module data.arc holds ~8 versions; the game loads the single one stored below arc+0x3F0000000
(the others are older versions kept by the updates), see PASSATION 4 December.
Usage: py -3 -I arc_nro_extract.py <romfs.cfg> <list> <out_dir> <skip_dir>"""
import os, sys, zstandard
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arc_nro_scan import romfs_find
from romfs_patch_cfg import reader_from_cfg

cfg, lst, out_dir, skip_dir = sys.argv[1:5]
read = reader_from_cfg(cfg)
arc_off, arc_size = romfs_find(read, "data.arc")
os.makedirs(out_dir, exist_ok=True)
have = {f[:-5] for f in os.listdir(skip_dir) if f.endswith(".slot")}
n = 0
for line in open(lst):
    name, mid, off, size = line.split(); off, size = int(off, 16), int(size)
    if mid in have:
        continue
    head = read(arc_off + off, 4)
    if head == b"\x28\xb5\x2f\xfd":
        d, out, src = zstandard.ZstdDecompressor().decompressobj(), bytearray(), off
        while len(out) < size and not d.eof:
            out += d.decompress(read(arc_off + src, 8 << 20)); src += 8 << 20
        img = bytes(out[:size])
    else:
        img = read(arc_off + off, size)
    assert img[0x10:0x14] == b"NRO0" and img[0x40:0x60].hex() == mid, (name, mid)
    open(os.path.join(out_dir, mid + ".nro"), "wb").write(img); n += 1
    print(f"{name} {mid[:16]} {size:,d}", flush=True)
print(f"done: {n} modules in {out_dir}")
