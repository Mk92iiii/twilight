"""find_eh - C++ exception landing pads of a module, for the recompiler.

When a C++ exception is caught (or a frame is cleaned up), the guest unwinder restores the registers of the frame
and jumps to a landing pad in the middle of the function. Recompiled C cannot be entered there, so every call
covered by a call-site entry of the function's LSDA becomes a native resume point (like setjmp sites):
nxrecomp emits `if (RT_EH_PAD(c, pad, func)) goto L_pad;` before the call.

Parses .eh_frame (located through MOD0's eh_frame_hdr) and each FDE's LSDA (.gcc_except_table).
Also writes work/exefs/<module>.fde: "<start> <end>" of every function with an LSDA (its real extent: the analysis
ends a function at its last return, but the landing pads come after it).
Writes work/exefs/<module>.eh: "<call-site start> <call-site end> <landing pad> <function start>" (absolute, hex).
Usage: py -3 -I find_eh.py <exefs_dir> <module>"""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from layout import layout


class Reader:
    def __init__(self, img):
        self.img = img

    def uleb(self, p):
        v = s = 0
        while True:
            b = self.img[p]; p += 1
            v |= (b & 0x7F) << s; s += 7
            if not b & 0x80:
                return v, p

    def sleb(self, p):
        v = s = 0
        while True:
            b = self.img[p]; p += 1
            v |= (b & 0x7F) << s; s += 7
            if not b & 0x80:
                if b & 0x40:
                    v -= 1 << s
                return v, p

    def enc(self, p, e, datarel=0):
        """read a DW_EH_PE-encoded pointer at p; returns (value or None if omitted, next p)"""
        if e == 0xFF:
            return None, p
        fmt = e & 0x0F
        start = p
        if fmt == 0x00: v = struct.unpack_from("<Q", self.img, p)[0]; p += 8
        elif fmt == 0x01: v, p = self.uleb(p)
        elif fmt == 0x02: v = struct.unpack_from("<H", self.img, p)[0]; p += 2
        elif fmt == 0x03: v = struct.unpack_from("<I", self.img, p)[0]; p += 4
        elif fmt == 0x04: v = struct.unpack_from("<Q", self.img, p)[0]; p += 8
        elif fmt == 0x09: v, p = self.sleb(p)
        elif fmt == 0x0A: v = struct.unpack_from("<h", self.img, p)[0]; p += 2
        elif fmt == 0x0B: v = struct.unpack_from("<i", self.img, p)[0]; p += 4
        elif fmt == 0x0C: v = struct.unpack_from("<q", self.img, p)[0]; p += 8
        else: raise ValueError("pointer encoding %#x" % e)
        app = e & 0x70
        if app == 0x10: v += start
        elif app == 0x30: v += datarel
        elif app not in (0x00,):
            raise ValueError("pointer application %#x" % e)
        if e & 0x80:
            v = struct.unpack_from("<Q", self.img, v)[0]
        return v & 0xFFFFFFFFFFFFFFFF, p


def main():
    d, mod = sys.argv[1:3]
    img = open(os.path.join(d, mod + ".bin"), "rb").read()
    base = layout(d)[mod]["base"]
    R = Reader(img)
    mod0 = struct.unpack_from("<I", img, 4)[0]
    out = []
    if img[mod0:mod0 + 4] != b"MOD0":
        print(f"{mod}: no MOD0"); return
    hdr = mod0 + struct.unpack_from("<i", img, mod0 + 0x10)[0]
    hdr_end = mod0 + struct.unpack_from("<i", img, mod0 + 0x14)[0]
    if hdr_end <= hdr or img[hdr] != 1:
        print(f"{mod}: no eh_frame_hdr")
        open(os.path.join(d, mod + ".eh"), "w").close()
        return
    eh_frame, p = R.enc(hdr + 4, img[hdr + 1], datarel=hdr)
    cies = {}
    fdes = []      # (start, end) of the functions that have an LSDA: their landing pads lie inside
    nfde = nlsda = 0
    p = eh_frame
    while p + 4 <= len(img):
        length = struct.unpack_from("<I", img, p)[0]
        if length == 0:
            break
        if length == 0xFFFFFFFF:
            raise ValueError("64-bit eh_frame entries are not expected")
        start, end = p + 4, p + 4 + length
        cie_id = struct.unpack_from("<I", img, start)[0]
        if cie_id == 0:   # CIE
            q = start + 4
            ver = img[q]; q += 1
            aug = img[q:img.index(b"\0", q)].decode(); q += len(aug) + 1
            _, q = R.uleb(q); _, q = R.sleb(q)
            if ver == 1: q += 1
            else: _, q = R.uleb(q)
            fde_enc, lsda_enc = 0, 0xFF
            if aug.startswith("z"):
                _, q = R.uleb(q)
                for ch in aug[1:]:
                    if ch == "L": lsda_enc = img[q]; q += 1
                    elif ch == "R": fde_enc = img[q]; q += 1
                    elif ch == "P": pe = img[q]; q += 1; _, q = R.enc(q, pe)
                    elif ch in "SB": pass
                    else: break
            cies[p] = (fde_enc, lsda_enc, aug)
        else:             # FDE
            cie = cies.get(start - cie_id)
            if cie:
                fde_enc, lsda_enc, aug = cie
                q = start + 4
                pc_begin, q = R.enc(q, fde_enc)
                pc_range, q = R.enc(q, fde_enc & 0x0F)
                nfde += 1
                lsda = None
                if aug.startswith("z"):
                    alen, q = R.uleb(q)
                    if "L" in aug and alen:
                        lsda, _ = R.enc(q, lsda_enc)
                if lsda:
                    fdes.append((pc_begin, pc_begin + pc_range))
                    nlsda += 1
                    try:
                        out.extend(parse_lsda(R, lsda, pc_begin))
                    except (ValueError, IndexError, struct.error) as e:
                        print(f"{mod}: LSDA at {lsda:#x} skipped ({e})")
        p = end
    with open(os.path.join(d, mod + ".eh"), "w") as w:
        for s, e, lp, f in out:
            w.write(f"{base + s:#x} {base + e:#x} {base + lp:#x} {base + f:#x}\n")
    with open(os.path.join(d, mod + ".fde"), "w") as w:
        for s0, e0 in fdes:
            w.write(f"{base + s0:#x} {base + e0:#x}\n")
    print(f"{mod}: {nfde} FDEs, {nlsda} with an LSDA, {len(out)} call sites with a landing pad")


def parse_lsda(R, p, func):
    img = R.img
    lp_enc = img[p]; p += 1
    lpstart = func
    if lp_enc != 0xFF:
        lpstart, p = R.enc(p, lp_enc)
    tt_enc = img[p]; p += 1
    if tt_enc != 0xFF:
        _, p = R.uleb(p)
    cs_enc = img[p]; p += 1
    cs_len, p = R.uleb(p)
    end = p + cs_len
    res = []
    while p < end:
        s, p = R.enc(p, cs_enc)
        n, p = R.enc(p, cs_enc)
        lp, p = R.enc(p, cs_enc)
        _, p = R.uleb(p)
        if lp:
            res.append((func + s, func + s + n, lpstart + lp, func))
    return res


if __name__ == "__main__":
    main()
