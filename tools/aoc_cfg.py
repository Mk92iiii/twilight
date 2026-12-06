"""aoc_cfg - prepare the user's DLC (add-on content) for the runtime.
Usage: py -3 -I aoc_cfg.py <folder of DLC .nsp> <prod.keys> <out dir, e.g. work/aoc>
Each DLC NSP holds one small Data NCA (a RomFS of a few hundred bytes, encrypted with the title key of its ticket).
Its decrypted RomFS is written to <out dir>/<title id>.romfs; the runtime (fs.c, aoc:u) lists those files as the
installed DLC and serves them through OpenDataStorageByDataId. Nothing else is written; no key is printed or stored."""
import os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nxextract import load_keys, parse_pfs0, NCA

src, keyfile, out = sys.argv[1:4]
keys = load_keys(keyfile)
os.makedirs(out, exist_ok=True)
done = failed = 0
for name in sorted(os.listdir(src)):
    if not name.lower().endswith(".nsp"):
        continue
    path = os.path.join(src, name)
    try:
        with open(path, "rb") as f:
            def fread(o, n): f.seek(o); return f.read(n)
            files = parse_pfs0(fread, 0)
            tk, tid = {}, None
            for n, (o, s) in files.items():
                if n.endswith(".tik"):
                    t = fread(o, s); tk[t[0x2A0:0x2B0].hex()] = t[0x180:0x190]
                    tid = n[:16].lower()
            romfs = None
            for n, (o, s) in files.items():
                if not n.endswith(".nca") or n.endswith(".cnmt.nca"):
                    continue
                nca = NCA(f, o, s, keys, tk)
                if nca.content_type not in (4, 5):          # Data / PublicData
                    continue
                for i in range(4):
                    st, en, fsh = nca.section(i)
                    if en and fsh[2] == 0 and fsh[3] == 3:  # RomFS, IVFC
                        lvl5_off, lvl5_size = struct.unpack_from("<QQ", fsh, 8 + 0x10 + 5 * 0x18)
                        read, _ = nca.reader(i)
                        romfs = read(lvl5_off, lvl5_size)
                        break
            if not tid:                                     # no ticket (standard crypto): id from the file name
                m = re.search(r"\[(0100[0-9A-Fa-f]{12})\]", name); tid = m.group(1).lower() if m else None
            if not tid or romfs is None or struct.unpack_from("<Q", romfs, 0)[0] != 0x50:
                raise ValueError("no readable Data RomFS")
            with open(os.path.join(out, tid + ".romfs"), "wb") as w:
                w.write(romfs)
            done += 1
    except Exception as e:
        failed += 1
        print(f"  skipped {name}: {e}")
print(f"aoc_cfg: {done} DLC prepared in {out}, {failed} skipped")
