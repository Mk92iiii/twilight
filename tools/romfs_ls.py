"""romfs_ls - list (and optionally extract) files of the game's RomFS straight from the NSP.
Usage: py -3 -I romfs_ls.py <game.nsp> <prod.keys> [pattern] [out_dir]
  pattern: substring filter on the path (e.g. ".nro"); out_dir: extract matching files there."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nxextract import load_keys, parse_pfs0, NCA

nsp, keyfile = sys.argv[1:3]
pattern = sys.argv[3] if len(sys.argv) > 3 else ""
out_dir = sys.argv[4] if len(sys.argv) > 4 else None
keys = load_keys(keyfile)
f = open(nsp, "rb")
def fread(o, n): f.seek(o); return f.read(n)
files = parse_pfs0(fread, 0)
tk = {}
for n, (o, s) in files.items():
    if n.endswith(".tik"):
        t = fread(o, s); tk[t[0x2A0:0x2B0].hex()] = t[0x180:0x190]
read = None
for n, (o, s) in files.items():
    if n.endswith(".nca") and not n.endswith(".cnmt.nca"):
        nca = NCA(f, o, s, keys, tk)
        if nca.content_type != 0:
            continue
        for i in range(4):
            st, en, fsh = nca.section(i)
            if en and fsh[2] == 0 and fsh[3] == 3:
                lvl5 = struct.unpack_from("<Q", fsh, 8 + 0x10 + 5 * 0x18)[0]
                sec_read, _ = nca.reader(i)
                read = (lambda base: (lambda off, n: sec_read(base + off, n)))(lvl5)
if read is None:
    sys.exit("no RomFS")

hdr = read(0, 0x50)
(hsize, dh_off, dh_size, dm_off, dm_size, fh_off, fh_size, fm_off, fm_size, data_off) = struct.unpack_from("<10Q", hdr)
dirmeta = read(dm_off, dm_size)
filemeta = read(fm_off, fm_size)

def dir_path(off):
    parts = []
    while off != 0:
        parent, sib, child, file, hnext, nlen = struct.unpack_from("<6I", dirmeta, off)
        parts.append(dirmeta[off + 0x18: off + 0x18 + nlen].decode("utf-8", "replace"))
        off = parent
    return "/" + "/".join(reversed(parts))

out, total = [], 0
off = 0
while off < len(filemeta):
    parent, sib, doff, size, hnext, nlen = struct.unpack_from("<IIQQII", filemeta, off)
    name = filemeta[off + 0x20: off + 0x20 + nlen].decode("utf-8", "replace")
    path = (dir_path(parent).rstrip("/") + "/" + name)
    total += 1
    if pattern in path:
        out.append((path, data_off + doff, size))
    off += 0x20 + ((nlen + 3) & ~3)
print(f"{total} files in RomFS; {len(out)} match '{pattern}'")
for p, o, s in out[:200]:
    print(f"  {s:>12,d}  {p}")
if out_dir:
    for p, o, s in out:
        dst = os.path.join(out_dir, p.lstrip("/").replace("/", os.sep))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as w:
            pos = 0
            while pos < s:
                n = min(8 << 20, s - pos); w.write(read(o + pos, n)); pos += n
    print(f"extracted {len(out)} files to {out_dir}")
