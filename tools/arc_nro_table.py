"""arc_nro_table - like arc_nro_scan below, but writes only a table (name, module id, arc offset, size) to the
last argument (a file), no images. Usage: py -3 -I arc_nro_table.py <romfs.cfg> - <out_file>

arc_nro_scan - find every NRO module stored in the game's data.arc, straight from the NSP (nothing extracted to disk
except the modules themselves).

data.arc stores most files as individual zstd frames, some uncompressed. Instead of depending on the ARC table format
this streams the decrypted archive and checks every zstd frame (magic 28 B5 2F FD) and every raw "NRO0" header:
a module is a frame whose output starts with an NRO header. Each module is written as <out_dir>/<module id>.nro,
the module id being the 32-byte build id at NRO offset 0x40 (the key the runtime uses for load slots).

Usage: py -3 -I arc_nro_scan.py <game.nsp> <prod.keys> <out_dir>
       py -3 -I arc_nro_scan.py <romfs.cfg> - <out_dir>     (RomFS as the runtime sees it, e.g. v13/work/romfs.cfg)"""
import os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zstandard
from nxextract import load_keys, parse_pfs0, NCA

ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
CHUNK = 64 << 20
MAX_NRO = 256 << 20


def open_romfs(nsp, keyfile):
    keys = load_keys(keyfile)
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
            if nca.content_type != 0:
                continue
            for i in range(4):
                st, en, fsh = nca.section(i)
                if en and fsh[2] == 0 and fsh[3] == 3:
                    lvl5 = struct.unpack_from("<Q", fsh, 8 + 0x10 + 5 * 0x18)[0]
                    sec_read, _ = nca.reader(i)
                    return (lambda base: (lambda off, n: sec_read(base + off, n)))(lvl5)
    sys.exit("no RomFS in this NSP")


def romfs_find(read, wanted):
    hdr = read(0, 0x50)
    (hsize, dh_off, dh_size, dm_off, dm_size, fh_off, fh_size, fm_off, fm_size, data_off) = struct.unpack_from("<10Q", hdr)
    filemeta = read(fm_off, fm_size)
    off = 0
    while off < len(filemeta):
        parent, sib, doff, size, hnext, nlen = struct.unpack_from("<IIQQII", filemeta, off)
        name = filemeta[off + 0x20: off + 0x20 + nlen].decode("utf-8", "replace")
        if name == wanted:
            return data_off + doff, size
        off += 0x20 + ((nlen + 3) & ~3)
    sys.exit(f"{wanted} not found in RomFS")


def nro_size(head):
    if len(head) < 0x60 or head[0x10:0x14] != b"NRO0":
        return 0
    size = struct.unpack_from("<I", head, 0x18)[0]
    return size if 0x100 <= size <= MAX_NRO else 0


def main():
    nsp, keyfile, out_dir = sys.argv[1:4]
    if nsp.endswith(".cfg"):                  # a runtime RomFS cfg (e.g. an update's patched RomFS), keys unused
        from romfs_patch_cfg import reader_from_cfg
        read = reader_from_cfg(nsp)
    else:
        read = open_romfs(nsp, keyfile)
    arc_off, arc_size = romfs_find(read, "data.arc")
    print(f"data.arc: {arc_size / 2**30:.2f} GiB", flush=True)
    dctx = zstandard.ZstdDecompressor()
    found, frames, t0 = {}, 0, time.time()

    import re
    table = open(out_dir, "w")
    def save(img, where):
        mid = img[0x40:0x60].hex()
        if (mid, where) in found:
            return
        found[(mid, where)] = 1
        m = re.search(rb"[a-z0-9_]+\.nrs", img)
        table.write(f"{m.group().decode() if m else '?'} {mid} {where:#x} {len(img)}\n"); table.flush()

    def read_arc(pos, n):
        n = min(n, arc_size - pos)
        return read(arc_off + pos, n) if n > 0 else b""

    pos = 0
    while pos < arc_size:
        buf = read_arc(pos, CHUNK + 0x100)
        # zstd frames
        i = buf.find(ZSTD_MAGIC)
        while 0 <= i < CHUNK:
            frames += 1
            try:
                src_head = buf[i:i + (256 << 10)]
                if len(src_head) < (256 << 10):          # frame near the end of the chunk: read it whole
                    src_head = read_arc(pos + i, 256 << 10)
                head = dctx.decompressobj().decompress(src_head)
            except zstandard.ZstdError:
                head = b""
            size = nro_size(head)
            if size:
                src, out = pos + i, bytearray()
                d = dctx.decompressobj()
                while len(out) < size and not d.eof:
                    data = read_arc(src, 8 << 20)
                    if not data:
                        break
                    out += d.decompress(data); src += len(data)
                if len(out) >= size:
                    save(bytes(out[:size]), pos + i)
            i = buf.find(ZSTD_MAGIC, i + 1)
        # uncompressed modules
        i = buf.find(b"NRO0")
        while 0 <= i < CHUNK:
            if i >= 0x10:
                size = nro_size(buf[i - 0x10:i + 0x50] if i + 0x50 <= len(buf) else read_arc(pos + i - 0x10, 0x60))
                if size:
                    save(read_arc(pos + i - 0x10, size), pos + i - 0x10)
            i = buf.find(b"NRO0", i + 1)
        pos += CHUNK
        el = time.time() - t0
        print(f"[{pos / arc_size * 100:5.1f}%] {pos >> 30} GiB, {frames} zstd frames, {len(found)} NROs, {el:.0f}s", flush=True)
    print(f"done: {len(found)} NRO modules in {out_dir}")


if __name__ == "__main__":
    main()
