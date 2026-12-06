"""nxextract - NSP -> ExeFS -> decompressed NSO images (step 1 of the SSBU recomp toolchain).

Usage:  py -3 -I nxextract.py <game.nsp> <prod.keys> <out_dir>
Only the ExeFS (code) is extracted; RomFS (assets, ~14 GB) is left for later.
"""
import json
import os
import struct
import sys

import lz4.block
from Crypto.Cipher import AES
from Crypto.Util import Counter


# ---------------------------------------------------------------- keys
def load_keys(path):
    keys = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            if "=" in line:
                k, v = line.split("=", 1)
                keys[k.strip().lower()] = bytes.fromhex(v.strip())
    return keys


# ---------------------------------------------------------------- PFS0
def parse_pfs0(read, base):
    hdr = read(base, 0x10)
    magic, count, strsz = struct.unpack_from("<4sII", hdr)
    if magic != b"PFS0":
        raise ValueError(f"not a PFS0 at {base:#x}: {magic!r}")
    ents = read(base + 0x10, count * 0x18)
    strtab = read(base + 0x10 + count * 0x18, strsz)
    data_start = base + 0x10 + count * 0x18 + strsz
    files = {}
    for i in range(count):
        off, size, noff = struct.unpack_from("<QQI", ents, i * 0x18)
        name = strtab[noff:strtab.index(b"\0", noff)].decode()
        files[name] = (data_start + off, size)
    return files


# ---------------------------------------------------------------- AES-XTS (Nintendo tweak = big-endian sector no.)
def _gf_mul_x(t):
    v = int.from_bytes(t, "little") << 1
    if v >> 128:
        v = (v & ((1 << 128) - 1)) ^ 0x87
    return v.to_bytes(16, "little")


