"""romfs_patch_cfg - RomFS of an update (BKTR patch over the base game's RomFS), served from the two NSPs.

Usage: py -3 -I romfs_patch_cfg.py <base.nsp> <update.nsp> <prod.keys> <out.cfg>
       py -3 -I romfs_patch_cfg.py --selftest-identity <base.nsp> <prod.keys> <out.cfg>

Writes <out.cfg> (read by runtime/romfs.c) and <out.cfg>.tables (flattened tables, little-endian):
  u32 n_indirect, u32 n_ctrex
  n_indirect x { u64 virtual_offset, u64 physical_offset, u32 storage (0 = base RomFS section, 1 = update section), u32 0 }
  n_ctrex    x { u64 offset (in the update section), u32 generation, u32 encrypted (1) / plain (0) }
Then checks the result: RomFS header, and SHA-256 of random data blocks against the IVFC hash level.

--selftest-identity builds a fake patch whose "update" is the base RomFS section itself (alternating storages, every
entry generation = the base counter's generation): reading it must give exactly the base RomFS. It exercises the
runtime's patch path without an update file (compare with the plain cfg).
"""
import bisect
import hashlib
import os
import random
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nxextract import load_keys, parse_pfs0, NCA
from Crypto.Cipher import AES
from Crypto.Util import Counter

NODE = 0x4000


def open_program(nsp, keys):
    f = open(nsp, "rb")
    def fread(o, n): f.seek(o); return f.read(n)
    files = parse_pfs0(fread, 0)
    tk = {}
    for n, (o, s) in files.items():
        if n.endswith(".tik"):
            t = fread(o, s); tk[t[0x2A0:0x2B0].hex()] = t[0x180:0x190]
    for n, (o, s) in files.items():
        if n.endswith(".nca") and not n.endswith(".cnmt.nca"):
            nca = NCA(f, o, s, keys, tk)
            if nca.content_type == 0:
                return f, nca
    sys.exit(f"{nsp}: no Program NCA")


def romfs_section(nca, want_enc):
    for i in range(4):
        st, en, fsh = nca.section(i)
        if en and fsh[2] == 0 and fsh[3] == 3 and fsh[4] in want_enc:
            return i, st, en, fsh
    sys.exit(f"no RomFS section with encryption {want_enc}")


def ivfc_levels(fsh):
    """[(offset, size, block_log2)] for the 6 IVFC levels (last = RomFS data)"""
    assert fsh[8:12] == b"IVFC", "no IVFC header"
    return [struct.unpack_from("<QQI", fsh, 8 + 0x10 + i * 0x18) for i in range(6)]


def ctr_read(f, nca, nca_pos, n, ctr_hi):
    """AES-CTR decrypt n bytes at nca_pos (position in the NCA, drives the counter)"""
    a0 = nca_pos & ~15; pad = nca_pos - a0
    f.seek(nca.off + a0)
    raw = f.read((pad + n + 15) & ~15)
    c = Counter.new(64, prefix=ctr_hi, initial_value=a0 >> 4)
    return AES.new(nca.ctr_key, AES.MODE_CTR, counter=c).decrypt(raw)[pad:pad + n]


def bucket_entries(blob, count, esize):
    """entries of a one-level BucketTree table (offset node + entry sets)"""
    idx, nsets, end = struct.unpack_from("<iiq", blob, 0)
    per = (NODE - 0x10) // esize
    sets = (count + per - 1) // per
    assert idx == 0 and nsets == sets, f"bucket tree header: index {idx}, sets {nsets}, expected {sets}"
    assert sets <= (NODE - 0x10) // 8, "two-level bucket tree not supported"
    out = []
    for s in range(sets):
        base = NODE * (1 + s)
        sidx, scnt, send = struct.unpack_from("<iiq", blob, base)
        assert sidx == s, f"entry set {s}: index {sidx}"
        for e in range(scnt):
            out.append(blob[base + 0x10 + e * esize: base + 0x10 + (e + 1) * esize])
    assert len(out) == count, f"{len(out)} entries, header says {count}"
    return out, end


class Patched:
    """Python twin of runtime/romfs.c's patch path (used for the self-check)"""
    def __init__(self, bf, bnca, bst, bctr, uf, unca, ust, uctr, ind, ctrex):
        self.b = (bf, bnca, bst, bctr); self.u = (uf, unca, ust, uctr)
        self.ind = ind; self.iv = [e[0] for e in ind]
        self.cx = ctrex; self.co = [e[0] for e in ctrex]

    def read(self, virt, n):
        out = b""
        while n:
            i = bisect.bisect_right(self.iv, virt) - 1
            v, p, st = self.ind[i]
            seg_end = self.ind[i + 1][0] if i + 1 < len(self.ind) else 1 << 62
            take = min(n, seg_end - virt)
            phys = p + (virt - v)
            if st == 0:
                f, nca, sst, ctr = self.b
                out += ctr_read(f, nca, sst + phys, take, ctr)
            else:
                out += self.read_patch(phys, take)
            virt += take; n -= take
        return out

    def read_patch(self, phys, n):
        f, nca, sst, ctr = self.u
        out = b""
        while n:
            j = bisect.bisect_right(self.co, phys) - 1
            off, gen, enc = self.cx[j]
            seg_end = self.cx[j + 1][0] if j + 1 < len(self.cx) else 1 << 62
            take = min(n, seg_end - phys)
            if enc:
                c = ctr[:4] + struct.pack(">I", gen)
                out += ctr_read(f, nca, sst + phys, take, c)
            else:
                f.seek(nca.off + sst + phys); out += f.read(take)
            phys += take; n -= take
        return out


