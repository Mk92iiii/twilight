"""romfs_cfg - locate the RomFS data inside the NSP and write work/romfs.cfg for the runtime.
Usage: py -3 -I romfs_cfg.py <game.nsp> <prod.keys> <out.cfg>
The cfg holds the NSP path, where the RomFS bytes are, and the AES-CTR parameters to decrypt them on the fly."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nxextract import load_keys, parse_pfs0, NCA
from Crypto.Cipher import AES
from Crypto.Util import Counter

nsp, keyfile, out = sys.argv[1:4]
keys = load_keys(keyfile)
f = open(nsp, "rb")
def fread(o, n): f.seek(o); return f.read(n)
files = parse_pfs0(fread, 0)
tk = {}
for n, (o, s) in files.items():
    if n.endswith(".tik"):
        t = fread(o, s); tk[t[0x2A0:0x2B0].hex()] = t[0x180:0x190]
for n, (o, s) in files.items():
    if not n.endswith(".nca") or n.endswith(".cnmt.nca"):
        continue
    nca = NCA(f, o, s, keys, tk)
    if nca.content_type != 0:
        continue
    for i in range(4):
        st, en, fsh = nca.section(i)
        if en and fsh[2] == 0 and fsh[3] == 3:  # RomFS, IVFC
            lvl5_off, lvl5_size = struct.unpack_from("<QQ", fsh, 8 + 0x10 + 5 * 0x18)
            data_in_nca = st + lvl5_off
            ctr_hi = fsh[0x140:0x148][::-1]
            # self-check: RomFS header starts with its own size (0x50)
            read, _ = nca.reader(i)
            hdr = read(lvl5_off, 0x50)
            assert struct.unpack_from("<Q", hdr, 0)[0] == 0x50, "RomFS header did not decrypt"
            with open(out, "w") as w:
                w.write(f"nsp {os.path.abspath(nsp)}\n")
                w.write(f"nca_offset {o:#x}\ndata_offset {data_in_nca:#x}\ndata_size {lvl5_size:#x}\n")
                w.write(f"ctr_hi {ctr_hi.hex()}\nkey {nca.ctr_key.hex()}\n")
            print(f"RomFS: {lvl5_size / 2**30:.2f} GB at NCA+{data_in_nca:#x}; header ok; wrote {out}")
            sys.exit(0)
sys.exit("no RomFS section found")