def xts_decrypt(key32, data, sector0=0, sector_size=0x200):
    k1, k2 = AES.new(key32[:16], AES.MODE_ECB), AES.new(key32[16:], AES.MODE_ECB)
    out = bytearray()
    for s in range(len(data) // sector_size):
        t = k2.encrypt((sector0 + s).to_bytes(16, "big"))
        sec = data[s * sector_size:(s + 1) * sector_size]
        for b in range(0, sector_size, 16):
            blk = bytes(a ^ c for a, c in zip(sec[b:b + 16], t))
            blk = k1.decrypt(blk)
            out += bytes(a ^ c for a, c in zip(blk, t))
            t = _gf_mul_x(t)
    return bytes(out)


# ---------------------------------------------------------------- NCA
class NCA:
    def __init__(self, f, off, size, keys, titlekeys):
        self.f, self.off, self.size, self.keys = f, off, size, keys
        f.seek(off)
        self.hdr = xts_decrypt(keys["header_key"], f.read(0xC00))
        h = self.hdr
        if h[0x200:0x204] != b"NCA3":
            raise ValueError(f"bad NCA magic {h[0x200:0x204]!r}")
        self.content_type = h[0x205]
        self.kaek_index = h[0x207]
        gen = max(h[0x206], h[0x220])
        self.gen = gen - 1 if gen > 0 else 0
        self.program_id = struct.unpack_from("<Q", h, 0x210)[0]
        self.rights_id = h[0x230:0x240]
        if any(self.rights_id):
            tk = titlekeys.get(self.rights_id.hex())
            if tk is None:
                raise KeyError(f"no title key for rights id {self.rights_id.hex()}")
            kek = keys[f"titlekek_{self.gen:02x}"]
            self.ctr_key = AES.new(kek, AES.MODE_ECB).decrypt(tk)
        else:
            kak = keys[f"key_area_key_application_{self.gen:02x}"]
            area = AES.new(kak, AES.MODE_ECB).decrypt(h[0x300:0x340])
            self.ctr_key = area[0x20:0x30]

    def section(self, idx):
        start, end = struct.unpack_from("<II", self.hdr, 0x240 + idx * 0x10)
        fsh = self.hdr[0x400 + idx * 0x200:0x600 + idx * 0x200]
        return start * 0x200, end * 0x200, fsh

    def reader(self, idx):
        start, end, fsh = self.section(idx)
        enc = fsh[4]
        ctr_hi = fsh[0x140:0x148][::-1]  # stored LE, used BE

        def read(rel, n):
            abs_off = start + rel
            a0 = abs_off & ~0xF
            pad = abs_off - a0
            self.f.seek(self.off + a0)
            raw = self.f.read((pad + n + 15) & ~0xF)
            if enc == 1:
                dec = raw
            elif enc == 3:
                ctr = Counter.new(64, prefix=ctr_hi, initial_value=a0 >> 4)
                dec = AES.new(self.ctr_key, AES.MODE_CTR, counter=ctr).decrypt(raw)
            else:
                raise NotImplementedError(f"encryption type {enc}")
            return dec[pad:pad + n]

        return read, fsh


def pfs0_offset_in_section(fsh):
    # hash type 2 = HierarchicalSha256: layer 1 (the PFS0 itself) region at 0x40
    if fsh[3] != 2 or fsh[2] != 1:
        raise ValueError("section is not a hashed PFS0")
    return struct.unpack_from("<QQ", fsh, 0x40)


# ---------------------------------------------------------------- NSO
def decompress_nso(blob):
    if blob[:4] != b"NSO0":
        raise ValueError("not an NSO")
    flags = struct.unpack_from("<I", blob, 0xC)[0]
    segs = []
    image_end = 0
    for i, name in enumerate(("text", "rodata", "data")):
        foff, moff, dsize = struct.unpack_from("<III", blob, 0x10 + i * 0x10)
        csize = struct.unpack_from("<I", blob, 0x60 + i * 4)[0]
        raw = blob[foff:foff + csize]
        if flags & (1 << i):
            raw = lz4.block.decompress(raw, uncompressed_size=dsize)
        if len(raw) != dsize:
            raise ValueError(f"{name}: size mismatch {len(raw)} != {dsize}")
        segs.append((name, moff, raw))
        image_end = max(image_end, moff + dsize)
    bss = struct.unpack_from("<I", blob, 0x3C)[0]
    build_id = blob[0x40:0x60].hex()
    img = bytearray(image_end)
    for _, moff, raw in segs:
        img[moff:moff + len(raw)] = raw
    meta = {
        "build_id": build_id,
        "segments": {n: {"offset": m, "size": len(r)} for n, m, r in segs},
        "bss_size": bss,
        "image_size": image_end,
    }
    return bytes(img), meta


# ---------------------------------------------------------------- main
def main():
    nsp_path, keys_path, out_dir = sys.argv[1:4]
    keys = load_keys(keys_path)
    os.makedirs(out_dir, exist_ok=True)
    with open(nsp_path, "rb") as f:
        def fread(o, n):
            f.seek(o)
            return f.read(n)

        files = parse_pfs0(fread, 0)
        print("NSP contents:")
        for n, (o, s) in files.items():
            print(f"  {n:60s} {s:>14,d}")

        titlekeys = {}
        for n, (o, s) in files.items():
            if n.endswith(".tik"):
                tik = fread(o, s)
                # sig type RSA-2048/SHA256 -> ticket data at 0x140
                rid = tik[0x2A0:0x2B0].hex()
                titlekeys[rid] = tik[0x180:0x190]
        print(f"tickets: {len(titlekeys)}")

        program = None
        for n, (o, s) in files.items():
            if n.endswith(".nca") and not n.endswith(".cnmt.nca"):
                nca = NCA(f, o, s, keys, titlekeys)
                print(f"  {n}: type={nca.content_type} gen={nca.gen} pid={nca.program_id:016x}")
                if nca.content_type == 0:
                    program = nca
        if program is None:
            raise SystemExit("no Program NCA found")

        read, fsh = program.reader(0)
        poff, psize = pfs0_offset_in_section(fsh)
        exefs = parse_pfs0(lambda o, n: read(o, n), poff)
        index = {}
        for name, (o, s) in exefs.items():
            blob = read(o, s)
            with open(os.path.join(out_dir, name), "wb") as w:
                w.write(blob)
            if blob[:4] == b"NSO0":
                img, meta = decompress_nso(blob)
                with open(os.path.join(out_dir, name + ".bin"), "wb") as w:
                    w.write(img)
                index[name] = meta
                print(f"  exefs/{name}: NSO image {meta['image_size']:,d} bytes, build {meta['build_id'][:16]}")
            else:
                print(f"  exefs/{name}: {s:,d} bytes")
        with open(os.path.join(out_dir, "modules.json"), "w") as w:
            json.dump(index, w, indent=2)


if __name__ == "__main__":
    main()