def check(reader, levels, label):
    d_off, d_size, d_log = levels[5]
    h_off = levels[4][0]
    hdr = reader.read(d_off, 0x50)
    assert struct.unpack_from("<Q", hdr, 0)[0] == 0x50, f"{label}: RomFS header did not decrypt"
    bs = 1 << d_log
    nblk = d_size // bs                       # whole blocks only (the last partial block is skipped)
    rnd = random.Random(1234)
    picks = sorted(set([0, nblk - 1] + [rnd.randrange(nblk) for _ in range(300)]))
    bad = 0
    for b in picks:
        data = reader.read(d_off + b * bs, bs)
        want = reader.read(h_off + 32 * b, 32)
        if hashlib.sha256(data).digest() != want: bad += 1
    print(f"{label}: RomFS header ok; {len(picks)} random {bs // 1024} KB blocks checked against the IVFC hashes, "
          f"{bad} wrong")
    return bad == 0


def write_out(out, base_nsp, bnca, bst, bctr, upd_nsp, unca, ust, uctr, levels, ind, ctrex):
    with open(out + ".tables", "wb") as w:
        w.write(struct.pack("<II", len(ind), len(ctrex)))
        for v, p, s in ind: w.write(struct.pack("<QQII", v, p, s, 0))
        for o, g, e in ctrex: w.write(struct.pack("<QII", o, g, e))
    d_off, d_size, _ = levels[5]
    with open(out, "w") as w:
        w.write(f"nsp {os.path.abspath(base_nsp)}\nnca_offset {bnca.off:#x}\n")
        w.write(f"base_section_offset {bst:#x}\nctr_hi {bctr.hex()}\nkey {bnca.ctr_key.hex()}\n")
        w.write(f"patch_nsp {os.path.abspath(upd_nsp)}\npatch_nca_offset {unca.off:#x}\n")
        w.write(f"patch_section_offset {ust:#x}\npatch_ctr_hi {uctr.hex()}\npatch_key {unca.ctr_key.hex()}\n")
        w.write(f"patch_tables {os.path.abspath(out + '.tables')}\n")
        w.write(f"data_offset {d_off:#x}\ndata_size {d_size:#x}\n")


class _Src:
    def __init__(self, path, nca_off, key):
        self.f, self.nca_off, self.key = open(path, "rb"), nca_off, key

    def ctr(self, nca_pos, n, ctr_hi, enc=True):
        a0 = nca_pos & ~15; pad = nca_pos - a0
        self.f.seek(self.nca_off + a0)
        raw = self.f.read((pad + n + 15) & ~15)
        if enc:
            raw = AES.new(self.key, AES.MODE_CTR, counter=Counter.new(64, prefix=ctr_hi, initial_value=a0 >> 4)).decrypt(raw)
        return raw[pad:pad + n]


def reader_from_cfg(cfg):
    """read(off, n) over the RomFS data described by a runtime cfg (plain or patched), same logic as runtime/romfs.c"""
    c = {}
    for l in open(cfg):
        k, _, v = l.strip().partition(" ")
        c[k] = v
    h = lambda k: int(c[k], 16)
    base = _Src(c["nsp"], h("nca_offset"), bytes.fromhex(c["key"]))
    bctr = bytes.fromhex(c["ctr_hi"]); d_off = h("data_offset")
    if "patch_tables" not in c:
        return lambda off, n: base.ctr(d_off + off, n, bctr)
    patch = _Src(c["patch_nsp"], h("patch_nca_offset"), bytes.fromhex(c["patch_key"]))
    pctr = bytes.fromhex(c["patch_ctr_hi"]); bsec = h("base_section_offset"); psec = h("patch_section_offset")
    t = open(c["patch_tables"], "rb").read()
    ni, nc = struct.unpack_from("<II", t, 0)
    ind = [struct.unpack_from("<QQI", t, 8 + 24 * k) for k in range(ni)]
    cx = [struct.unpack_from("<QII", t, 8 + 24 * ni + 16 * k) for k in range(nc)]
    iv = [e[0] for e in ind]; co = [e[0] for e in cx]

    def read_patch(phys, n):
        out = b""
        while n:
            j = bisect.bisect_right(co, phys) - 1
            off, gen, enc = cx[j]
            take = min(n, (co[j + 1] if j + 1 < nc else 1 << 62) - phys)
            out += patch.ctr(psec + phys, take, pctr[:4] + struct.pack(">I", gen), enc)
            phys += take; n -= take
        return out

    def read(off, n):
        virt, out = d_off + off, b""
        while n:
            i = bisect.bisect_right(iv, virt) - 1
            v, p, st = ind[i]
            take = min(n, (iv[i + 1] if i + 1 < ni else 1 << 62) - virt)
            phys = p + (virt - v)
            out += base.ctr(bsec + phys, take, bctr) if st == 0 else read_patch(phys, take)
            virt += take; n -= take
        return out
    return read


