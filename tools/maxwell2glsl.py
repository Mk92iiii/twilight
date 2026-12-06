"""maxwell2glsl.py - static recompiler for Maxwell (Tegra X1, SM53) shader programs -> Vulkan GLSL 450.

Input: a captured program (work/shaders/<hash>.s<stage>.bin): 0x50-byte shader program header (SPH) + code
(groups of 4 x 64-bit words: 1 scheduling word + 3 instructions).
Output: <hash>.<stage>.glsl + <hash>.json (resources: constant buffers, textures, inputs/outputs) that the runtime
uses to build descriptor sets and vertex input state. glslang compiles the GLSL to SPIR-V (tools/build_shaders.sh).

Model: registers are uint variables (r0..r254, RZ reads 0), predicates are bools (P7 = true), floats via bit casts.
Control flow: straight-line when the program has no branches, otherwise a pc dispatch loop over basic blocks.
SSY/SYNC and PBK/BRK/PCNT/CONT are resolved statically (target stack propagated along the control-flow graph).

Resource layout (descriptor set = 0 for vertex, 1 for fragment, 2+ for other stages):
    binding 0..17   constant buffer slot n  (std140 uvec4 array, 64 KB)
    binding 32+k    combined image sampler k (k-th distinct texture handle used; json lists handle + type)
"""
import sys, os, struct, json, re

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import maxwell_isa as M

RZ = 255
PT = 7
STAGE_NAMES = {0: "vertex_a", 1: "vertex", 2: "tess_ctrl", 3: "tess_eval", 4: "geometry", 5: "fragment"}


class Unsupported(Exception):
    pass


def g(F, *names, default=None):
    """first existing field among names (decoder structs name some fields differently per form)"""
    for n in names:
        try:
            return getattr(F, n)
        except AttributeError:
            pass
    return default


def f32(bits):
    return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]


def glsl_float(bits):
    """exact float literal from bits"""
    bits &= 0xFFFFFFFF
    return "uintBitsToFloat(0x%08xu)" % bits


