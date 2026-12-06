"""arm2c - translate one AArch64 instruction (capstone detail) into C operating on Ctx *c.

Control flow (B, BL, BR, BLR, RET, CBZ, TBZ, B.cond) is handled by the function emitter
(nxrecomp.py); this module handles every data-processing / memory / system / FP / SIMD
instruction.  Unknown instructions raise Unimpl.
"""
import re

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
from capstone import arm64 as A


class Unimpl(Exception):
    pass


CC = [None, "EQ", "NE", "HS", "LO", "MI", "PL", "VS", "VC", "HI", "LS", "GE", "LT", "GT", "LE", "AL", "AL"]
VAS = {A.ARM64_VAS_16B: (8, 16), A.ARM64_VAS_8B: (8, 8), A.ARM64_VAS_4B: (8, 4), A.ARM64_VAS_1B: (8, 1),
       A.ARM64_VAS_8H: (16, 8), A.ARM64_VAS_4H: (16, 4), A.ARM64_VAS_2H: (16, 2), A.ARM64_VAS_1H: (16, 1),
       A.ARM64_VAS_4S: (32, 4), A.ARM64_VAS_2S: (32, 2), A.ARM64_VAS_1S: (32, 1),
       A.ARM64_VAS_2D: (64, 2), A.ARM64_VAS_1D: (64, 1), A.ARM64_VAS_1Q: (128, 1)}
VAS_BY_TEXT = {(16, "b"): A.ARM64_VAS_16B, (8, "b"): A.ARM64_VAS_8B, (4, "b"): A.ARM64_VAS_4B, (1, "b"): A.ARM64_VAS_1B,
               (8, "h"): A.ARM64_VAS_8H, (4, "h"): A.ARM64_VAS_4H, (2, "h"): A.ARM64_VAS_2H, (1, "h"): A.ARM64_VAS_1H,
               (4, "s"): A.ARM64_VAS_4S, (2, "s"): A.ARM64_VAS_2S, (1, "s"): A.ARM64_VAS_1S,
               (2, "d"): A.ARM64_VAS_2D, (1, "d"): A.ARM64_VAS_1D, (1, "q"): A.ARM64_VAS_1Q}
EXT_T = {1: "uint8_t", 2: "uint16_t", 3: "uint32_t", 4: "uint64_t", 5: "int8_t", 6: "int16_t", 7: "int32_t", 8: "int64_t"}
SFT_LSL, SFT_MSL, SFT_LSR, SFT_ASR, SFT_ROR = 1, 2, 3, 4, 5
RX = re.compile(r"^([xwbhsdqv])(\d+)$")
SYSREG = {0xDE82: "c->tpidr", 0xDE83: "c->tpidrro", 0xDA20: "c->fpcr", 0xDA21: "c->fpsr"}
SYSREG_NZCV = 0xDA10


def U(w): return f"uint{w}_t"
def S(w): return f"int{w}_t"
def M(w): return (1 << w) - 1
def FT(w): return {16: "_Float16", 32: "float", 64: "double"}[w]


def make_cs():
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    cs.detail = True
    return cs


class Op:
    __slots__ = ("t", "name", "k", "n", "w", "imm", "fp", "sh", "ext", "vas", "vidx", "base", "index", "disp", "sys")

    def __init__(self, insn, o):
        self.sh = (o.shift.type, o.shift.value) if o.shift.type else None
        self.ext = o.ext
        self.vas = o.vas
        self.vidx = o.vector_index if o.vector_index != -1 else None
        self.k = None
        if o.type == A.ARM64_OP_REG:
            self.t = "r"
            self.name = insn.reg_name(o.reg)
            self.k, self.n, self.w = parse_reg(self.name)
        elif o.type == A.ARM64_OP_IMM or o.type == A.ARM64_OP_CIMM:
            self.t = "i"
            self.imm = o.imm
        elif o.type == A.ARM64_OP_FP:
            self.t = "fp"
            self.fp = o.fp
        elif o.type == A.ARM64_OP_MEM:
            self.t = "m"
            self.base = parse_reg(insn.reg_name(o.mem.base)) if o.mem.base else None
            self.index = parse_reg(insn.reg_name(o.mem.index)) if o.mem.index else None
            self.disp = o.mem.disp
        else:
            self.t = "sys"
            self.sys = getattr(o, "sys", None)
            if self.sys is None:
                try:
                    self.sys = o.value.sys
                except Exception:
                    self.sys = 0


def parse_reg(nm):
    fixed = {"xzr": ("z", 0, 64), "wzr": ("z", 0, 32), "sp": ("x", 31, 64), "wsp": ("x", 31, 32),
             "fp": ("x", 29, 64), "lr": ("x", 30, 64)}
    if nm in fixed:
        return fixed[nm]
    m = RX.match(nm)
    if not m:
        raise Unimpl(f"register {nm}")
    k, n = m.group(1), int(m.group(2))
    if k == "x":
        return ("x", n, 64)
    if k == "w":
        return ("x", n, 32)
    if k == "v":
        return ("v", n, 128)
    return ("f", n, {"b": 8, "h": 16, "s": 32, "d": 64, "q": 128}[k])