def main():
    a = sys.argv[1:]
    identity = a and a[0] == "--selftest-identity"
    if identity: base_nsp, keyfile, out = a[1:4]; upd_nsp = base_nsp
    else: base_nsp, upd_nsp, keyfile, out = a[0:4]
    keys = load_keys(keyfile)
    bf, bnca = open_program(base_nsp, keys)
    _, bst, ben, bfsh = romfs_section(bnca, (3,))
    bctr = bfsh[0x140:0x148][::-1]

    if identity:
        uf, unca, ust, uctr = bf, bnca, bst, bctr
        levels = ivfc_levels(bfsh)
        size = ben - bst
        rnd = random.Random(7)
        ind, v = [], 0
        while v < size:                       # alternate storages every 1-64 MB, phys = virt (same section)
            ind.append((v, v, len(ind) & 1)); v += rnd.randrange(1, 64) << 20
        gen = struct.unpack(">I", bctr[4:8])[0]
        ctrex, o = [], 0
        while o < size:
            ctrex.append((o, gen, 1)); o += rnd.randrange(1, 64) << 20
    else:
        uf, unca = open_program(upd_nsp, keys)
        _, ust, uen, ufsh = romfs_section(unca, (4,))
        uctr = ufsh[0x140:0x148][::-1]
        levels = ivfc_levels(ufsh)
        i_off, i_size = struct.unpack_from("<QQ", ufsh, 0x100)
        i_hdr = ufsh[0x110:0x120]
        c_off, c_size = struct.unpack_from("<QQ", ufsh, 0x120)
        c_hdr = ufsh[0x130:0x140]
        assert i_hdr[:4] == b"BKTR" and c_hdr[:4] == b"BKTR", "no BKTR patch info"
        i_cnt = struct.unpack_from("<i", i_hdr, 8)[0]
        c_cnt = struct.unpack_from("<i", c_hdr, 8)[0]
        # the AesCtrEx table is plain AES-CTR with the section counter
        cblob = ctr_read(uf, unca, ust + c_off, c_size, uctr)
        ents, c_end = bucket_entries(cblob, c_cnt, 0x10)
        ctrex = []
        for e in ents:
            o, encv, gen = struct.unpack_from("<QB3xi", e)
            ctrex.append((o, gen & 0xFFFFFFFF, 1 if encv == 0 else 0))
        # the indirect table: try plain AES-CTR first, then through the AesCtrEx layer
        tmp = Patched(bf, bnca, bst, bctr, uf, unca, ust, uctr, [(0, 0, 1)], ctrex)
        ind = None
        for how, blob in (("plain CTR", lambda: ctr_read(uf, unca, ust + i_off, i_size, uctr)),
                          ("AesCtrEx", lambda: tmp.read_patch(i_off, i_size))):
            try:
                ents, i_end = bucket_entries(blob(), i_cnt, 0x14)
            except AssertionError as ex:
                print(f"indirect table via {how}: {ex}"); continue
            ind = [struct.unpack_from("<QQi", e) for e in ents]
            print(f"indirect table decrypted via {how}: {len(ind)} entries, virtual size {i_end:#x}")
            break
        assert ind, "indirect table did not decrypt"
        ind = [(v, p, s) for v, p, s in ind]
        assert all(ind[k][0] < ind[k + 1][0] for k in range(len(ind) - 1)), "indirect entries not sorted"
        assert all(s in (0, 1) for _, _, s in ind), "unknown storage index"
        print(f"AesCtrEx table: {len(ctrex)} entries; storages used: base {sum(s == 0 for *_, s in ind)}, "
              f"update {sum(s == 1 for *_, s in ind)}")

    reader = Patched(bf, bnca, bst, bctr, uf, unca, ust, uctr, ind, ctrex)
    if not check(reader, levels, "patched RomFS" if not identity else "identity patch"):
        sys.exit("SELF-CHECK FAILED: cfg not written")
    write_out(out, base_nsp, bnca, bst, bctr, upd_nsp, unca, ust, uctr, levels, ind, ctrex)
    print(f"wrote {out} and {out}.tables ({len(ind)} + {len(ctrex)} entries); RomFS {levels[5][1] / 2**30:.2f} GB")


if __name__ == "__main__":
    main()