class Translator:
    def __init__(self, data, stage_hint=None, lmem_bytes=0):
        self.data = data
        # compute programs (capture .s6) have no shader program header: the code starts at byte 0
        self.compute = stage_hint == 6
        hdr = (0,) * 20 if self.compute else struct.unpack_from("<20I", data, 0)
        self.hdr = hdr
        self.stage = (hdr[0] >> 10) & 0xF
        if self.stage == 0:
            self.stage = 1
        if stage_hint is not None and stage_hint == 5:
            self.stage = 5
        if self.compute:
            self.stage = 6
        self.lmem_bytes = lmem_bytes   # compute: local memory per thread, from the QMD (0 = unknown)
        self.uses_lmem = False
        self.code = data if self.compute else data[0x50:]
        self.ninst = len(self.code) // 8
        # PS header
        self.imap = []
        for i in range(32):
            b = (hdr[6 + (i >> 2)] >> ((i & 3) * 8)) & 0xFF
            self.imap.append([(b >> (2 * c)) & 3 for c in range(4)])
        self.omap_targets = hdr[18]
        self.omap_depth = bool(hdr[19] & 2)
        self.kills = bool(hdr[0] & (1 << 15))
        # usage
        self.regs = set()
        self.preds = set()
        self.cbufs = {}            # slot -> max byte offset
        self.textures = []         # [(handle, glsl type)]
        self.in_attrs = {}         # generic index -> set(components)
        self.frag_scratch = set()  # fragment shader: generic attributes it writes (used as scratch storage)
        self.out_attrs = {}
        self.builtins_used = set()
        self.unsupported = {}
        self.lines = []
        self.uses_cc = False
        self.gtag = {}             # register -> c0 byte offset of the storage descriptor its value was based on
        self.sbufs = {}            # c0 descriptor offset -> {"index": k, "written": bool}

    # ------------------------------------------------------------------ helpers
    def word(self, idx):
        return struct.unpack_from("<Q", self.code, idx * 8)[0]

    def R(self, r):
        if r == RZ:
            return "0u"
        self.regs.add(r)
        return "r%d" % r

    def Rf(self, r):
        if r == RZ:
            return "0.0"
        return "uintBitsToFloat(%s)" % self.R(r)

    def setR(self, r, expr):
        if r == RZ:
            return "/* write to RZ */"
        self.regs.add(r)
        return "r%d = %s;" % (r, expr)

    def setRf(self, r, expr):
        return self.setR(r, "floatBitsToUint(%s)" % expr)

    def P(self, p, inv=False):
        if p == PT:
            e = "true"
        else:
            self.preds.add(p)
            e = "p%d" % p
        return ("!" + e) if inv else e

    def setP(self, p, expr):
        if p == PT:
            return ""
        self.preds.add(p)
        return "p%d = %s;" % (p, expr)

    def is_sb_desc(self, off):
        """c0 offset of a storage buffer descriptor {u64 address, u32 size}: c0[0x110 + 16k] for graphics stages,
        c0[0x310 + 16k] for compute (NVN driver layout, as the runtime's gpu.c/vk.c read them)."""
        base = 0x310 if self.compute else 0x110
        return base <= off < base + 0x100 and (off - base) % 16 == 0

    def cbuf(self, slot, off_bytes, as_float):
        self.cbufs[slot] = max(self.cbufs.get(slot, 0), off_bytes + 4)
        e = "cb%d[%d][%d]" % (slot, off_bytes >> 4, (off_bytes >> 2) & 3)
        return "uintBitsToFloat(%s)" % e if as_float else e

    def cbuf_dyn(self, slot, base_expr, imm):
        """dynamically indexed constant buffer word (byte address = base_expr + imm)"""
        self.cbufs[slot] = 0x10000
        a = "(%s + %du)" % (base_expr, imm & 0xFFFFFFFF)
        return "cb%d[min(%s >> 4, 4095u)][(%s >> 2) & 3u]" % (slot, a, a)

    @staticmethod
    def absneg(e, ab, ng):
        if ab:
            e = "abs(%s)" % e
        if ng:
            e = "(-%s)" % e
        return e

    def texture(self, handle, gltype):
        key = (handle, gltype)
        if key not in self.textures:
            self.textures.append(key)
        return "tex%d" % self.textures.index(key)

    # float operand B of the R / C / I / 32I forms
    def srcB_f(self, name, F):
        if name.endswith("R"):
            return self.Rf(F.SrcB)
        if name.endswith("C"):
            return self.cbuf(F.CbufSlot, F.CbufOffset * 4, True)
        if name.endswith("I"):
            return glsl_float((F.Imm20 & 0xFFFFF) << 12)
        raise Unsupported(name)

    def srcB_u(self, name, F):
        if name.endswith("R"):
            return self.R(F.SrcB)
        if name.endswith("C"):
            return self.cbuf(F.CbufSlot, F.CbufOffset * 4, False)
        if name.endswith("I"):
            v = F.Imm20 & 0xFFFFF
            if v & 0x80000:
                v -= 0x100000
            return "%du" % (v & 0xFFFFFFFF)
        raise Unsupported(name)

    # attribute address -> GLSL lvalue/rvalue (component granularity)
    def attr(self, addr, out):
        stage = self.stage
        if 0x80 <= addr < 0x280:
            i, c = (addr - 0x80) >> 4, (addr >> 2) & 3
            if out and stage == 5:     # a fragment shader writing an attribute: local copy of the input
                self.frag_scratch.add(i)
                return "i_attr%d.%s" % (i, "xyzw"[c]), True
            d = self.out_attrs if out else self.in_attrs
            d.setdefault(i, set()).add(c)
            name = ("o_attr%d" if out else "i_attr%d") % i
            return "%s.%s" % (name, "xyzw"[c]), True
        if 0x70 <= addr < 0x80:
            c = (addr >> 2) & 3
            if stage == 5:              # local copy: some fragment shaders also write it (scratch storage)
                self.builtins_used.add("fragpos")
                return "f_pos.%s" % "xyzw"[c], True
            return "gl_Position.%s" % "xyzw"[c], True
        if addr == 0x6C:
            self.builtins_used.add("pointsize")
            return "gl_PointSize", True
        if addr == 0x64:
            return ("gl_Layer" if out or stage == 5 else "0"), False
        if addr == 0x68:
            return ("gl_ViewportIndex" if out or stage == 5 else "0"), False
        if addr == 0x60:
            return "gl_PrimitiveID", False
        if 0x2C0 <= addr < 0x2E0:
            self.builtins_used.add("clip%d" % ((addr - 0x2C0) >> 2))
            return "gl_ClipDistance[%d]" % ((addr - 0x2C0) >> 2), True
        if addr == 0x2F8:
            return "gl_InstanceIndex", False
        if addr == 0x2FC:
            return "gl_VertexIndex", False
        if addr == 0x3FC:
            return "(gl_FrontFacing ? 0xFFFFFFFFu : 0u)", "u"
        if 0x280 <= addr < 0x2C0 or 0x300 <= addr < 0x3A0:
            return ("_dummy" if out else "0.0"), True       # legacy colours / fixed-function texcoords: unused by NVN
        raise Unsupported("attribute %#x" % addr)

    def attr_read(self, addr):
        e, isf = self.attr(addr, False)
        if isf == "u":
            return e
        return "floatBitsToUint(%s)" % e if isf else "uint(%s)" % e

    def attr_write(self, addr, val_u):
        e, isf = self.attr(addr, True)
        if e == "_dummy":
            return ""
        if isf:
            return "%s = uintBitsToFloat(%s);" % (e, val_u)
        return "%s = int(%s);" % (e, val_u)

    # ------------------------------------------------------------------ half helpers
    def half_src(self, src_u, swz, neg=False, ab=False, raw_f32=False):
        """-> (h0 expr, h1 expr) as float expressions"""
        if swz == 0:
            a = ["unpackHalf2x16(%s).x" % src_u, "unpackHalf2x16(%s).y" % src_u]
        elif swz == 1:
            a = ["uintBitsToFloat(%s)" % src_u] * 2
        elif swz == 2:
            a = ["unpackHalf2x16(%s).x" % src_u] * 2
        else:
            a = ["unpackHalf2x16(%s).y" % src_u] * 2
        return [self.absneg(x, ab, neg) for x in a]

    @staticmethod
    def half_imm(h0, h1):
        def h(v):
            v = (v << 6) & 0xFFFF
            return "unpackHalf2x16(%du).x" % v
        return [h(h0), h(h1)]

    def half_dest(self, d, ofmt, r0, r1, sat):
        if sat:
            r0, r1 = "clamp(%s, 0.0, 1.0)" % r0, "clamp(%s, 0.0, 1.0)" % r1
        if ofmt == 0:
            return self.setR(d, "packHalf2x16(vec2(%s, %s))" % (r0, r1))
        if ofmt == 1:
            return self.setRf(d, r0)
        if ofmt == 2:
            return self.setR(d, "packHalf2x16(vec2(%s, unpackHalf2x16(%s).y))" % (r0, self.R(d)))
        return self.setR(d, "packHalf2x16(vec2(unpackHalf2x16(%s).x, %s))" % (self.R(d), r1))

    # ------------------------------------------------------------------ comparisons
    FCMP = {0: "false", 1: "{a} < {b}", 2: "{a} == {b}", 3: "{a} <= {b}", 4: "{a} > {b}", 5: "({a} != {b} && !isnan({a}) && !isnan({b}))",
            6: "{a} >= {b}", 7: "(!isnan({a}) && !isnan({b}))", 8: "(isnan({a}) || isnan({b}))", 9: "!({a} >= {b})",
            10: "!({a} != {b} && !isnan({a}) && !isnan({b}))", 11: "!({a} > {b})", 12: "!({a} <= {b})", 13: "{a} != {b}",
            14: "!({a} < {b})", 15: "true"}

    def fcmp(self, op, a, b):
        return "(" + self.FCMP[op].format(a="(%s)" % a, b="(%s)" % b) + ")"

    @staticmethod
    def bop(op, a, b):
        return "(%s %s %s)" % (a, ["&&", "||", "^^"][op] if op < 3 else "&&", b)

    ICMP = {0: "false", 1: "<", 2: "==", 3: "<=", 4: ">", 5: "!=", 6: ">=", 7: "true"}

    def icmp(self, op, a, b, signed):
        if op in (0, 7):
            return "false" if op == 0 else "true"
        if signed:
            a, b = "int(%s)" % a, "int(%s)" % b
        return "(%s %s %s)" % (a, self.ICMP[op], b)

    # ------------------------------------------------------------------ instruction emission
    def emit_inst(self, pc, name, F, ctx):
        """returns list of GLSL statements (without predicate guard); control flow handled by caller"""
        n = name
        S = []
        if self.compute and n in ("Bar", "Lds", "Sts", "Atoms", "Atom", "Red", "Shfl", "Vote"):
            # workgroup sync / shared memory / atomics / warp ops: not implemented for compute yet (no silent no-op)
            raise Unsupported("compute %s" % n)
        if n in ("Depbar", "Nop", "Votevtg", "Membar", "Bar", "Sync", "Cctl", "Cctll", "Ssy", "Pbk", "Pcnt"):
            return S
        if self.compute and n in ("Ldl", "Stl"):
            return self.local_mem(n, F)
        if n in ("MovR", "MovC", "MovI"):
            src = {"MovR": lambda: self.R(F.SrcA), "MovC": lambda: self.cbuf(F.CbufSlot, F.CbufOffset * 4, False),
                   "MovI": lambda: "%du" % (F.Imm20 & 0xFFFFF | (0xFFF00000 if F.Imm20 & 0x80000 else 0))}[n]()
            S.append(self.setR(F.Dest, src))
            if self.compute:   # a copied storage address keeps its descriptor tag
                if n == "MovR" and F.SrcA in self.gtag: self.gtag[F.Dest] = self.gtag[F.SrcA]
                else: self.gtag.pop(F.Dest, None)
        elif n == "Mov32i":
            S.append(self.setR(F.Dest, "0x%08xu" % (F.Imm32 & 0xFFFFFFFF)))
        elif n == "S2r":
            sreg = F.SReg
            if self.compute and sreg in (32, 33, 34, 35, 37, 38, 39, 40):
                # SReg (maxwell_isa): 32 TId packed, 33-35 TIdX/Y/Z, 37-39 CtaIdX/Y/Z, 40 Ntid packed
                cval = {33: "gl_LocalInvocationID.x", 34: "gl_LocalInvocationID.y", 35: "gl_LocalInvocationID.z",
                        37: "gl_WorkGroupID.x", 38: "gl_WorkGroupID.y", 39: "gl_WorkGroupID.z",
                        32: "(gl_LocalInvocationID.x | (gl_LocalInvocationID.y << 16) | (gl_LocalInvocationID.z << 26))",
                        40: "(gl_WorkGroupSize.x | (gl_WorkGroupSize.y << 16) | (gl_WorkGroupSize.z << 26))"}[sreg]
                S.append(self.setR(F.Dest, "uint(%s)" % cval))
                return S
            val = {30: "floatBitsToUint(1.0)", 31: "floatBitsToUint(1.0)", 0: "0u", 18: "floatBitsToUint(1.0)", 19: "0u",
                   29: "0u", 80: "0u", 81: "0u", 1: "0u"}.get(sreg)
            if sreg == 80:
                val = "uint(gl_SubgroupInvocationID)" if False else "0u"
            if val is None:
                val = "0u"
                self.unsupported["S2R sreg %d" % sreg] = self.unsupported.get("S2R sreg %d" % sreg, 0) + 1
            S.append(self.setR(F.Dest, val))
        # ---------------- float arithmetic
        elif n in ("FaddR", "FaddC", "FaddI"):
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            b = self.absneg(self.srcB_f(n, F), F.AbsB, F.NegB)
            e = "(%s + %s)" % (a, b)
            if F.Sat: e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n == "Fadd32i":
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            e = "(%s + %s)" % (a, self.absneg(glsl_float(F.Imm32), F.AbsB, F.NegB))
            if g(F, "Sat", default=False): e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n in ("FmulR", "FmulC", "FmulI", "Fmul32i"):
            b = glsl_float(F.Imm32) if n == "Fmul32i" else self.srcB_f(n, F)
            e = "(%s * %s)" % (self.Rf(F.SrcA), b)
            if n != "Fmul32i":
                sc = F.Scale
                mul = {0: None, 1: "0.5", 2: "0.25", 3: "0.125", 4: "8.0", 5: "4.0", 6: "2.0"}.get(sc)
                if mul: e = "(%s * %s)" % (e, mul)
                if F.NegA: e = "(-%s)" % e
            if F.Sat: e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n in ("FfmaR", "FfmaC", "FfmaI", "FfmaRc"):
            a = self.Rf(F.SrcA)
            if n == "FfmaR": b, c = self.Rf(F.SrcB), self.Rf(F.SrcC)
            elif n == "FfmaC": b, c = self.cbuf(F.CbufSlot, F.CbufOffset * 4, True), self.Rf(F.SrcC)
            elif n == "FfmaI": b, c = glsl_float((F.Imm20 & 0xFFFFF) << 12), self.Rf(F.SrcC)
            else: b, c = self.Rf(F.SrcC), self.cbuf(F.CbufSlot, F.CbufOffset * 4, True)
            if F.NegA: b = "(-%s)" % b
            if F.NegC: c = "(-%s)" % c
            e = "fma(%s, %s, %s)" % (a, b, c)
            if F.Sat: e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n == "Ffma32i":
            e = "fma(%s, %s, %s)" % (self.Rf(F.SrcA), glsl_float(F.Imm32), self.absneg(self.Rf(F.Dest), False, F.NegC))
            if F.Sat: e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n in ("FmnmxR", "FmnmxC", "FmnmxI"):
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            b = self.absneg(self.srcB_f(n, F), F.AbsB, F.NegB)
            p = self.P(F.SrcPred, F.SrcPredInv)
            S.append(self.setRf(F.Dest, "(%s ? min(%s, %s) : max(%s, %s))" % (p, a, b, a, b)))
        elif n == "Mufu":
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            fn = {0: "cos({})", 1: "sin({})", 2: "exp2({})", 3: "log2({})", 4: "(1.0 / {})", 5: "inversesqrt({})",
                  8: "sqrt({})"}.get(F.MufuOp)
            if fn is None: raise Unsupported("MUFU op %d" % F.MufuOp)
            e = fn.format(a)
            if F.Sat: e = "clamp(%s, 0.0, 1.0)" % e
            S.append(self.setRf(F.Dest, e))
        elif n in ("RroR", "RroC", "RroI"):
            b = self.absneg(self.srcB_f(n, F), F.AbsB, F.NegB)
            S.append(self.setRf(F.Dest, b))        # range reduction is not needed by the host MUFU
        elif n in ("FsetpR", "FsetpC", "FsetpI"):
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            b = self.absneg(self.srcB_f(n, F), F.AbsB, F.NegB)
            c = self.fcmp(F.FComp, a, b)
            p = self.P(F.SrcPred, F.SrcPredInv)
            S.append("{ bool c_ = %s;" % c)
            S.append(self.setP(F.DestPred, self.bop(F.Bop, "c_", p)))
            S.append(self.setP(F.DestPredInv, self.bop(F.Bop, "!c_", p)) + " }")
        elif n in ("FsetR", "FsetC", "FsetI"):
            a = self.absneg(self.Rf(F.SrcA), F.AbsA, F.NegA)
            b = self.absneg(self.srcB_f(n, F), F.AbsB, F.NegB)
            c = self.bop(F.Bop, self.fcmp(F.FComp, a, b), self.P(F.SrcPred, F.SrcPredInv))
            S.append(self.setR(F.Dest, "(%s ? %s : 0u)" % (c, "floatBitsToUint(1.0)" if F.BVal else "0xFFFFFFFFu")))
        # ---------------- conversions
        elif n in ("F2fR", "F2fC", "F2fI"):
            src_fmt, dst_fmt = F.SrcFmt, F.DstFmt     # 1 = F16, 2 = F32, 3 = F64
            b = self.srcB_u(n, F) if not n.endswith("I") else "floatBitsToUint(%s)" % self.srcB_f(n, F)
            if src_fmt == 1:
                v = "unpackHalf2x16(%s).%s" % (b, "y" if F.Sh else "x")
            elif src_fmt == 2:
                v = "uintBitsToFloat(%s)" % b
            else:
                raise Unsupported("F2F f64")
            v = self.absneg(v, F.AbsB, F.NegB)
            rm = F.RoundMode    # IntegerRound: 0 pass, 1 round(even), 3? floor 4 ceil 5 trunc (Ryujinx: Pass=0, Round=1, Floor=4, Ceil=5, Trunc=6? )
            rmn = M.enum_name("F2fR", "RoundMode", rm)
            if src_fmt == dst_fmt or True:
                v = {"Pass": v, "Round": "roundEven(%s)" % v, "Floor": "floor(%s)" % v, "Ceil": "ceil(%s)" % v,
                     "Trunc": "trunc(%s)" % v}.get(rmn, v)
            if F.Sat: v = "clamp(%s, 0.0, 1.0)" % v
            if dst_fmt == 1:
                S.append(self.setR(F.Dest, "packHalf2x16(vec2(%s, 0.0))" % v))
            elif dst_fmt == 2:
                S.append(self.setRf(F.Dest, v))
            else:
                raise Unsupported("F2F f64")
        elif n in ("F2iR", "F2iC", "F2iI"):
            b = self.srcB_u(n, F) if not n.endswith("I") else "floatBitsToUint(%s)" % self.srcB_f(n, F)
            if F.SrcFmt == 1:
                v = "unpackHalf2x16(%s).%s" % (b, "y" if F.Sh else "x")
            else:
                v = "uintBitsToFloat(%s)" % b
            v = self.absneg(v, F.AbsB, F.NegB)
            rmn = M.enum_name("F2iR", "RoundMode", F.RoundMode)
            v = {"Round": "roundEven(%s)" % v, "Floor": "floor(%s)" % v, "Ceil": "ceil(%s)" % v, "Trunc": "trunc(%s)" % v}.get(rmn, "roundEven(%s)" % v)
            dfmt = M.enum_name("F2iR", "IDstFmt", F.IDstFmt)
            if dfmt in ("S32", "S16", "S8", "S64"):
                lo, hi = {"S32": (-2147483648.0, 2147483520.0), "S16": (-32768.0, 32767.0), "S8": (-128.0, 127.0)}.get(dfmt, (-2147483648.0, 2147483520.0))
                S.append(self.setR(F.Dest, "uint(int(clamp(%s, %r, %r)))" % (v, lo, hi)))
            else:
                hi = {"U32": 4294967040.0, "U16": 65535.0, "U8": 255.0}.get(dfmt, 4294967040.0)
                S.append(self.setR(F.Dest, "uint(clamp(%s, 0.0, %r))" % (v, hi)))
        elif n in ("I2fR", "I2fC", "I2fI"):
            b = self.srcB_u(n, F)
            sfmt = M.enum_name("I2fR", "ISrcFmt", F.ISrcFmt)
            sel = F.ByteSel
            signed = sfmt.startswith("S")
            size = {"U8": 8, "S8": 8, "U16": 16, "S16": 16, "U32": 32, "S32": 32, "U64": 32, "S64": 32}[sfmt]
            if size < 32:
                shift = sel * 8
                if signed:
                    v = "float(bitfieldExtract(int(%s), %d, %d))" % (b, shift, size)
                else:
                    v = "float(bitfieldExtract(%s, %d, %d))" % (b, shift, size)
            else:
                v = "float(int(%s))" % b if signed else "float(%s)" % b
            v = self.absneg(v, F.AbsB, F.NegB)
            if F.DstFmt == 1:
                S.append(self.setR(F.Dest, "packHalf2x16(vec2(%s, 0.0))" % v))
            else:
                S.append(self.setRf(F.Dest, v))
        # ---------------- integer / bit ops
        elif n in ("BfiR", "BfiC", "BfiI", "BfiRc"):
            if n == "BfiRc":
                b, c = self.R(F.SrcC), self.cbuf(F.CbufSlot, F.CbufOffset * 4, False)
            else:
                b, c = self.srcB_u(n, F), self.R(F.SrcC)
            S.append(self.setR(F.Dest, "bitfieldInsert(%s, %s, int(%s & 0xFFu), int((%s >> 8) & 0xFFu))" % (c, self.R(F.SrcA), b, b)))
        elif n in ("BfeR", "BfeC", "BfeI"):
            b = self.srcB_u(n, F)
            a = self.R(F.SrcA)
            if F.Brev: a = "bitfieldReverse(%s)" % a
            if F.Signed:
                S.append(self.setR(F.Dest, "uint(bitfieldExtract(int(%s), int(%s & 0xFFu), int((%s >> 8) & 0xFFu)))" % (a, b, b)))
            else:
                S.append(self.setR(F.Dest, "bitfieldExtract(%s, int(%s & 0xFFu), int((%s >> 8) & 0xFFu))" % (a, b, b)))
        elif n in ("IaddR", "IaddC", "IaddI"):
            a, b = self.R(F.SrcA), self.srcB_u(n, F)
            avg = g(F, "AvgMode", default=0)
            if avg == 2: a = "(0u - %s)" % a
            if avg == 1: b = "(0u - %s)" % b
            if F.WriteCC or F.X:
                self.uses_cc = True
                cin = "cc_c" if F.X else "0u"
                S.append("{ uint c1_, c2_; uint s_ = uaddCarry(%s, %s, c1_); s_ = uaddCarry(s_, %s, c2_); %s%s }" % (
                    a, b, cin, ("cc_c = c1_ | c2_; " if F.WriteCC else ""), self.setR(F.Dest, "s_")))
            else:
                e = "(%s + %s)" % (a, b)
                if avg == 3: e = "(%s + 1u)" % e
                S.append(self.setR(F.Dest, e))
            # storage-buffer address tracking: Rd = Ra + c0[0x110 + 16k] (low word of a 64-bit pointer)
            if n == "IaddC" and F.CbufSlot == 0 and self.is_sb_desc(F.CbufOffset * 4):
                self.gtag[F.Dest] = F.CbufOffset * 4
            else:
                self.gtag.pop(F.Dest, None)
        elif n == "Iadd32i":
            a = self.R(F.SrcA)
            avg = g(F, "AvgMode", default=0)
            if avg == 2: a = "(0u - %s)" % a
            if F.WriteCC or F.X:
                self.uses_cc = True
                cin = "cc_c" if F.X else "0u"
                S.append("{ uint c1_, c2_; uint s_ = uaddCarry(%s, 0x%08xu, c1_); s_ = uaddCarry(s_, %s, c2_); %s%s }" % (
                    a, F.Imm32 & 0xFFFFFFFF, cin, ("cc_c = c1_ | c2_; " if F.WriteCC else ""), self.setR(F.Dest, "s_")))
            else:
                e = "(%s + 0x%08xu)" % (a, F.Imm32 & 0xFFFFFFFF)
                if avg == 3: e = "(%s + 1u)" % e
                S.append(self.setR(F.Dest, e))
            self.gtag.pop(F.Dest, None)
        elif n in ("Iadd3R", "Iadd3C", "Iadd3I"):
            a, b, c = self.R(F.SrcA), self.srcB_u(n, F), self.R(F.SrcC)
            if F.NegA: a = "(0u - %s)" % a
            if F.NegB: b = "(0u - %s)" % b
            if F.NegC: c = "(0u - %s)" % c
            S.append(self.setR(F.Dest, "(%s + %s + %s)" % (a, b, c)))
        elif n in ("IscaddR", "IscaddC", "IscaddI"):
            a, b = self.R(F.SrcA), self.srcB_u(n, F)
            avg = g(F, "AvgMode", default=0)
            if avg == 2: a = "(0u - %s)" % a
            if avg == 1: b = "(0u - %s)" % b
            e = "((%s << %du) + %s)" % (a, F.Imm5, b)
            if avg == 3: e = "(%s + 1u)" % e
            if self.compute and g(F, "WriteCC", default=False):
                # compute only (graphics output unchanged for now): ISCADD.CC sets the carry used by IADD.X
                self.uses_cc = True
                S.append("{ uint c1_; uint s_ = uaddCarry((%s << %du), %s, c1_); cc_c = c1_; %s }" % (a, F.Imm5, b, self.setR(F.Dest, "s_")))
            else:
                S.append(self.setR(F.Dest, e))
            if self.compute:
                if n == "IscaddC" and F.CbufSlot == 0 and self.is_sb_desc(F.CbufOffset * 4):
                    self.gtag[F.Dest] = F.CbufOffset * 4
                else:
                    self.gtag.pop(F.Dest, None)
        elif n in ("ShlR", "ShlC", "ShlI"):
            b = self.srcB_u(n, F)
            S.append(self.setR(F.Dest, "(%s >= 32u ? 0u : (%s << %s))" % (b, self.R(F.SrcA), b)))
        elif n in ("ShrR", "ShrC", "ShrI"):
            b = self.srcB_u(n, F)
            a = self.R(F.SrcA)
            if F.Brev: a = "bitfieldReverse(%s)" % a
            if F.Signed:
                S.append(self.setR(F.Dest, "uint(int(%s) >> int(min(%s, 31u)))" % (a, b)))
            else:
                S.append(self.setR(F.Dest, "(%s >= 32u ? 0u : (%s >> %s))" % (b, a, b)))
        elif n in ("LopR", "LopC", "LopI"):
            a, b = self.R(F.SrcA), self.srcB_u(n, F)
            if F.NegA: a = "(~%s)" % a
            if F.NegB: b = "(~%s)" % b
            op = g(F, "Lop", "LogicOp")
            e = {0: "(%s & %s)", 1: "(%s | %s)", 2: "(%s ^ %s)", 3: "(%s, %s)"}[op] % (a, b)
            if op == 3: e = b
            po = g(F, "PredicateOp", default=0)     # 1 = T, 2 = Z, 3 = NZ: predicate from the result (Rd may be RZ)
            if po:
                pe = {1: "true", 2: "(lop_ == 0u)", 3: "(lop_ != 0u)"}.get(po, "false")
                S.append("{ uint lop_ = %s; %s %s }" % (e, self.setR(F.Dest, "lop_"), self.setP(F.DestPred, pe)))
            else:
                S.append(self.setR(F.Dest, e))
        elif n in ("Lop32i",):
            a, b = self.R(F.SrcA), "0x%08xu" % (F.Imm32 & 0xFFFFFFFF)
            if F.NegA: a = "(~%s)" % a
            if F.NegB: b = "(~%s)" % b
            op = F.LogicOp
            e = {0: "(%s & %s)", 1: "(%s | %s)", 2: "(%s ^ %s)"}.get(op, "(%s , %s)") % (a, b)
            if op == 3: e = b
            S.append(self.setR(F.Dest, e))
        elif n in ("Lop3R", "Lop3C", "Lop3I"):
            a, b, c = self.R(F.SrcA), self.srcB_u(n, F), self.R(F.SrcC)
            lut = g(F, "Imm8", "Imm") & 0xFF
            terms = []
            for i in range(8):
                if lut >> i & 1:
                    terms.append("(%s & %s & %s)" % ("%s" % a if i & 4 else "~%s" % a, "%s" % b if i & 2 else "~%s" % b, "%s" % c if i & 1 else "~%s" % c))
            e = " | ".join(terms) if terms else "0u"
            po = g(F, "PredicateOp", default=0)
            if po:
                pe = {1: "true", 2: "(lop_ == 0u)", 3: "(lop_ != 0u)"}.get(po, "false")
                S.append("{ uint lop_ = %s; %s %s }" % (e, self.setR(F.Dest, "lop_"), self.setP(F.DestPred, pe)))
            else:
                S.append(self.setR(F.Dest, e))
        elif n in ("SelR", "SelC", "SelI"):
            S.append(self.setR(F.Dest, "(%s ? %s : %s)" % (self.P(F.SrcPred, F.SrcPredInv), self.R(F.SrcA), self.srcB_u(n, F))))
        elif n in ("IsetpR", "IsetpC", "IsetpI"):
            c = self.icmp(F.IComp, self.R(F.SrcA), self.srcB_u(n, F), F.Signed)
            p = self.P(F.SrcPred, F.SrcPredInv)
            S.append("{ bool c_ = %s;" % c)
            S.append(self.setP(F.DestPred, self.bop(F.Bop, "c_", p)))
            S.append(self.setP(F.DestPredInv, self.bop(F.Bop, "!c_", p)) + " }")
        elif n in ("IsetR", "IsetC", "IsetI"):
            c = self.bop(F.Bop, self.icmp(F.IComp, self.R(F.SrcA), self.srcB_u(n, F), F.Signed), self.P(F.SrcPred, F.SrcPredInv))
            S.append(self.setR(F.Dest, "(%s ? %s : 0u)" % (c, "floatBitsToUint(1.0)" if F.BVal else "0xFFFFFFFFu")))
        elif n in ("ImnmxR", "ImnmxC", "ImnmxI"):
            a, b = self.R(F.SrcA), self.srcB_u(n, F)
            p = self.P(F.SrcPred, F.SrcPredInv)
            if F.Signed:
                S.append(self.setR(F.Dest, "uint(%s ? min(int(%s), int(%s)) : max(int(%s), int(%s)))" % (p, a, b, a, b)))
            else:
                S.append(self.setR(F.Dest, "(%s ? min(%s, %s) : max(%s, %s))" % (p, a, b, a, b)))
        elif n in ("R2pR", "R2pC", "R2pI"):
            # predicates P0..P6 <- bits of (SrcA >> 8*ByteSel), for the bits set in the mask
            if F.Ccpr: raise Unsupported("R2P to condition codes")
            mask = (F.Imm20 & 0xFFFFF) if n == "R2pI" else None
            src = "(%s >> %du)" % (self.R(F.SrcA), F.ByteSel * 8)
            if mask is None:
                m = self.srcB_u(n, F)
                for k in range(7):
                    S.append("if ((%s & %du) != 0u) %s" % (m, 1 << k, self.setP(k, "((%s & %du) != 0u)" % (src, 1 << k))))
            else:
                for k in range(7):
                    if mask & (1 << k):
                        S.append(self.setP(k, "((%s & %du) != 0u)" % (src, 1 << k)))
        elif n == "Csetp":
            c = self.cc_cond(F.Ccc)
            if c is None: raise Unsupported("CSETP with condition code %d" % F.Ccc)
            p = self.P(F.SrcPred, F.SrcPredInv)
            S.append(self.setP(F.DestPred, self.bop(F.Bop, c, p)))
            S.append(self.setP(F.DestPredInv, self.bop(F.Bop, "!" + c, p)))
        elif n == "Pset":
            # register <- predicate expression: 1.0f / 0xFFFFFFFF when true, 0 when false
            a = self.P(F.Src1Pred, F.Src1PredInv); b = self.P(F.Src2Pred, F.Src2PredInv); c = self.P(F.SrcPred, F.SrcPredInv)
            e = self.bop(F.BoolOpC, self.bop(F.BoolOpAB, a, b), c)
            S.append(self.setR(F.Dest, "(%s ? %s : 0u)" % (e, "0x3F800000u" if F.BVal else "0xFFFFFFFFu")))
        elif n == "Psetp":
            a = self.P(F.Src1Pred, F.Src1PredInv); b = self.P(F.Src2Pred, F.Src2PredInv); c = self.P(F.SrcPred, F.SrcPredInv)
            e = self.bop(F.BoolOpC, self.bop(F.BoolOpAB, a, b), c)
            ei = self.bop(F.BoolOpC, "!" + self.bop(F.BoolOpAB, a, b), c)
            S.append(self.setP(F.DestPred, e)); S.append(self.setP(F.DestPredInv, ei))
        elif n in ("XmadR", "XmadC", "XmadI", "XmadRc"):
            S.extend(self.xmad(n, F))
        elif n in ("PopcR", "PopcC", "PopcI"):
            b = self.srcB_u(n, F)
            if F.NegB: b = "(~%s)" % b
            S.append(self.setR(F.Dest, "uint(bitCount(%s))" % b))
        elif n in ("FloR", "FloC", "FloI"):
            b = self.srcB_u(n, F)
            if F.NegB: b = "(~%s)" % b
            e = "uint(findMSB(int(%s)))" % b if F.Signed else "uint(findMSB(%s))" % b
            if F.Sh: e = "(%s == 0xFFFFFFFFu ? 0xFFFFFFFFu : 31u - %s)" % (e, e)
            S.append(self.setR(F.Dest, e))
        elif n in ("I2iR", "I2iC", "I2iI"):
            b = self.srcB_u(n, F)
            sfmt = M.enum_name(n, "ISrcFmt", F.ISrcFmt)
            dfmt = M.enum_name(n, "IDstFmt", F.IDstFmt)
            size = {"U8": 8, "S8": 8, "U16": 16, "S16": 16, "U32": 32, "S32": 32}[sfmt]
            sel = F.ByteSel * 8
            v = "bitfieldExtract(int(%s), %d, %d)" % (b, sel, size) if sfmt[0] == "S" else "int(bitfieldExtract(%s, %d, %d))" % (b, sel, size)
            if F.AbsB: v = "abs(%s)" % v
            if F.NegB: v = "(-%s)" % v
            dsize = {"U8": 8, "S8": 8, "U16": 16, "S16": 16, "U32": 32, "S32": 32}[dfmt]
            if F.Sat and dsize < 32:
                lo, hi = (-(1 << (dsize - 1)), (1 << (dsize - 1)) - 1) if dfmt[0] == "S" else (0, (1 << dsize) - 1)
                v = "clamp(%s, %d, %d)" % (v, lo, hi)
            if F.WriteCC:      # zero/sign flags of the result (Ryujinx SetZnFlags)
                self.uses_cc = True
                S.append("{ int i2i_ = %s; %s cc_z = i2i_ == 0; cc_n = i2i_ < 0; }" % (v, self.setR(F.Dest, "uint(i2i_)")))
            else:
                S.append(self.setR(F.Dest, "uint(%s)" % v))
        elif n in ("ImulR", "ImulC", "ImulI", "Imul32i"):
            b = "0x%08xu" % (F.Imm32 & 0xFFFFFFFF) if n == "Imul32i" else self.srcB_u(n, F)
            a = self.R(F.SrcA)
            if F.Hilo:
                S.append("{ uint hi_, lo_; %s(%s, %s, hi_, lo_); %s }" % ("imulExtended" if F.ASigned else "umulExtended", a, b, self.setR(F.Dest, "hi_")))
            else:
                S.append(self.setR(F.Dest, "(%s * %s)" % (a, b)))
        elif n in ("PrmtR", "PrmtC", "PrmtI", "PrmtRc"):
            a = self.R(F.SrcA)
            if n == "PrmtRc": b, c = self.R(F.SrcC), self.cbuf(F.CbufSlot, F.CbufOffset * 4, False)
            else: b, c = self.srcB_u(n, F), self.R(F.SrcC)
            if F.PMode != 0: raise Unsupported("PRMT mode %d" % F.PMode)
            S.append("{ uint s_ = %s; uvec2 v_ = uvec2(%s, %s); uint o_ = 0u; for (int i_ = 0; i_ < 4; i_++) { uint sel_ = (s_ >> (4 * i_)) & 15u; uint byte_ = (v_[(sel_ >> 2) & 1u] >> ((sel_ & 3u) * 8u)) & 255u; if ((sel_ & 8u) != 0u) byte_ = ((byte_ & 128u) != 0u) ? 255u : 0u; o_ |= byte_ << (8 * i_); } %s }" % (c, a, b, self.setR(F.Dest, "o_")))
        elif n in ("ShfLR", "ShfLI", "ShfRR", "ShfRI"):
            lo, hi = self.R(F.SrcA), self.R(F.SrcC)
            sh = self.R(F.SrcB) if n.endswith("R") else "%du" % (F.Imm6 if hasattr(F, "Imm6") else 0)
            if n.startswith("ShfL"):
                e = "(%s == 0u ? %s : ((%s << (%s & 31u)) | (%s >> (32u - (%s & 31u)))))" % (sh, hi, hi, sh, lo, sh)
            else:
                e = "(%s == 0u ? %s : ((%s >> (%s & 31u)) | (%s << (32u - (%s & 31u)))))" % (sh, lo, lo, sh, hi, sh)
            S.append(self.setR(F.Dest, e))
        # ---------------- half precision
        elif n in ("Hadd2R", "Hadd2C", "Hadd2I", "Hmul2R", "Hmul2C", "Hmul2I"):
            is_add = n.startswith("Hadd")
            a = self.half_src(self.R(F.SrcA), F.ASwizzle, F.NegA, F.AbsA)
            if n.endswith("R"):
                b = self.half_src(self.R(F.SrcB), F.BSwizzle, getattr(F, "NegB", False), F.AbsB)
            elif n.endswith("C"):
                b = self.half_src(self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), 1, getattr(F, "NegB", False), F.AbsB)
            else:
                b = self.half_imm(F.BimmH0, F.BimmH1)
            opr = "+" if is_add else "*"
            r = ["(%s %s %s)" % (a[i], opr, b[i]) for i in range(2)]
            S.append(self.half_dest(F.Dest, F.OFmt, r[0], r[1], F.Sat))
        elif n in ("Hadd232i", "Hmul232i"):
            a = self.half_src(self.R(F.SrcA), F.ASwizzle, getattr(F, "NegA", False), False)
            imm = F.Imm & 0xFFFFFFFF
            b = ["unpackHalf2x16(%du).x" % (imm & 0xFFFF), "unpackHalf2x16(%du).x" % (imm >> 16)]
            opr = "+" if n.startswith("Hadd") else "*"
            S.append(self.half_dest(F.Dest, 0, "(%s %s %s)" % (a[0], opr, b[0]), "(%s %s %s)" % (a[1], opr, b[1]), getattr(F, "Sat", False)))
        elif n in ("Hfma2R", "Hfma2C", "Hfma2I", "Hfma2Rc", "Hfma232i"):
            a = self.half_src(self.R(F.SrcA), F.ASwizzle)
            if n == "Hfma2R":
                b = self.half_src(self.R(F.SrcB), F.BSwizzle, F.NegA)
                c = self.half_src(self.R(F.SrcC), F.CSwizzle, F.NegC)
            elif n == "Hfma2C":
                b = self.half_src(self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), 1, F.NegA)
                c = self.half_src(self.R(F.SrcC), F.CSwizzle, F.NegC)
            elif n == "Hfma2I":
                b = self.half_imm(F.BimmH0, F.BimmH1)
                c = self.half_src(self.R(F.SrcC), F.CSwizzle, F.NegC)
            elif n == "Hfma2Rc":
                b = self.half_src(self.R(F.SrcC), F.CSwizzle, F.NegA)
                c = self.half_src(self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), 1, F.NegC)
            else:
                imm = F.Imm & 0xFFFFFFFF
                b = ["unpackHalf2x16(%du).x" % (imm & 0xFFFF), "unpackHalf2x16(%du).x" % (imm >> 16)]
                c = self.half_src(self.R(F.Dest), 0, F.NegC)
            r = ["fma(%s, %s, %s)" % (a[i], b[i], c[i]) for i in range(2)]
            S.append(self.half_dest(F.Dest, F.OFmt if n != "Hfma232i" else 0, r[0], r[1], getattr(F, "Sat", False)))
        elif n in ("Hset2R", "Hset2C", "Hset2I"):
            a = self.half_src(self.R(F.SrcA), F.ASwizzle, F.NegA, F.AbsA)
            if n == "Hset2R": b = self.half_src(self.R(F.SrcB), F.BSwizzle, F.NegB, F.AbsB)
            elif n == "Hset2C": b = self.half_src(self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), 1, F.NegB, False)
            else: b = self.half_imm(F.BimmH0, F.BimmH1)
            p = self.P(F.SrcPred, F.SrcPredInv)
            parts = []
            for i in range(2):
                c = self.bop(F.Bop, self.fcmp(F.Cmp, a[i], b[i]), p)
                one = "0x3C00u" if F.Bval else "0xFFFFu"
                parts.append("((%s ? %s : 0u) << %du)" % (c, one, 16 * i))
            S.append(self.setR(F.Dest, " | ".join(parts)))
        elif n in ("Hsetp2R", "Hsetp2C", "Hsetp2I"):
            a = self.half_src(self.R(F.SrcA), F.ASwizzle, F.NegA, F.AbsA)
            if n == "Hsetp2R": b = self.half_src(self.R(F.SrcB), F.BSwizzle, F.NegB, F.AbsB)
            elif n == "Hsetp2C": b = self.half_src(self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), 1, F.NegB, F.AbsB)
            else: b = self.half_imm(F.BimmH0, F.BimmH1)
            p = self.P(F.SrcPred, F.SrcPredInv)
            fc = g(F, "FComp2", "FComp")
            c0, c1 = self.fcmp(fc, a[0], b[0]), self.fcmp(fc, a[1], b[1])
            if F.HAnd:
                S.append("{ bool c_ = %s && %s;" % (c0, c1))
                S.append(self.setP(F.DestPred, self.bop(F.Bop, "c_", p)))
                S.append(self.setP(F.DestPredInv, self.bop(F.Bop, "!c_", p)) + " }")
            else:
                S.append(self.setP(F.DestPred, self.bop(F.Bop, c0, p)))
                S.append(self.setP(F.DestPredInv, self.bop(F.Bop, c1, p)))
        # ---------------- attributes / memory
        elif n == "Ald":
            if F.P or F.O: raise Unsupported("ALD patch/output")
            cnt = F.AlSize + 1
            base = F.Imm11
            if F.SrcA != RZ:
                # indexed attribute read: only generic attributes
                for k in range(cnt):
                    S.append(self.setR(F.Dest + k, self.indexed_attr("%s + %du" % (self.R(F.SrcA), base + 4 * k), False)))
            else:
                for k in range(cnt):
                    S.append(self.setR(F.Dest + k, self.attr_read(base + 4 * k)))
        elif n == "Ast":
            if F.P: raise Unsupported("AST patch")
            cnt = F.AlSize + 1
            base = F.Imm11
            for k in range(cnt):
                if F.SrcA != RZ:
                    S.append(self.indexed_attr("%s + %du" % (self.R(F.SrcA), base + 4 * k), True, self.R(F.SrcB + k)))
                else:
                    S.append(self.attr_write(base + 4 * k, self.R(F.SrcB + k)))
        elif n == "Ipa":
            if F.Idx: raise Unsupported("IPA idx")
            addr = F.Imm10
            e, isf = self.attr(addr, False)
            if isf == "u":
                v = "uintBitsToFloat(%s)" % e
            elif isf:
                v = e
            else:
                v = "float(%s)" % e
            # Maxwell interpolates attr/w: IPA.PASS on a perspective input returns attr/w (the shader multiplies by the
            # reciprocal of position.w itself). The host value is already perspective-correct, so give back attr/w with
            # gl_FragCoord.w (= 1/w), like the hardware. Without it, 3D layout panes (w ~ 1300) sample with uv * w.
            if F.IpaOp == 0 and 0x80 <= addr < 0x280 and self.stage == 5:
                ia = (addr - 0x80) >> 4
                types = [t for t in self.imap[ia] if t]
                if (types[0] if types else 2) == 2:
                    v = "(%s * %s)" % (v, self.attr(0x7C, False)[0])
            # multiply mode: host interpolation is already perspective-correct -> ignore the multiplier
            if F.Sat: v = "clamp(%s, 0.0, 1.0)" % v
            S.append(self.setRf(F.Dest, v))
        elif n in ("Ldc",):
            size = F.LsSize
            if size not in (4,):      # 4 = B32 (LsSize enum: U8 0, S8 1, U16 2, S16 3, B32 4, B64 5)
                if size != 5: raise Unsupported("LDC size %d" % size)
            imm = F.CbufOffset
            if imm & 0x8000: imm -= 0x10000
            body = []
            if F.SrcA != RZ: body.append("uint ca_ = %s;" % self.R(F.SrcA))   # Rd may be the index register
            for k in range(2 if size == 5 else 1):
                if F.SrcA == RZ:
                    body.append(self.setR(F.Dest + k, self.cbuf(F.CbufSlot, (imm + 4 * k) & 0xFFFF, False)))
                else:
                    body.append(self.setR(F.Dest + k, self.cbuf_dyn(F.CbufSlot, "ca_", imm + 4 * k)))
            S.append("{ " + " ".join(b for b in body if b) + " }")
        # ---------------- textures
        elif n in ("Texs", "TexsF16"):
            S.extend(self.texs(F, n == "TexsF16"))
        elif n in ("Tld4s", "Tld4sF16"):
            S.extend(self.tld4s(F))
        elif n == "Tld4":
            S.extend(self.tld4(F))
        elif n in ("Tex", "TexB"):
            S.extend(self.tex(F, n))
        elif n == "Tmml":
            S.extend(self.tmml(F))
        elif n in ("Ldg", "Stg"):
            S.extend(self.global_mem(n, F))
        elif n == "Kil":
            S.append("discard;")
        else:
            raise Unsupported(n)
        return [s for s in S if s]

    def global_mem(self, n, F):
        off = self.gtag.get(F.SrcA)
        if off is None:
            raise Unsupported("%s with an address not derived from a storage descriptor" % n)
        sb = self.sbufs.setdefault(off, {"index": len(self.sbufs), "written": False})
        if n == "Stg": sb["written"] = True
        imm = F.Imm24 & 0xFFFFFF
        if imm & 0x800000: imm -= 0x1000000
        base = self.cbuf(0, off, False)
        byteoff = "((%s + %du) - %s)" % (self.R(F.SrcA), imm & 0xFFFFFFFF, base)
        arr = "sb%d" % sb["index"]
        size = M.enum_name(n, "LsSize", F.LsSize)
        S = []
        words = {"B32": 1, "B64": 2, "B128": 4, "UB128": 4}.get(size)
        if n == "Ldg":
            if words:
                # the address is computed once: Rd may be the address register (LDG.128 R4, [R4])
                body = ["uint ga_ = %s >> 2;" % byteoff]
                for k in range(words):
                    body.append(self.setR(F.Dest + k, "%s[ga_ + %du]" % (arr, k)))
                S.append("{ " + " ".join(b for b in body if b) + " }")
            elif size in ("U8", "S8", "U16", "S16"):
                bits = 8 if size[1] == "8" else 16
                w = "%s[%s >> 2]" % (arr, byteoff)
                sh = "((%s & 3u) * 8u)" % byteoff
                if size[0] == "S":
                    S.append(self.setR(F.Dest, "uint(bitfieldExtract(int(%s), int(%s), %d))" % (w, sh, bits)))
                else:
                    S.append(self.setR(F.Dest, "bitfieldExtract(%s, int(%s), %d)" % (w, sh, bits)))
            else:
                raise Unsupported("LDG size %s" % size)
        else:
            if not words: raise Unsupported("STG size %s" % size)
            for k in range(words):
                S.append("%s[(%s >> 2) + %du] = %s;" % (arr, byteoff, k, self.R(F.Dest + k)))
        return S

    def local_mem(self, n, F):
        """compute LDL/STL: per-thread local memory as a uint array of the QMD's local memory size.
        Word index = byte address >> 2 (as Ryujinx); sub-word stores read-modify-write the word."""
        if not self.lmem_bytes:
            raise Unsupported("%s without a known local memory size (QMD sidecar missing)" % n.upper())
        self.uses_lmem = True
        imm = F.Imm24 & 0xFFFFFF
        if imm & 0x800000: imm -= 0x1000000
        size = M.enum_name(n, "LsSize", F.LsSize)
        words = {"B32": 1, "B64": 2, "B128": 4}.get(size)
        addr = "(%s + %du)" % (self.R(F.SrcA), imm & 0xFFFFFFFF)
        mask = "%du" % (self.lmem_bytes // 4 - 1) if (self.lmem_bytes // 4) & (self.lmem_bytes // 4 - 1) == 0 else None
        def idx(k):  # word index, kept inside the array (an out-of-range index is undefined in GLSL)
            e = "((%s >> 2) + %du)" % (addr, k)
            return "(%s & %s)" % (e, mask) if mask else "min(%s, %du)" % (e, self.lmem_bytes // 4 - 1)
        S = []
        if n == "Ldl":
            if words:
                body = []
                tmp =["uint lv%d_ = lmem[%s];" % (k, idx(k)) for k in range(words)]   # address may be a destination
                body.extend(tmp)
                for k in range(words):
                    body.append(self.setR(F.Dest + k, "lv%d_" % k))
                S.append("{ " + " ".join(b for b in body if b) + " }")
            elif size in ("U8", "S8", "U16", "S16"):
                bits = 8 if size[1] == "8" else 16
                w, sh = "lmem[%s]" % idx(0), "((%s & 3u) * 8u)" % addr
                if size[0] == "S":
                    S.append(self.setR(F.Dest, "uint(bitfieldExtract(int(%s), int(%s), %d))" % (w, sh, bits)))
                else:
                    S.append(self.setR(F.Dest, "bitfieldExtract(%s, int(%s), %d)" % (w, sh, bits)))
            else:
                raise Unsupported("LDL size %s" % size)
        else:
            if words:
                for k in range(words):
                    S.append("lmem[%s] = %s;" % (idx(k), self.R(F.Dest + k)))
            elif size in ("U8", "S8", "U16", "S16"):
                bits = 8 if size[1] == "8" else 16
                S.append("{ uint li_ = %s; lmem[li_] = bitfieldInsert(lmem[li_], %s, int((%s & 3u) * 8u), %d); }" % (
                    idx(0), self.R(F.Dest), addr, bits))
            else:
                raise Unsupported("STL size %s" % size)
        return S

    def indexed_attr(self, addr_expr, out, val=None):
        arr = "o_attrs" if out else "i_attrs"
        self.builtins_used.add("indexed_" + ("out" if out else "in"))
        raise Unsupported("indexed attribute access")

    def xmad(self, n, F):
        a = self.R(F.SrcA)
        if n == "XmadR": b, c = self.R(F.SrcB), self.R(F.SrcC)
        elif n == "XmadC": b, c = self.cbuf(F.CbufSlot, F.CbufOffset * 4, False), self.R(F.SrcC)
        elif n == "XmadI": b, c = "%du" % (F.Imm16 & 0xFFFF), self.R(F.SrcC)
        else: b, c = self.R(F.SrcC), self.cbuf(F.CbufSlot, F.CbufOffset * 4, False)
        ah = "(%s >> 16)" % a if F.HiloA else "(%s & 0xFFFFu)" % a
        bh = "(%s >> 16)" % b if (n != "XmadI" and F.HiloB) else ("(%s & 0xFFFFu)" % b if n != "XmadI" else b)
        if F.ASigned: ah = "uint(int(%s) << 16 >> 16)" % ah if not F.HiloA else "uint(int(%s) >> 16)" % a
        if n != "XmadI" and F.BSigned: bh = "uint(int(%s) << 16 >> 16)" % bh if not F.HiloB else "uint(int(%s) >> 16)" % b
        prod = "(%s * %s)" % (ah, bh)
        # XmadRc has no PSL/MRG/X fields: read them with a default in compute (graphics keeps the previous behaviour)
        psl = g(F, "Psl", default=False) if self.compute else F.Psl
        if psl: prod = "(%s << 16)" % prod
        mode = F.XmadCop
        cn = M.enum_name(n, "XmadCop", mode) if n in M.TYPES else mode
        if cn in ("Cfull", 0): cc = c
        elif cn in ("Clo", 1): cc = "(%s & 0xFFFFu)" % c
        elif cn in ("Chi", 2): cc = "(%s >> 16)" % c
        elif cn in ("Csfu", 3): cc = c   # approximation
        elif cn in ("Cbcc", 4): cc = "(%s + (%s << 16))" % (c, b)
        else: cc = c
        e = "(%s + %s)" % (prod, cc)
        mrg = g(F, "Mrg", default=False) if self.compute else F.Mrg
        xx = g(F, "X", default=False) if self.compute else F.X
        if mrg: e = "((%s & 0xFFFFu) | (%s << 16))" % (e, b)
        if xx: e = "(%s + cc_c)" % e
        return [self.setR(F.Dest, e)]

    def tex_types(self, target, dc):
        pass

    def texs(self, F, f16):
        d, d2 = F.Dest, F.Dest2
        if d == RZ and d2 == RZ:
            return []
        tgt = F.Target
        ra, rb = [F.SrcA], [F.SrcB]

        def A():
            r = ra[0]; ra[0] += 1
            return self.Rf(r) if r != RZ else "0.0"

        def B():
            r = rb[0]; rb[0] += 1
            return self.Rf(r) if r != RZ else "0.0"
        lod = None; dc = None
        if tgt == 0:   # 1D LZ -> sample as 2D
            coords, ty, lod = [A(), "0.0"], "sampler2D", "0.0"
        elif tgt == 1: coords, ty = [A(), B()], "sampler2D"
        elif tgt == 2: coords, ty, lod = [A(), B()], "sampler2D", "0.0"
        elif tgt == 3:
            x, y = A(), A(); coords, ty, lod = [x, y], "sampler2D", B()
        elif tgt == 4:
            x, y = A(), A(); coords, ty, dc = [x, y], "sampler2DShadow", B()
        elif tgt == 5:
            x, y = A(), A(); coords, ty, lod, dc = [x, y], "sampler2DShadow", B(), B()
        elif tgt == 6:
            x, y = A(), A(); coords, ty, dc, lod = [x, y], "sampler2DShadow", B(), "0.0"
        elif tgt in (7, 8, 9):
            idx = A(); x, y = A(), B()
            ty = "sampler2DArray" if tgt != 9 else "sampler2DArrayShadow"
            coords = [x, y, "float(%s)" % self.R(F.SrcA)]
            if tgt == 9: dc = B()
            if tgt in (8, 9): lod = "0.0"
        elif tgt in (10, 11):
            x, y, z = A(), A(), B(); coords, ty = [x, y, z], "sampler3D"
            if tgt == 11: lod = "0.0"
        elif tgt in (12, 13):
            x, y, z = A(), A(), B(); coords, ty = [x, y, z], "samplerCube"
            if tgt == 13: lod = B()
        else:
            raise Unsupported("TEXS target %d" % tgt)
        t = self.texture(F.TidB, ty)
        vec = "vec%d" % len(coords)
        if dc is not None:
            cvec = "vec%d(%s, %s)" % (len(coords) + 1, ", ".join(coords), dc)
            if ty == "sampler2DArrayShadow":
                call = "vec4(texture(%s, vec4(%s, %s)))" % (t, ", ".join(coords), dc)
            elif lod is not None:
                call = "vec4(textureLod(%s, %s, %s))" % (t, cvec, lod) if lod == "0.0" else "vec4(textureLod(%s, %s, %s))" % (t, cvec, lod)
            else:
                call = "vec4(texture(%s, %s))" % (t, cvec)
        elif lod is not None:
            call = "textureLod(%s, %s(%s), %s)" % (t, vec, ", ".join(coords), lod)
        else:
            call = "texture(%s, %s(%s))" % (t, vec, ", ".join(coords))
        mask = [[0b0001, 0b0010, 0b0100, 0b1000, 0b0011, 0b1001, 0b1010, 0b1100],
                [0b0111, 0b1011, 0b1101, 0b1110, 0b1111, 0, 0, 0]][0 if d2 == RZ else 1][F.WMask]
        comps = [c for c in range(4) if mask >> c & 1]
        S = ["{ vec4 t_ = %s;" % call]
        if f16:
            vals = ["t_.%s" % "xyzw"[c] for c in comps] + ["0.0"] * 4
            S.append(self.setR(d, "packHalf2x16(vec2(%s, %s))" % (vals[0], vals[1])))
            if d2 != RZ:
                S.append(self.setR(d2, "packHalf2x16(vec2(%s, %s))" % (vals[2], vals[3])))
        else:
            for i, c in enumerate(comps):
                reg = d if i < 2 else d2
                if reg == RZ:
                    continue
                S.append(self.setRf(reg + (i & 1), "t_.%s" % "xyzw"[c]))
        S.append("}")
        return S

    def tld4s(self, F):
        d, d2 = F.Dest, F.Dest2
        if F.Aoffi: raise Unsupported("TLD4S aoffi")
        if F.Dc:
            x, y, dc = self.Rf(F.SrcA), self.Rf(F.SrcA + 1), self.Rf(F.SrcB)
            t = self.texture(F.TidB, "sampler2DShadow")
            call = "textureGather(%s, vec2(%s, %s), %s)" % (t, x, y, dc)
        else:
            x, y = self.Rf(F.SrcA), self.Rf(F.SrcB)
            t = self.texture(F.TidB, "sampler2D")
            call = "textureGather(%s, vec2(%s, %s), %d)" % (t, x, y, F.TexComp)
        S = ["{ vec4 t_ = %s;" % call]
        for i in range(4):
            reg = d if i < 2 else d2
            if reg != RZ:
                S.append(self.setRf(reg + (i & 1), "t_.%s" % "xyzw"[i]))
        S.append("}")
        return S

    def tld4(self, F):
        dn = M.enum_name("Tld4", "Dim", F.Dim)
        if str(dn).lower() not in ("_2d", "texture2d"):
            raise Unsupported("TLD4 dim %s" % dn)
        toff = str(M.enum_name("Tld4", "Toff", F.Toff)).lower()
        if toff not in ("none", "aoffi", "ptp") or F.Dc: raise Unsupported("TLD4 toff %s dc %d" % (toff, F.Dc))
        x, y = self.Rf(F.SrcA), self.Rf(F.SrcA + 1)
        t = self.texture(F.TidB, "sampler2D")
        if toff == "aoffi":   # offsets packed in Rb: x bits 0-5, y bits 8-13 (signed)
            ob = self.R(F.SrcB)
            off = "ivec2(bitfieldExtract(int(%s), 0, 6), bitfieldExtract(int(%s), 8, 6))" % (ob, ob)
            S = ["{ vec4 t_ = textureGatherOffset(%s, vec2(%s, %s), %s, %d);" % (t, x, y, off, F.TexComp)]
            self.builtins_used.add("gather_dyn_offset")
        elif toff == "ptp":   # one offset per gathered texel: Rb = x0 y0 x1 y1, Rb+1 = x2 y2 x3 y3 (6-bit signed, stride 8)
            r0, r1 = self.R(F.SrcB), self.R(F.SrcB + 1)
            parts = []
            for k in range(4):
                reg = r0 if k < 2 else r1
                bx = (k & 1) * 16
                off = "ivec2(bitfieldExtract(int(%s), %d, 6), bitfieldExtract(int(%s), %d, 6))" % (reg, bx, reg, bx + 8)
                parts.append("textureGatherOffset(%s, vec2(%s, %s), %s, %d).w" % (t, x, y, off, F.TexComp))
            S = ["{ vec4 t_ = vec4(%s);" % ", ".join(parts)]
            self.builtins_used.add("gather_dyn_offset")
        else:
            S = ["{ vec4 t_ = textureGather(%s, vec2(%s, %s), %d);" % (t, x, y, F.TexComp)]
        k = 0
        for c in range(4):
            if F.WMask >> c & 1:
                S.append(self.setRf(F.Dest + k, "t_.%s" % "xyzw"[c])); k += 1
        S.append("}")
        return S

    def tmml(self, F):
        # mip level query. Ra..: coordinates (array forms: the layer index comes first and is not used).
        # Result per write-mask bit: x = level that would be sampled, y = computed LOD (both 8.8 fixed point),
        # z/w = 0. Only fragment shaders have implicit derivatives; elsewhere the level is 0.
        dn = str(M.enum_name("Tmml", "Dim", F.Dim))
        forms = {"_1d": ("sampler1D", 0, 1), "Array1d": ("sampler1DArray", 1, 1), "_2d": ("sampler2D", 0, 2),
                 "Array2d": ("sampler2DArray", 1, 2), "_3d": ("sampler3D", 0, 3), "Cube": ("samplerCube", 0, 3),
                 "ArrayCube": ("samplerCubeArray", 1, 3)}
        if dn not in forms: raise Unsupported("TMML dim %s" % dn)
        gltype, first, ncoord = forms[dn]
        co = [self.Rf(F.SrcA + first + i) for i in range(ncoord)]
        coord = co[0] if ncoord == 1 else "vec%d(%s)" % (ncoord, ", ".join(co))
        if self.stage == 5:
            S = ["{ vec2 q_ = textureQueryLod(%s, %s);" % (self.texture(F.TidB, gltype), coord)]
        else:
            S = ["{ vec2 q_ = vec2(0.0);"]
        vals = ["uint(max(q_.x, 0.0) * 256.0)", "uint(int(q_.y * 256.0))", "0u", "0u"]
        k = 0
        for c in range(4):
            if F.WMask >> c & 1:
                if F.Dest + k != RZ:
                    S.append(self.setR(F.Dest + k, vals[c]))
                k += 1
        S.append("}")
        return S

    def tex(self, F, n):
        raise Unsupported("TEX (full form)")

    # ------------------------------------------------------------------ program structure
    def decode_all(self):
        insts = {}
        end = None
        for i in range(self.ninst):
            if i % 4 == 0:
                continue
            op = self.word(i)
            if op == 0xE2400FFFFF87000F or op == 0xE2400FFFFF07000F:
                end = i
                break
            name, F = M.decode(op)
            if name is None:
                raise Unsupported("undecodable %016x at %#x" % (op, i * 8))
            insts[i] = (name, F, op)
        self.insts = insts
        self.end = end if end is not None else self.ninst
        return insts

    def target_of(self, i, F):
        """branch target instruction index (Imm24 relative to the next instruction, in bytes)"""
        imm = F.Imm24 & 0xFFFFFF
        if imm & 0x800000:
            imm -= 0x1000000
        t = i + 1 + (imm >> 3)
        if t % 4 == 0:          # a scheduling word: execution continues at the next instruction
            t += 1
        return t

    def build_blocks(self):
        leaders = {min(self.insts)} if self.insts else {1}
        has_cf = False
        for i, (n, F, op) in self.insts.items():
            if n in ("Bra", "Ssy", "Pbk", "Pcnt", "Sync", "Brk", "Cont", "Exit", "Kil", "Ret", "Cal"):
                if n in ("Bra",):
                    leaders.add(self.target_of(i, F)); has_cf = True
                if n in ("Ssy", "Pbk", "Pcnt"):
                    leaders.add(self.target_of(i, F)); has_cf = True
                if n in ("Sync", "Brk", "Cont"):
                    has_cf = True
                nxt = i + 1
                if nxt % 4 == 0: nxt += 1
                leaders.add(nxt)
        for i, (n, F, op) in self.insts.items():
            if n == "Brx":
                leaders.update(self.brx_candidates(i)); has_cf = True
        self.leaders = sorted(l for l in leaders if l in self.insts)
        self.has_cf = has_cf

    def brx_candidates(self, i):
        """possible targets of the indirect branch BRX at i (a compiled switch: target = next instruction + Imm24 + Ra,
        the offsets come from a constant buffer table). The cases lie between the BRX and the merge point of the
        enclosing region, i.e. the nearest SSY/PBK target after it: every instruction in between is a candidate."""
        ends = [self.target_of(j, F) for j, (n, F, op) in self.insts.items() if n in ("Ssy", "Pbk") and self.target_of(j, F) > i]
        end = min(ends) if ends else self.end
        return [j for j in range(i + 1, end) if j in self.insts]

    @staticmethod
    def ccc_of(F):
        """condition code of EXIT/BRA/... (15 = T, always). Like Ryujinx, codes other than T/EQ/NE are treated as
        never true (e.g. FCSM_TR on an EXIT in the middle of a shader)."""
        return getattr(F, "Ccc", 15)

    def cc_cond(self, ccc):
        """GLSL bool of a condition code over the tracked flags (Ryujinx GetCondition); overflow is never set"""
        Z, N, V = "cc_z", "cc_n", "false"
        t = {0: "false", 15: "true",
             1: "((%s && !%s) != %s)" % (N, Z, V), 2: "(!%s && %s)" % (N, Z), 3: "(%s != (%s || %s))" % (N, Z, V),
             4: "(!(%s || %s) && !%s)" % (N, V, Z), 5: "(!%s)" % Z, 6: "(%s == %s)" % (N, V),
             7: "(!(%s && %s))" % (N, Z), 8: "(%s && %s)" % (N, Z), 9: "(%s != %s)" % (N, V), 10: "(%s)" % Z,
             11: "((%s != %s) || %s)" % (N, V, Z), 12: "(!%s != (%s || %s))" % (N, V, Z), 13: "(%s || !%s)" % (N, Z),
             14: "((!%s || %s) != %s)" % (N, Z, V)}.get(ccc)
        if t is not None and ccc not in (0, 15):
            self.uses_cc = True
        return t

    def always(self, F):
        return F.Pred == PT and not F.PredInv and self.ccc_of(F) == 15

    def never(self, F):
        return (F.Pred == PT and F.PredInv) or self.ccc_of(F) not in (15, 2, 5, 10, 13)

    def stack_targets(self):
        """static SSY/PBK/PCNT stacks: dataflow from entry; returns {inst index: tuple(stack)} at each instruction"""
        entry = min(self.insts)
        state = {entry: ()}
        work = [entry]
        seen_at = {}
        while work:
            i = work.pop()
            st = state[i]
            while i in self.insts:
                if seen_at.get(i) == st:
                    break
                seen_at[i] = st
                n, F, op = self.insts[i]
                nxt = i + 1
                if nxt % 4 == 0: nxt += 1
                succ = []
                if n in ("Ssy", "Pbk", "Pcnt"):
                    st = st + ((n, self.target_of(i, F)),)
                elif n in ("Sync", "Brk", "Cont"):
                    want = {"Sync": "Ssy", "Brk": "Pbk", "Cont": "Pcnt"}[n]
                    k = len(st) - 1
                    while k >= 0 and st[k][0] != want: k -= 1
                    if k >= 0:
                        tgt = st[k][1]; nst = st[:k] if n != "Cont" else st[:k + 1]
                        if tgt not in state or state[tgt] != nst:
                            state[tgt] = nst; work.append(tgt)
                    if F.Pred == PT and not F.PredInv:
                        break
                elif n == "Bra":
                    if not self.never(F):
                        tgt = self.target_of(i, F)
                        if tgt not in state:
                            state[tgt] = st; work.append(tgt)
                        if self.always(F):
                            break
                elif n == "Brx":
                    for tgt in self.brx_candidates(i):
                        if tgt not in state:
                            state[tgt] = st; work.append(tgt)
                    if self.always(F):
                        break
                elif n in ("Exit", "Ret"):
                    if self.always(F):
                        break
                i = nxt
                if i in self.leaders and i not in state:
                    state[i] = st
        self.stacks = seen_at

    def outputs_epilogue(self):
        if self.stage != 5:
            return []
        S = []
        reg = 0
        for rt in range(8):
            m = (self.omap_targets >> (rt * 4)) & 0xF
            if not m:
                continue
            for c in range(4):
                if m >> c & 1:
                    S.append("o_color%d.%s = %s;" % (rt, "xyzw"[c], self.Rf(reg + c)))
            reg += 4
        if self.omap_depth:
            S.append("gl_FragDepth = %s;" % self.Rf(bin(self.omap_targets).count("1") + 1))
        return S

    def translate(self):
        self.decode_all()
        self.build_blocks()
        self.stack_targets()
        body = []
        ind = "    "
        exit_code = self.outputs_epilogue()
        exit_stmt = "{ %s return; }" % " ".join(exit_code) if exit_code else "return;"
        if self.has_cf:
            body.append("uint pc_ = %du;" % self.leaders[0])
            body.append("for (int guard_ = 0; guard_ < 1000000; guard_++) {")
            body.append("switch (pc_) {")
        for i in sorted(self.insts):
            if i >= self.end:
                break
            n, F, op = self.insts[i]
            if self.has_cf and i in self.leaders:
                body.append("case %du:" % i)
            guard = None
            if hasattr(F, "Pred"):
                try:
                    p, pinv = F.Pred, F.PredInv
                except AttributeError:
                    p, pinv = PT, False
                if p == PT and pinv:
                    continue                      # never executed
                if p != PT:
                    guard = self.P(p, pinv)
            try:
                if n in ("Bra", "Exit") and self.ccc_of(F) != 15:
                    if self.never(F):
                        continue                  # condition code never true (Ryujinx semantics)
                    c = self.cc_cond(self.ccc_of(F))
                    if c is None: raise Unsupported("%s with condition code %d" % (n.upper(), self.ccc_of(F)))
                    guard = "(%s) && %s" % (guard, c) if guard else c
                if n == "Bra":
                    st = ["pc_ = %du; break;" % self.target_of(i, F)]
                elif n in ("Sync", "Brk", "Cont"):
                    stack = self.stacks.get(i, ())
                    want = {"Sync": "Ssy", "Brk": "Pbk", "Cont": "Pcnt"}[n]
                    tg = [t for (k, t) in stack if k == want]
                    if not tg: raise Unsupported("%s without matching stack entry" % n)
                    st = ["pc_ = %du; break;" % tg[-1]]
                elif n == "Exit":
                    st = [exit_stmt]
                elif n == "Brx":
                    imm = F.Imm24 & 0xFFFFFF
                    if imm & 0x800000: imm -= 0x1000000
                    base = ((i + 1) * 8 + imm) & 0xFFFFFFFF
                    st = ["{ uint t_ = (%du + %s) >> 3u; if ((t_ & 3u) == 0u) t_++; pc_ = t_; break; }" % (base, self.R(F.SrcA))]
                elif n in ("Ret", "Cal", "Jcal", "Jmp", "Jmx"):
                    raise Unsupported(n)
                else:
                    try:
                        st = self.emit_inst(i, n, F, None)
                    except (AttributeError, KeyError) as ex:
                        raise Unsupported("%s: %s" % (n, ex))
            except Unsupported as e:
                self.unsupported[str(e)] = self.unsupported.get(str(e), 0) + 1
                st = ["/* UNSUPPORTED %s: %016x */" % (e, op)]
            comment = "// %04x %s" % ((i * 8), n)
            if guard:
                body.append("if (%s) { %s } %s" % (guard, " ".join(st), comment))
            else:
                body.append((" ".join(st) + " " if st else "") + comment)
        if self.has_cf:
            body.append("default: %s" % exit_stmt)
            body.append("}")
            body.append("}")
        body.extend(exit_code)
        return body

    def glsl(self):
        body = self.translate()
        set_ = 0 if self.compute else {1: 0, 0: 0, 5: 1}.get(self.stage, 2)
        L = ["#version 450", "#extension GL_ARB_separate_shader_objects : enable"]
        if self.compute:
            # block size comes from each dispatch (QMD): specialization constants 0/1/2 set by the runtime
            L.append("layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;")
            if self.uses_lmem:
                L.append("uint lmem[%d];   // local memory, %d bytes per thread (QMD)" % (self.lmem_bytes // 4, self.lmem_bytes))
        if self.stage != 5 and any(x in "".join(body) for x in ("gl_ViewportIndex", "gl_Layer")):
            L.append("#extension GL_ARB_shader_viewport_layer_array : enable")
        L.append("")
        for slot in sorted(self.cbufs):
            n = max(1, (min(self.cbufs[slot], 0x10000) + 15) // 16)
            L.append("layout(std140, set = %d, binding = %d) uniform CB%d { uvec4 cb%d[%d]; };" % (set_, slot, slot, slot, n))
        for off, sb in sorted(self.sbufs.items(), key=lambda x: x[1]["index"]):
            L.append("layout(std430, set = %d, binding = %d) %sbuffer SB%d { uint sb%d[]; };   // c0[%#x]" % (
                set_, 48 + sb["index"], "" if sb["written"] else "readonly ", sb["index"], sb["index"], off))
        for k, (h, ty) in enumerate(self.textures):
            L.append("layout(set = %d, binding = %d) uniform %s tex%d;   // handle %#x" % (set_, 32 + k, ty, k, h))
        if self.stage == 5:
            for i in sorted(set(self.in_attrs) | self.frag_scratch):
                types = [t for t in self.imap[i] if t]
                q = {1: "flat ", 2: "", 3: "noperspective "}.get(types[0] if types else 2, "")
                if i not in self.frag_scratch:
                    L.append("layout(location = %d) %sin vec4 i_attr%d;" % (i, q, i))
                elif i in self.in_attrs and types:
                    L.append("layout(location = %d) %sin vec4 i_attr%d_in;" % (i, q, i))
                    L.append("vec4 i_attr%d;" % i)
                else:
                    L.append("vec4 i_attr%d = vec4(0.0);" % i)
            for rt in range(8):
                if (self.omap_targets >> (rt * 4)) & 0xF:
                    L.append("layout(location = %d) out vec4 o_color%d;" % (rt, rt))
        else:
            for i in sorted(self.in_attrs):
                L.append("layout(location = %d) in vec4 i_attr%d;" % (i, i))
            for i in sorted(self.out_attrs):
                L.append("layout(location = %d) out vec4 o_attr%d;" % (i, i))
            if "pointsize" in self.builtins_used or any(b.startswith("clip") for b in self.builtins_used):
                nclip = max([int(b[4:]) + 1 for b in self.builtins_used if b.startswith("clip")] or [0])
                L.append("out gl_PerVertex { vec4 gl_Position; float gl_PointSize;%s };" % (" float gl_ClipDistance[%d];" % nclip if nclip else ""))
        L.append("")
        L.append("void main() {")
        if "fragpos" in self.builtins_used:
            L.append("    vec4 f_pos = gl_FragCoord;")
        for i in sorted(self.frag_scratch):
            if i in self.in_attrs and [t for t in self.imap[i] if t]:
                L.append("    i_attr%d = i_attr%d_in;" % (i, i))
        if self.regs:
            L.append("    uint " + ", ".join("r%d = 0u" % r for r in sorted(self.regs)) + ";")
        if self.preds:
            L.append("    bool " + ", ".join("p%d = false" % p for p in sorted(self.preds)) + ";")
        if self.uses_cc:
            L.append("    uint cc_c = 0u; bool cc_z = false, cc_n = false;")
        if self.stage != 5:
            for i in sorted(self.out_attrs):
                L.append("    o_attr%d = vec4(0.0, 0.0, 0.0, 1.0);" % i)
        for s in body:
            L.append("    " + s)
        L.append("}")
        return "\n".join(L) + "\n"

    def meta(self):
        return {
            "stage": "compute" if self.compute else STAGE_NAMES.get(self.stage, str(self.stage)),
            "cbufs": {str(k): v for k, v in sorted(self.cbufs.items())},
            "textures": [{"binding": 32 + k, "handle": h, "type": ty} for k, (h, ty) in enumerate(self.textures)],
            "inputs": sorted(self.in_attrs), "outputs": sorted(self.out_attrs),
            "omap_targets": self.omap_targets, "omap_depth": self.omap_depth,
            "unsupported": self.unsupported,
        }


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("inputs", nargs="+")
    ap.add_argument("-o", "--out", default=None)
    a = ap.parse_args()
    total_unsup = {}
    for path in a.inputs:
        data = open(path, "rb").read()
        base = os.path.basename(path)
        m = re.match(r"([0-9a-f]+)\.s(\d+)\.bin", base)
        h, st = (m.group(1), int(m.group(2))) if m else (base, None)
        lmem = 0
        if st == 6:
            # compute: the runtime saves the launch descriptor (QMD, 64 words) next to the capture. Word 45 bits 0-19 =
            # LOCAL_POS_ALLOC (local memory bytes per thread), envytools rnndb/graph/gk104_compute.xml.
            qp = path[:-4] + ".qmd"
            if os.path.exists(qp):
                q = struct.unpack_from("<64I", open(qp, "rb").read())
                lmem = q[45] & 0xFFFFF
        try:
            t = Translator(data, st, lmem)
            src = t.glsl()
        except Unsupported as e:          # e.g. a capture taken before the program was uploaded (all zeros)
            print("%s: not translatable (%s)" % (h, e))
            if len(a.inputs) == 1: sys.exit(1)
            continue
        outdir = a.out or os.path.dirname(path)
        stage_ext = "comp" if t.compute else {5: "frag"}.get(t.stage, "vert")   # compute only from a .s6 capture
        open(os.path.join(outdir, "%s.%s" % (h, stage_ext)), "w").write(src)
        open(os.path.join(outdir, "%s.json" % h), "w").write(json.dumps(t.meta(), indent=1))
        # flat text form for the runtime: one record per line
        mt = ["stage %d" % t.stage]
        for slot, size in sorted(t.cbufs.items()):
            mt.append("cbuf %d %d" % (slot, size))
        for k, (hnd, ty) in enumerate(t.textures):
            mt.append("tex %d %d %s" % (32 + k, hnd, ty))
        for off, sb in sorted(t.sbufs.items(), key=lambda x: x[1]["index"]):
            mt.append("sbuf %d %d %d" % (48 + sb["index"], off, int(sb["written"])))
        for i in sorted(t.in_attrs):
            mt.append("in %d" % i)
        for i in sorted(t.out_attrs):
            mt.append("out %d" % i)
        mt.append("omap %u %d" % (t.omap_targets, int(t.omap_depth)))
        if t.compute:
            mt.append("lmem %d" % (t.lmem_bytes if t.uses_lmem else 0))
        if t.unsupported:
            mt.append("unsupported %d" % sum(t.unsupported.values()))
        open(os.path.join(outdir, "%s.meta" % h), "w").write("\n".join(mt) + "\n")
        for k, v in t.unsupported.items():
            total_unsup[k] = total_unsup.get(k, 0) + v
        print("%s: %s, %d instructions, %d cbufs, %d textures%s" % (h, "compute" if t.compute else STAGE_NAMES.get(t.stage), len(t.insts), len(t.cbufs),
              len(t.textures), ("  UNSUPPORTED: %s" % t.unsupported) if t.unsupported else ""))
    if total_unsup:
        print("unsupported overall:", total_unsup)


if __name__ == "__main__":
    main()
