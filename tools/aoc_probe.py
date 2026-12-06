"""aoc_probe - TEMPORARY: list what a DLC NSP holds (files, NCA content types, RomFS sections). Prints no key.
Usage: py -3 -I aoc_probe.py <dlc.nsp> <prod.keys>"""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nxextract import load_keys, parse_pfs0, NCA

nsp, keyfile = sys.argv[1:3]
keys = load_keys(keyfile)
f = open(nsp, "rb")
def fread(o, n): f.seek(o); return f.read(n)
files = parse_pfs0(fread, 0)
tk = {}
for n, (o, s) in files.items():
    print(f"  {n}  {s} bytes")
    if n.endswith(".tik"):
        t = fread(o, s); tk[t[0x2A0:0x2B0].hex()] = t[0x180:0x190]
for n, (o, s) in files.items():
    if not n.endswith(".nca"):
        continue
    nca = NCA(f, o, s, keys, tk)
    print(f"  {n}: content type {nca.content_type}, title id {getattr(nca, 'title_id', '?')}")
    for i in range(4):
        st, en, fsh = nca.section(i)
        if en:
            print(f"    section {i}: {st:#x}-{en:#x} fs type {fsh[2]} hash type {fsh[3]}")
            if fsh[2] == 0 and fsh[3] == 3:
                lvl5_off, lvl5_size = struct.unpack_from("<QQ", fsh, 8 + 0x10 + 5 * 0x18)
                read, _ = nca.reader(i)
                hdr = read(lvl5_off, 0x50)
                print(f"      RomFS {lvl5_size} bytes, header ok: {struct.unpack_from('<Q', hdr, 0)[0] == 0x50}")