# ====================================================================== translator
class Tr:
    def __init__(self):
        self.tab = {}
        for name in dir(self):
            if name.startswith("i_"):
                self.tab[name[2:]] = getattr(self, name)

    # ------------------------------------------------------------------ gpr access
    def R(self, o, w=None):
        """read GPR operand at its own width (or forced width w)"""
        k, n, ow = o.k, o.n, o.w
        w = w or ow
        if k == "z":
            return f"(({U(w)})0)"
        if k != "x":
            raise Unimpl("expected gpr")
        return f"c->x[{n}]" if w == 64 else f"((uint32_t)c->x[{n}])"

    def W(self, o, e):
        k, n, w = o.k, o.n, o.w
        if k == "z":
            return f"(void)({e});"
        if k != "x":
            raise Unimpl("expected gpr dst")
        return f"c->x[{n}] = (uint64_t)({e});" if w == 64 else f"c->x[{n}] = (uint32_t)({e});"

    def val(self, o, w):
        """second operand with optional shift / extend, typed at width w"""
        u, s = U(w), S(w)
        if o.t == "i":
            v = o.imm
            if o.sh and o.sh[0] == SFT_LSL:
                v <<= o.sh[1]
            return f"(({u}){v & M(w):#x}ULL)"
        base = self.R(o)
        if o.ext:
            e = f"(({u})({s})({EXT_T[o.ext]})({base}))"
            if o.sh and o.sh[1]:
                e = f"(({u})({e} << {o.sh[1]}))"
            return e
        if o.sh and o.sh[1]:
            t, n = o.sh
            if t == SFT_LSL:
                return f"(({u})(({u}){base} << {n}))"
            if t == SFT_LSR:
                return f"(({u}){base} >> {n})"
            if t == SFT_ASR:
                return f"(({u})(({s}){base} >> {n}))"
            if t == SFT_ROR:
                return f"ROR{w}({base}, {n})"
            raise Unimpl("shift type")
        return f"(({u}){base})"

    def cond(self, insn):
        return f"C_{CC[insn.cc]}"

    # ------------------------------------------------------------------ entry
    def translate(self, insn, pc):
        ops = [Op(insn, o) for o in insn.operands]
        mn = insn.mnemonic
        # capstone omits the arrangement on some element operands (e.g. "mov w10, v20.s[0]"): recover it from text
        vecs = [o for o in ops if o.t == "r" and o.k == "v"]
        if any(not o.vas for o in vecs):
            txt = re.findall(r"v\d+\.(\d*)([bhsdq])", insn.op_str)
            if len(txt) == len(vecs):
                for o, (cnt, el) in zip(vecs, txt):
                    if not o.vas:
                        o.vas = VAS_BY_TEXT[(int(cnt) if cnt else 1, el)]
        # lane lists "{v0.s, v1.s}[3]": capstone puts the index on one register only
        if vecs and "}[" in insn.op_str:
            m = re.search(r"\}\[\s*#?(0x[0-9a-fA-F]+|\d+)\s*\]", insn.op_str)
            if not m:
                raise Unimpl("%s/lane:%s" % (mn, insn.op_str))
            for o in vecs:
                o.vidx = int(m.group(1), 0)
        f = self.tab.get(mn.replace(".", "_"))
        self.insn, self.pc = insn, pc
        if f is None:
            if any(o.t == "r" and o.k in ("v", "f") for o in ops):
                return self.simd(ops)
            raise Unimpl(mn)
        return f(ops)

    # ================================================================== integer
    def _addsub(self, ops, sub, setf, carry=False):
        d, a = ops[0], ops[1]
        if a.k in ("f", "v") or d.k in ("f", "v"):
            return self.simd(ops)
        w = d.w if d.k != "z" else a.w
        if d.k == "z" and d.w:
            w = d.w
        av = self.R(a, w) if a.w == w else f"(({U(w)}){self.R(a)})"
        bv = self.val(ops[2], w)
        if sub:
            bv = f"(({U(w)})~{bv})"
        ci = ("c->cf" if carry else ("1" if sub else "0"))
        if setf:
            return f"{{ {U(w)} r = ADDF{w}(c, {av}, {bv}, {ci}); {self.W(d, 'r')} }}"
        return f"{{ {U(w)} r = ({U(w)})({av} + {bv} + {ci}); {self.W(d, 'r')} }}"

    def i_add(self, o): return self._addsub(o, False, False)
    def i_adds(self, o): return self._addsub(o, False, True)
    def i_sub(self, o): return self._addsub(o, True, False)
    def i_subs(self, o): return self._addsub(o, True, True)
    def i_adc(self, o): return self._addsub(o, False, False, True)
    def i_adcs(self, o): return self._addsub(o, False, True, True)
    def i_sbc(self, o): return self._addsub(o, True, False, True)
    def i_sbcs(self, o): return self._addsub(o, True, True, True)

    def _cmp(self, ops, sub):
        a = ops[0]
        w = a.w
        bv = self.val(ops[1], w)
        if sub:
            bv = f"(({U(w)})~{bv})"
        return f"ADDF{w}(c, {self.R(a)}, {bv}, {1 if sub else 0});"

    def i_cmp(self, o): return self._cmp(o, True)
    def i_cmn(self, o): return self._cmp(o, False)

    def _neg(self, ops, setf, carry=False):
        d = ops[0]
        w = d.w
        bv = f"(({U(w)})~{self.val(ops[1], w)})"
        ci = "c->cf" if carry else "1"
        if setf:
            return f"{{ {U(w)} r = ADDF{w}(c, 0, {bv}, {ci}); {self.W(d, 'r')} }}"
        return f"{{ {U(w)} r = ({U(w)})({bv} + {ci}); {self.W(d, 'r')} }}"

    def i_neg(self, o):
        if o[0].k in ("f", "v"):
            return self.simd(o)
        return self._neg(o, False)
    def i_negs(self, o): return self._neg(o, True)
    def i_ngc(self, o): return self._neg(o, False, True)
    def i_ngcs(self, o): return self._neg(o, True, True)

    def _logic(self, ops, fmt, setf=False):
        d = ops[0]
        if d.k in ("f", "v"):
            return self.simd(ops)
        w = d.w
        a = self.R(ops[1])
        b = self.val(ops[2], w)
        e = fmt.format(a=a, b=b, u=U(w))
        if setf:
            return f"{{ {U(w)} r = LOGF{w}(c, ({U(w)})({e})); {self.W(d, 'r')} }}"
        return f"{{ {U(w)} r = ({U(w)})({e}); {self.W(d, 'r')} }}"

    def i_and(self, o): return self._logic(o, "{a} & {b}")
    def i_ands(self, o): return self._logic(o, "{a} & {b}", True)
    def i_orr(self, o): return self._logic(o, "{a} | {b}")
    def i_eor(self, o): return self._logic(o, "{a} ^ {b}")
    def i_bic(self, o): return self._logic(o, "{a} & ({u})~{b}")
    def i_bics(self, o): return self._logic(o, "{a} & ({u})~{b}", True)
    def i_orn(self, o): return self._logic(o, "{a} | ({u})~{b}")
    def i_eon(self, o): return self._logic(o, "{a} ^ ({u})~{b}")

    def i_tst(self, ops):
        w = ops[0].w
        return f"LOGF{w}(c, ({U(w)})({self.R(ops[0])} & {self.val(ops[1], w)}));"

    def i_mvn(self, ops):
        d = ops[0]
        if d.k in ("f", "v"):
            return self.simd(ops)
        return self.W(d, f"({U(d.w)})~{self.val(ops[1], d.w)}")

    def i_mov(self, ops):
        d, s = ops
        if d.k in ("f", "v") or s.k in ("f", "v"):
            return self.simd_mov(ops)
        if s.t == "i":
            return self.W(d, f"{s.imm & M(d.w):#x}ULL")
        return self.W(d, self.R(s))

    def i_movz(self, ops):
        d, s = ops
        sh = s.sh[1] if s.sh else 0
        return self.W(d, f"{(s.imm << sh) & M(d.w):#x}ULL")

    def i_movn(self, ops):
        d, s = ops
        sh = s.sh[1] if s.sh else 0
        return self.W(d, f"{(~(s.imm << sh)) & M(d.w):#x}ULL")

    def i_movk(self, ops):
        d, s = ops
        sh = s.sh[1] if s.sh else 0
        w = d.w
        keep = M(w) & ~(0xFFFF << sh)
        return self.W(d, f"(({self.R(d)} & {keep:#x}ULL) | {(s.imm << sh):#x}ULL)")

    def _shift(self, ops, kind):
        d, a, b = ops
        if d.k in ("f", "v"):
            return self.simd(ops)
        w = d.w
        av = self.R(a)
        if b.t == "i":
            n = b.imm
            if n == 0:
                return self.W(d, av)
        else:
            n = f"({self.R(b)} & {w - 1})"
        if kind == "lsl":
            e = f"({U(w)})({av} << {n})"
        elif kind == "lsr":
            e = f"({U(w)})({av} >> {n})"
        elif kind == "asr":
            e = f"({U(w)})(({S(w)}){av} >> {n})"
        else:
            e = f"ROR{w}({av}, {n})"
        return self.W(d, e)

    def i_lsl(self, o): return self._shift(o, "lsl")
    def i_lsr(self, o): return self._shift(o, "lsr")
    def i_asr(self, o): return self._shift(o, "asr")
    def i_ror(self, o): return self._shift(o, "ror")
    i_lslv, i_lsrv, i_asrv, i_rorv = i_lsl, i_lsr, i_asr, i_ror

    # multiply / divide
    def _mul(self, ops, fmt):
        d = ops[0]
        if d.k in ("f", "v"):
            return self.simd(ops)
        w = d.w
        r = [self.R(x) for x in ops[1:]]
        return self.W(d, "(" + fmt.format(*r, u=U(w)) + ")")

    def i_mul(self, o): return self._mul(o, "({u})({0} * {1})")
    def i_mneg(self, o): return self._mul(o, "({u})(0 - ({u})({0} * {1}))")
    def i_madd(self, o): return self._mul(o, "({u})({2} + ({u})({0} * {1}))")
    def i_msub(self, o): return self._mul(o, "({u})({2} - ({u})({0} * {1}))")

    def _mull(self, ops, signed, acc=None):
        d = ops[0]
        if d.k in ("f", "v"):
            return self.simd(ops)
        t = "int64_t)(int32_t" if signed else "uint64_t)(uint32_t"
        p = f"(uint64_t)((({t}){self.R(ops[1])}) * (({t}){self.R(ops[2])}))"
        if acc == "+":
            p = f"({self.R(ops[3])} + {p})"
        elif acc == "-":
            p = f"({self.R(ops[3])} - {p})"
        elif acc == "neg":
            p = f"(0 - {p})"
        return self.W(d, p)

    def i_smull(self, o): return self._mull(o, True)
    def i_umull(self, o): return self._mull(o, False)
    def i_smaddl(self, o): return self._mull(o, True, "+")
    def i_umaddl(self, o): return self._mull(o, False, "+")
    def i_smsubl(self, o): return self._mull(o, True, "-")
    def i_umsubl(self, o): return self._mull(o, False, "-")
    def i_smnegl(self, o): return self._mull(o, True, "neg")
    def i_umnegl(self, o): return self._mull(o, False, "neg")
    def i_smulh(self, o): return self.W(o[0], f"MULH_S((int64_t){self.R(o[1])}, (int64_t){self.R(o[2])})")
    def i_umulh(self, o): return self.W(o[0], f"MULH_U({self.R(o[1])}, {self.R(o[2])})")

    def i_udiv(self, o):
        w = o[0].w
        return self.W(o[0], f"UDIV{w}({self.R(o[1])}, {self.R(o[2])})")

    def i_sdiv(self, o):
        w = o[0].w
        return self.W(o[0], f"({U(w)})SDIV{w}(({S(w)}){self.R(o[1])}, ({S(w)}){self.R(o[2])})")

    # conditional select
    def _csel(self, ops, fmt):
        d = ops[0]
        w = d.w
        cnd = self.cond(self.insn)
        a, b = self.R(ops[1]), self.R(ops[2])
        return self.W(d, f"({cnd} ? ({U(w)}){a} : ({U(w)})({fmt.format(b=b, u=U(w))}))")

    def i_csel(self, o):
        if o[0].k == "f":
            return self.i_fcsel(o)
        return self._csel(o, "{b}")
    def i_csinc(self, o): return self._csel(o, "{b} + 1")
    def i_csinv(self, o): return self._csel(o, "~{b}")
    def i_csneg(self, o): return self._csel(o, "0 - {b}")

    def i_cset(self, o): return self.W(o[0], f"({self.cond(self.insn)} ? 1 : 0)")
    def i_csetm(self, o): return self.W(o[0], f"({self.cond(self.insn)} ? ({U(o[0].w)})~({U(o[0].w)})0 : 0)")

    def _cun(self, ops, fmt):
        d, a = ops[0], self.R(ops[1])
        u = U(d.w)
        return self.W(d, f"({self.cond(self.insn)} ? ({u})({fmt.format(a=a, u=u)}) : ({u}){a})")

    def i_cinc(self, o): return self._cun(o, "{a} + 1")
    def i_cinv(self, o): return self._cun(o, "~{a}")
    def i_cneg(self, o): return self._cun(o, "0 - {a}")

    def _ccmp(self, ops, sub):
        a = ops[0]
        w = a.w
        bv = self.val(ops[1], w)
        if sub:
            bv = f"(({U(w)})~{bv})"
        nzcv = ops[2].imm
        return f"if ({self.cond(self.insn)}) ADDF{w}(c, {self.R(a)}, {bv}, {1 if sub else 0}); else SETNZCV(c, {nzcv});"

    def i_ccmp(self, o): return self._ccmp(o, True)
    def i_ccmn(self, o): return self._ccmp(o, False)

    # bitfield
    def _bf(self, d, e):
        return self.W(d, e)

    def i_ubfx(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        return self.W(d, f"(({U(w)}){self.R(s)} >> {lsb}) & {M(wd):#x}ULL")

    def i_sbfx(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        sh = w - wd
        return self.W(d, f"({U(w)})((({S(w)})(({U(w)})({self.R(s)} >> {lsb}) << {sh})) >> {sh})")

    def i_ubfiz(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        return self.W(d, f"({U(w)})((({U(w)}){self.R(s)} & {M(wd):#x}ULL) << {lsb})")

    def i_sbfiz(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        sh = w - wd
        return self.W(d, f"({U(w)})(({U(w)})((({S(w)})(({U(w)}){self.R(s)} << {sh})) >> {sh}) << {lsb})")

    def i_bfi(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        m = M(wd) << lsb
        return self.W(d, f"({U(w)})(({self.R(d)} & {M(w) & ~m:#x}ULL) | ((({U(w)}){self.R(s)} << {lsb}) & {m:#x}ULL))")

    def i_bfxil(self, o):
        d, s, lsb, wd = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        return self.W(d, f"({U(w)})(({self.R(d)} & {M(w) & ~M(wd):#x}ULL) | ((({U(w)}){self.R(s)} >> {lsb}) & {M(wd):#x}ULL))")

    def i_bfc(self, o):
        d, lsb, wd = o[0], o[1].imm, o[2].imm
        w = d.w
        return self.W(d, f"({U(w)})({self.R(d)} & {M(w) & ~(M(wd) << lsb):#x}ULL)")

    def _bfm_generic(self, o, kind):
        d, s, immr, imms = o[0], o[1], o[2].imm, o[3].imm
        w = d.w
        if imms >= immr:  # extract
            wd, lsb = imms - immr + 1, immr
            fake = [d, s, type("I", (), {"imm": lsb})(), type("I", (), {"imm": wd})()]
            return {"u": self.i_ubfx, "s": self.i_sbfx, "b": self.i_bfxil}[kind](fake)
        wd, lsb = imms + 1, w - immr
        fake = [d, s, type("I", (), {"imm": lsb})(), type("I", (), {"imm": wd})()]
        return {"u": self.i_ubfiz, "s": self.i_sbfiz, "b": self.i_bfi}[kind](fake)

    def i_ubfm(self, o): return self._bfm_generic(o, "u")
    def i_sbfm(self, o): return self._bfm_generic(o, "s")
    def i_bfm(self, o): return self._bfm_generic(o, "b")

    def _ext(self, o, t):
        d = o[0]
        return self.W(d, f"({U(d.w)})({S(d.w)})({t})({self.R(o[1])})")

    def i_sxtb(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self._ext(o, "int8_t")
    def i_sxth(self, o): return self._ext(o, "int16_t")
    def i_sxtw(self, o): return self._ext(o, "int32_t")
    def i_uxtb(self, o): return self._ext(o, "uint8_t")
    def i_uxth(self, o): return self._ext(o, "uint16_t")

    def i_extr(self, o):
        d, a, b, lsb = o[0], o[1], o[2], o[3].imm
        w = d.w
        if lsb == 0:
            return self.W(d, self.R(b))
        return self.W(d, f"({U(w)})(({self.R(b)} >> {lsb}) | ({self.R(a)} << {w - lsb}))")

    def i_clz(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self.W(o[0], f"CLZ{o[0].w}({self.R(o[1])})")

    def i_cls(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self.W(o[0], f"CLS{o[0].w}({self.R(o[1])})")

    def i_rbit(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self.W(o[0], f"RBIT{o[0].w}({self.R(o[1])})")

    def i_rev(self, o):
        w = o[0].w
        return self.W(o[0], f"__builtin_bswap{w}({self.R(o[1])})")

    def i_rev16(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self.W(o[0], f"REV16_{o[0].w}({self.R(o[1])})")

    def i_rev32(self, o):
        if o[0].k == "v":
            return self.simd(o)
        return self.W(o[0], f"REV32_64({self.R(o[1])})")

    def i_rev64(self, o): return self.simd(o)

    def _crc(self, o, size, castag):
        d, acc, data = o
        return self.W(d, f"CRC32_{castag}({self.R(acc)}, (uint64_t){self.R(data)}, {size * 8})")

    def i_crc32b(self, o): return self._crc(o, 1, "ISO")
    def i_crc32h(self, o): return self._crc(o, 2, "ISO")
    def i_crc32w(self, o): return self._crc(o, 4, "ISO")
    def i_crc32x(self, o): return self._crc(o, 8, "ISO")
    def i_crc32cb(self, o): return self._crc(o, 1, "C")
    def i_crc32ch(self, o): return self._crc(o, 2, "C")
    def i_crc32cw(self, o): return self._crc(o, 4, "C")
    def i_crc32cx(self, o): return self._crc(o, 8, "C")

    def i_adr(self, o): return self.W(o[0], f"{o[1].imm:#x}ULL")
    i_adrp = i_adr

    # ================================================================== memory
    def addr(self, ops, mi):
        """returns (ea_expr, writeback_stmt) for MEM operand ops[mi]"""
        m = ops[mi]
        if m.t == "i":  # literal
            return f"{m.imm:#x}ULL", ""
        if m.base is None:
            raise Unimpl("mem without base")
        b = f"c->x[{m.base[1]}]"
        if m.index:
            ik, inn, iw = m.index
            iv = "0" if ik == "z" else (f"c->x[{inn}]" if iw == 64 else f"(uint32_t)c->x[{inn}]")
            if m.ext:
                iv = f"((uint64_t)(int64_t)({EXT_T[m.ext]})({iv}))"
            else:
                iv = f"((uint64_t){iv})"
            if m.sh and m.sh[1]:
                iv = f"({iv} << {m.sh[1]})"
            return f"({b} + {iv})", ""
        post = ops[mi + 1] if len(ops) > mi + 1 else None
        if self.insn.writeback:
            if post is not None:
                inc = f"{post.imm & M(64):#x}ULL" if post.t == "i" else self.R(post)
                return f"{b}", f"{b} += {inc};"
            return f"({b} + (uint64_t){m.disp}LL)", f"{b} = ea;"
        if post is not None and post.t == "i" and self.insn.mnemonic.startswith(("ld", "st")) and m.disp == 0:
            # capstone sometimes reports post-index without the writeback flag
            return f"{b}", f"{b} += {post.imm & M(64):#x}ULL;"
        return f"({b} + (uint64_t){m.disp}LL)", ""

    def _ldst_val_reg(self, r, size, signed):
        """C expr loading `size` bytes at ea into a value suitable for writing reg r"""
        if signed:
            return f"({U(r.w)})({S(r.w)})({S(size * 8)})RD{size * 8}(ea)"
        return f"RD{size * 8}(ea)"

    def _load(self, ops, size=None, signed=False):
        r = ops[0]
        mi = next(i for i, x in enumerate(ops) if x.t == "m" or (i == 1 and x.t == "i"))
        ea, wb = self.addr(ops, mi)
        if r.k in ("f",):
            size = r.w // 8
            body = f"LDV(c, {r.n}, ea, {size});"
        else:
            size = size or r.w // 8
            body = self.W(r, self._ldst_val_reg(r, size, signed))
        return f"{{ uint64_t ea = {ea}; {body} {wb} }}"

    def _store(self, ops, size=None):
        r = ops[0]
        mi = next(i for i, x in enumerate(ops) if x.t == "m")
        ea, wb = self.addr(ops, mi)
        if r.k == "f":
            body = f"STV(c, {r.n}, ea, {r.w // 8});"
        else:
            size = size or r.w // 8
            body = f"WR{size * 8}(ea, (uint{size * 8}_t){self.R(r)});"
        return f"{{ uint64_t ea = {ea}; {body} {wb} }}"

    def i_ldr(self, o): return self._load(o)
    i_ldur = i_ldr
    def i_ldar(self, o): return self._load(o) + " __atomic_thread_fence(__ATOMIC_ACQUIRE);"
    i_ldapr = i_ldar
    def i_ldrb(self, o): return self._load(o, 1)
    i_ldurb = i_ldrb
    def i_ldarb(self, o): return self._load(o, 1) + " __atomic_thread_fence(__ATOMIC_ACQUIRE);"
    def i_ldrh(self, o): return self._load(o, 2)
    i_ldurh = i_ldrh
    def i_ldarh(self, o): return self._load(o, 2) + " __atomic_thread_fence(__ATOMIC_ACQUIRE);"
    def i_ldrsb(self, o): return self._load(o, 1, True)
    i_ldursb = i_ldrsb
    def i_ldrsh(self, o): return self._load(o, 2, True)
    i_ldursh = i_ldrsh
    def i_ldrsw(self, o): return self._load(o, 4, True)
    i_ldursw = i_ldrsw

    def i_str(self, o): return self._store(o)
    i_stur = i_str
    def i_stlr(self, o): return "__atomic_thread_fence(__ATOMIC_RELEASE); " + self._store(o)
    def i_strb(self, o): return self._store(o, 1)
    i_sturb = i_strb
    def i_stlrb(self, o): return "__atomic_thread_fence(__ATOMIC_RELEASE); " + self._store(o, 1)
    def i_strh(self, o): return self._store(o, 2)
    i_sturh = i_strh
    def i_stlrh(self, o): return "__atomic_thread_fence(__ATOMIC_RELEASE); " + self._store(o, 2)

    def _ldp(self, ops, signed=False):
        r1, r2 = ops[0], ops[1]
        ea, wb = self.addr(ops, 2)
        if r1.k == "f":
            sz = r1.w // 8
            return f"{{ uint64_t ea = {ea}; LDV(c, {r1.n}, ea, {sz}); LDV(c, {r2.n}, ea + {sz}, {sz}); {wb} }}"
        sz = 4 if signed else r1.w // 8
        if signed:
            l1 = f"(uint64_t)(int64_t)(int32_t)RD32(ea)"
            l2 = f"(uint64_t)(int64_t)(int32_t)RD32(ea + 4)"
        else:
            l1, l2 = f"RD{sz * 8}(ea)", f"RD{sz * 8}(ea + {sz})"
        t = U(64 if signed else r1.w)
        return f"{{ uint64_t ea = {ea}; {t} v1 = {l1}, v2 = {l2}; {self.W(r1, 'v1')} {self.W(r2, 'v2')} {wb} }}"

    def i_ldp(self, o): return self._ldp(o)
    i_ldnp = i_ldp
    def i_ldpsw(self, o): return self._ldp(o, True)

    def i_stp(self, ops):
        r1, r2 = ops[0], ops[1]
        ea, wb = self.addr(ops, 2)
        if r1.k == "f":
            sz = r1.w // 8
            return f"{{ uint64_t ea = {ea}; STV(c, {r1.n}, ea, {sz}); STV(c, {r2.n}, ea + {sz}, {sz}); {wb} }}"
        sz = r1.w // 8
        b = sz * 8
        return (f"{{ uint64_t ea = {ea}; uint{b}_t v1 = {self.R(r1)}, v2 = {self.R(r2)}; "
                f"WR{b}(ea, v1); WR{b}(ea + {sz}, v2); {wb} }}")
    i_stnp = i_stp

    # exclusives
    def _ldx(self, ops, size, acq):
        r = ops[0]
        ea, _ = self.addr(ops, 1)
        f = " __atomic_thread_fence(__ATOMIC_ACQUIRE);" if acq else ""
        return f"{{ uint64_t ea = {ea}; {self.W(r, f'LDX{size}(c, ea)')}{f} }}"

    def _stx(self, ops, size, rel):
        st, r = ops[0], ops[1]
        ea, _ = self.addr(ops, 2)
        f = "__atomic_thread_fence(__ATOMIC_RELEASE); " if rel else ""
        return f"{f}{{ uint64_t ea = {ea}; uint32_t s = STX{size}(c, ea, (uint{size * 8}_t){self.R(r)}); {self.W(st, 's')} }}"

    def i_ldxr(self, o): return self._ldx(o, o[0].w // 8, False)
    def i_ldaxr(self, o): return self._ldx(o, o[0].w // 8, True)
    def i_ldxrb(self, o): return self._ldx(o, 1, False)
    def i_ldaxrb(self, o): return self._ldx(o, 1, True)
    def i_ldxrh(self, o): return self._ldx(o, 2, False)
    def i_ldaxrh(self, o): return self._ldx(o, 2, True)
    def i_stxr(self, o): return self._stx(o, o[1].w // 8, False)
    def i_stlxr(self, o): return self._stx(o, o[1].w // 8, True)
    def i_stxrb(self, o): return self._stx(o, 1, False)
    def i_stlxrb(self, o): return self._stx(o, 1, True)
    def i_stxrh(self, o): return self._stx(o, 2, False)
    def i_stlxrh(self, o): return self._stx(o, 2, True)

    def _ldxp(self, ops, acq):
        r1, r2 = ops[0], ops[1]
        ea, _ = self.addr(ops, 2)
        sz = r1.w // 8
        t = U(r1.w)
        f = " __atomic_thread_fence(__ATOMIC_ACQUIRE);" if acq else ""
        return f"{{ uint64_t ea = {ea}; {t} lo, hi; LDXP{sz}(c, ea, &lo, &hi); {self.W(r1, 'lo')} {self.W(r2, 'hi')}{f} }}"

    def _stxp(self, ops, rel):
        st, r1, r2 = ops[0], ops[1], ops[2]
        ea, _ = self.addr(ops, 3)
        sz = r1.w // 8
        f = "__atomic_thread_fence(__ATOMIC_RELEASE); " if rel else ""
        return f"{f}{{ uint64_t ea = {ea}; uint32_t s = STXP{sz}(c, ea, {self.R(r1)}, {self.R(r2)}); {self.W(st, 's')} }}"

    def i_ldxp(self, o): return self._ldxp(o, False)
    def i_ldaxp(self, o): return self._ldxp(o, True)
    def i_stxp(self, o): return self._stxp(o, False)
    def i_stlxp(self, o): return self._stxp(o, True)

    # ================================================================== system
    def i_nop(self, o): return ";"
    i_yield = i_hint = i_prfm = i_prfum = i_sev = i_sevl = i_wfe = i_wfi = i_nop
    def i_dmb(self, o): return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"
    i_dsb = i_isb = i_dmb
    def i_clrex(self, o): return "c->excl_size = 0;"

    def i_svc(self, o): return f"rt_svc(c, {o[0].imm});"
    def i_brk(self, o): return f"rt_trap(c, {self.pc:#x}ULL, {int.from_bytes(self.insn.bytes, 'little'):#x});"
    i_hlt = i_udf = i_brk

    def i_mrs(self, o):
        d, s = o
        if s.sys == SYSREG_NZCV:
            return self.W(d, "GETNZCV(c)")
        if s.sys in SYSREG:
            return self.W(d, SYSREG[s.sys])
        return self.W(d, f"rt_sysreg_read(c, {s.sys:#x})")

    def i_msr(self, o):
        s, v = o
        if v.t != "r":
            raise Unimpl("msr imm")
        if s.sys == SYSREG_NZCV:
            return f"PUTNZCV(c, {self.R(v)});"
        if s.sys in SYSREG:
            return f"{SYSREG[s.sys]} = {self.R(v)};"
        return f"rt_sysreg_write(c, {s.sys:#x}, {self.R(v)});"

    def i_dc(self, o):
        txt = self.insn.op_str
        r = o[-1]
        if txt.startswith("zva"):
            return f"memset(HM({self.R(r)} & ~63ULL), 0, 64);"
        return ";"  # cache maintenance: no-op on host
    i_ic = i_tlbi = i_sys = i_dc

    # ================================================================== scalar FP
    def F(self, o):
        """read scalar FP/SIMD register as typed value"""
        if o.k == "v" and o.vidx is not None:
            es, _ = VAS[o.vas]
            return f"c->v[{o.n}].{fld('f', es)}[{o.vidx}]"
        if o.k != "f":
            raise Unimpl("expected fp reg")
        return f"c->v[{o.n}].{fld('f', o.w)}[0]"

    def FW(self, o, e):
        t = FT(o.w)
        return f"{{ {t} r = ({t})({e}); V128 t_ = {{0}}; t_.{fld('f', o.w)}[0] = r; c->v[{o.n}] = t_; }}"

    def _fbin(self, ops, fmt):
        d = ops[0]
        if d.k == "v" or ops[1].k == "v" or (len(ops) > 2 and ops[2].k == "v"):
            return self.simd(ops)
        w = d.w
        if w == 16:
            raise Unimpl("half fp")
        sfx = "S" if w == 32 else "D"
        return self.FW(d, fmt.format(*[self.F(x) for x in ops[1:]], s=sfx, f="f" if w == 32 else ""))

    def i_fadd(self, o): return self._fbin(o, "{0} + {1}")
    def i_fsub(self, o): return self._fbin(o, "{0} - {1}")
    def i_fmul(self, o): return self._fbin(o, "{0} * {1}")
    def i_fdiv(self, o): return self._fbin(o, "{0} / {1}")
    def i_fnmul(self, o): return self._fbin(o, "-({0} * {1})")
    def i_fmax(self, o): return self._fbin(o, "FMAX{s}({0}, {1})")
    def i_fmin(self, o): return self._fbin(o, "FMIN{s}({0}, {1})")
    def i_fmaxnm(self, o): return self._fbin(o, "FMAXNM{s}({0}, {1})")
    def i_fminnm(self, o): return self._fbin(o, "FMINNM{s}({0}, {1})")
    def i_fabd(self, o): return self._fbin(o, "fabs{f}({0} - {1})")
    def i_fmadd(self, o): return self._fbin(o, "fma{f}({0}, {1}, {2})")
    def i_fmsub(self, o): return self._fbin(o, "fma{f}(-{0}, {1}, {2})")
    def i_fnmadd(self, o): return self._fbin(o, "fma{f}(-{0}, {1}, -{2})")
    def i_fnmsub(self, o): return self._fbin(o, "fma{f}({0}, {1}, -{2})")
    def i_fabs(self, o): return self._fbin(o, "fabs{f}({0})")
    def i_fneg(self, o): return self._fbin(o, "-{0}")
    def i_fsqrt(self, o): return self._fbin(o, "sqrt{f}({0})")
    def i_frintm(self, o): return self._fbin(o, "floor{f}({0})")
    def i_frintp(self, o): return self._fbin(o, "ceil{f}({0})")
    def i_frintz(self, o): return self._fbin(o, "trunc{f}({0})")
    def i_frinta(self, o): return self._fbin(o, "round{f}({0})")
    def i_frintn(self, o): return self._fbin(o, "nearbyint{f}({0})")
    def i_frinti(self, o): return self._fbin(o, "nearbyint{f}({0})")
    def i_frintx(self, o): return self._fbin(o, "rint{f}({0})")
    def i_fmulx(self, o): return self._fbin(o, "{0} * {1}")

    def i_fcmp(self, ops):
        a, b = ops
        bv = "0.0" if b.t in ("fp", "i") else self.F(b)
        return f"FCMP(c, (double){self.F(a)}, (double){bv});"
    i_fcmpe = i_fcmp

    def i_fccmp(self, ops):
        a, b, nz = ops[0], ops[1], ops[2].imm
        bv = "0.0" if b.t in ("fp", "i") else self.F(b)
        return f"if ({self.cond(self.insn)}) FCMP(c, (double){self.F(a)}, (double){bv}); else SETNZCV(c, {nz});"
    i_fccmpe = i_fccmp

    def i_fcsel(self, ops):
        d, a, b = ops
        return self.FW(d, f"{self.cond(self.insn)} ? {self.F(a)} : {self.F(b)}")

    def i_fcvt(self, ops):
        d, s = ops
        return self.FW(d, f"({FT(d.w)}){self.F(s)}")

    def i_fmov(self, ops):
        d, s = ops
        if d.k == "v" and d.vidx is None:  # vector immediate
            return self.simd(ops)
        if s.t == "fp":
            if d.k == "f":
                return self.FW(d, repr(float(s.fp)))
        if d.k == "x" or d.k == "z":  # fp -> gpr bits
            if s.k == "v":
                return self.W(d, f"c->v[{s.n}].u64[{s.vidx}]")
            return self.W(d, f"c->v[{s.n}].u{s.w}[0]")
        if s.k in ("x", "z"):  # gpr -> fp bits
            if d.k == "v":  # fmov v0.d[1], x1 : keeps low half
                return f"c->v[{d.n}].u64[{d.vidx}] = {self.R(s)};"
            return f"{{ V128 t_ = {{0}}; t_.u{d.w}[0] = (uint{d.w}_t){self.R(s)}; c->v[{d.n}] = t_; }}"
        if d.k == "f" and s.k == "f":
            return f"{{ V128 t_ = {{0}}; t_.u{d.w}[0] = c->v[{s.n}].u{d.w}[0]; c->v[{d.n}] = t_; }}"
        raise Unimpl("fmov form")

    def _icvt(self, ops, signed):  # scvtf/ucvtf
        d, s = ops[0], ops[1]
        if d.k == "v" or s.k in ("v", "f"):
            return self.simd(ops)
        t = S(s.w) if signed else U(s.w)
        e = f"({FT(d.w)})({t}){self.R(s)}"
        if len(ops) > 2:
            e = f"(({FT(d.w)})(({t}){self.R(s)}) / {float(1 << ops[2].imm)!r})"
        return self.FW(d, e)

    def i_scvtf(self, o): return self._icvt(o, True)
    def i_ucvtf(self, o): return self._icvt(o, False)

    def _fcvti(self, ops, signed, rnd):
        d, s = ops[0], ops[1]
        if d.k in ("v", "f"):
            return self.simd(ops)
        v = f"(double){self.F(s)}"
        if len(ops) > 2:
            v = f"({v} * {float(1 << ops[2].imm)!r})"
        v = {"z": f"trunc({v})", "m": f"floor({v})", "p": f"ceil({v})", "a": f"round({v})", "n": f"nearbyint({v})"}[rnd]
        f = f"CVT_{'S' if signed else 'U'}{d.w}"
        return self.W(d, f"({U(d.w)}){f}({v})")

    def i_fcvtzs(self, o): return self._fcvti(o, True, "z")
    def i_fcvtzu(self, o): return self._fcvti(o, False, "z")
    def i_fcvtms(self, o): return self._fcvti(o, True, "m")
    def i_fcvtmu(self, o): return self._fcvti(o, False, "m")
    def i_fcvtps(self, o): return self._fcvti(o, True, "p")
    def i_fcvtpu(self, o): return self._fcvti(o, False, "p")
    def i_fcvtas(self, o): return self._fcvti(o, True, "a")
    def i_fcvtau(self, o): return self._fcvti(o, False, "a")
    def i_fcvtns(self, o): return self._fcvti(o, True, "n")
    def i_fcvtnu(self, o): return self._fcvti(o, False, "n")

    # ================================================================== SIMD
    def simd(self, ops):
        from simd2c import simd_translate
        return simd_translate(self, ops)

    def simd_mov(self, ops):
        from simd2c import simd_mov
        return simd_mov(self, ops)

    def __getattr__(self, name):
        # any mnemonic not defined above is routed to the SIMD module (which raises Unimpl if unknown)
        if name.startswith("i_"):
            raise AttributeError(name)
        raise AttributeError(name)


def fld(kind, es):
    if kind == "f":
        return {16: "f16", 32: "f32", 64: "f64"}[es]
    return f"{kind}{es}"
