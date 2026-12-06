"""arc_font_scan - list the font files stored in the game's data.arc (bitmap BFFNT, BFTTF/BFOTF, TTF/OTF), straight
from the NSP. Like arc_nro_scan it does not depend on the ARC table format: it checks the first bytes of every zstd
frame and every raw header found in the decrypted archive.

Output (stdout and <out>): "<arc offset> <compressed:0|1> <kind> <first 32 bytes hex>"
Usage: py -3 -I arc_font_scan.py <game.nsp> <prod.keys> <out.txt>"""
import os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zstandard
from arc_nro_scan import open_romfs, romfs_find, ZSTD_MAGIC, CHUNK

BFTTF_KEY = 0x49621806


def kind_of(h):
    if len(h) < 8:
        return None
    if h[:4] == b"FFNT": return "bffnt"
    if h[:4] in (b"\x00\x01\x00\x00", b"OTTO", b"true", b"ttcf"):
        n = struct.unpack_from(">H", h, 4)[0]
        return "sfnt" if 4 <= n <= 64 else None
    # obfuscated sfnt (BFTTF/BFOTF style): 8-byte header (magic ^ key, size ^ key) then the font XORed with key.
    # The key is whatever turns word 2 into an sfnt version; it must also give a plausible size and table count.
    if len(h) >= 16:
        for fmt in ("<I", ">I"):
            w = struct.unpack_from(fmt[0] + "4I", h, 0)
            for ver in (0x00010000, 0x4F54544F):
                key = w[2] ^ ver
                if key == 0: continue
                size, ntab = w[1] ^ key, (w[3] ^ key) >> 16
                if 0x1000 < size < (64 << 20) and 4 <= ntab <= 40:
                    return f"bfttf{fmt} key={key:08x} size={size} magic={w[0] ^ key:08x}"
    return None


def main():
    nsp, keyfile, out = sys.argv[1:4]
    read = open_romfs(nsp, keyfile)
    arc_off, arc_size = romfs_find(read, "data.arc")
    dctx = zstandard.ZstdDecompressor()
    res, t0, pos = [], time.time(), 0
    w = open(out, "w")

    def read_arc(p, n):
        n = min(n, arc_size - p)
        return read(arc_off + p, n) if n > 0 else b""

    def note(p, comp, k, h):
        line = f"{p:#x} {comp} {k} {h[:32].hex()}"
        res.append(line); print(line, flush=True); w.write(line + "\n"); w.flush()

    while pos < arc_size:
        buf = read_arc(pos, CHUNK + 0x100)
        i = buf.find(ZSTD_MAGIC)
        while 0 <= i < CHUNK:
            try:
                src = buf[i:i + 4096] if i + 4096 <= len(buf) else read_arc(pos + i, 4096)
                head = dctx.decompressobj().decompress(src)[:64]
            except zstandard.ZstdError:
                head = b""
            k = kind_of(head)
            if k: note(pos + i, 1, k, head)
            i = buf.find(ZSTD_MAGIC, i + 1)
        for magic in (b"FFNT",):
            i = buf.find(magic)
            while 0 <= i < CHUNK:
                note(pos + i, 0, "bffnt", buf[i:i + 64])
                i = buf.find(magic, i + 1)
        pos += CHUNK
        print(f"[{pos / arc_size * 100:5.1f}%] {len(res)} fonts, {time.time() - t0:.0f}s", flush=True)
    w.close()


if __name__ == "__main__":
    main()
