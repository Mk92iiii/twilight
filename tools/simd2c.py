"""simd2c - AdvSIMD (NEON) translation for arm2c.  Lane-loop C over V128 temporaries."""
from capstone import arm64 as A

from arm2c import VAS, Unimpl, U, S, FT, fld, M


def lanes(o):
    if o.k == "v":
        if not o.vas:
            raise Unimpl("vector reg without arrangement")
        return VAS[o.vas]
    if o.k == "f":
        return (o.w, 1)
    raise Unimpl("not a simd operand")


def T(kind, es):
    return FT(es) if kind == "f" else (U(es) if kind == "u" else S(es))


def finish(d, cnt, es, var="D"):
    nb = cnt * es // 8
    z = f" memset({var}.u8 + {nb}, 0, {16 - nb});" if nb < 16 else ""
    return f"{z} c->v[{d.n}] = {var};"


def fs(es):
    return {32: "S", 64: "D"}.get(es, "S")


def ff(es):
    return "f" if es == 32 else ""


# ------------------------------------------------------------------ element-wise engine
def elementwise(tr, ops, skind, dkind, expr, acc=False, src_es=None, src_off=None, dst_off="0", narrow_keep=False,
                srcs=None):
    d = ops[0]
    es, cnt = lanes(d)
    srcs = ops[1:] if srcs is None else srcs
    decl, vals = [], []
    for k, o in enumerate(srcs):
        if o.t == "i":
            vals.append(f"({o.imm})")
            continue
        if o.t == "fp":
            vals.append(repr(float(o.fp)))
            continue
        if o.k in ("x", "z"):
            vals.append(tr.R(o))
            continue
        ses = src_es[k] if src_es else lanes(o)[0]
        sk = skind[k] if isinstance(skind, (list, tuple)) else skind
        decl.append(f"V128 S{k} = c->v[{o.n}];")
        if o.k == "v" and o.vidx is not None:
            idx = str(o.vidx)
        else:
            off = src_off[k] if src_off else "0"
            idx = f"i + {off}" if off != "0" else "i"
        if o.k == "f":
            idx = "i" if cnt > 1 else "0"
        vals.append(f"S{k}.{fld(sk, ses)}[{idx}]")
    names = "abc"
    sk0 = skind[0] if isinstance(skind, (list, tuple)) else skind
    lane_decls = []
    for k, v in enumerate(vals):
        ses = (src_es[k] if src_es else (lanes(srcs[k])[0] if srcs[k].t == "r" and srcs[k].k in ("v", "f") else es))
        sk = skind[k] if isinstance(skind, (list, tuple)) else skind
        lane_decls.append(f"{T(sk, ses)} {names[k]} = ({T(sk, ses)}){v};")
    init = f"V128 D = c->v[{d.n}];" if (acc or narrow_keep) else "V128 D = {0};"
    dl = f"{T(dkind, es)} d = D.{fld(dkind, es)}[i + {dst_off}]; (void)d;" if acc else ""
    e = expr.format(E=es, U=U(es), S=S(es), F=FT(es) if es in (16, 32, 64) else "double", fs=fs(es), ff=ff(es),
                    U2=U(min(es * 2, 64)), S2=S(min(es * 2, 64)))
    body = (f"{{ {' '.join(decl)} {init} for (int i = 0; i < {cnt}; i++) {{ {' '.join(lane_decls)} {dl} "
            f"D.{fld(dkind, es)}[i + {dst_off}] = ({T(dkind, es)})({e}); }}")
    if narrow_keep:
        return body + f" c->v[{d.n}] = D; }}"
    return body + finish(d, cnt, es) + " }"


BIN = {  # mnemonic: (src kind, dst kind, expr, accumulate)
    "add": ("u", "u", "a + b", False), "sub": ("u", "u", "a - b", False), "mul": ("u", "u", "a * b", False),
    "mla": ("u", "u", "d + a * b", True), "mls": ("u", "u", "d - a * b", True),
    "fadd": ("f", "f", "a + b", False), "fsub": ("f", "f", "a - b", False), "fmul": ("f", "f", "a * b", False),
    "fdiv": ("f", "f", "a / b", False), "fmulx": ("f", "f", "a * b", False),
    "fmax": ("f", "f", "FMAX{fs}(a, b)", False), "fmin": ("f", "f", "FMIN{fs}(a, b)", False),
    "fmaxnm": ("f", "f", "FMAXNM{fs}(a, b)", False), "fminnm": ("f", "f", "FMINNM{fs}(a, b)", False),
    "fabd": ("f", "f", "fabs{ff}(a - b)", False),
    "fmla": ("f", "f", "fma{ff}(a, b, d)", True), "fmls": ("f", "f", "fma{ff}(-a, b, d)", True),
    "frecps": ("f", "f", "FRECPS{fs}(a, b)", False), "frsqrts": ("f", "f", "FRSQRTS{fs}(a, b)", False),
    "smax": ("s", "s", "a > b ? a : b", False), "smin": ("s", "s", "a < b ? a : b", False),
    "umax": ("u", "u", "a > b ? a : b", False), "umin": ("u", "u", "a < b ? a : b", False),
    "sabd": ("s", "u", "a > b ? (int64_t)a - b : (int64_t)b - a", False),
    "uabd": ("u", "u", "a > b ? a - b : b - a", False),
    "saba": ("s", "u", "d + (a > b ? (int64_t)a - b : (int64_t)b - a)", True),
    "uaba": ("u", "u", "d + (a > b ? a - b : b - a)", True),
    "cmeq": ("u", "u", "-(a == b)", False), "cmtst": ("u", "u", "-((a & b) != 0)", False),
    "cmge": ("s", "u", "-(a >= b)", False), "cmgt": ("s", "u", "-(a > b)", False),
    "cmle": ("s", "u", "-(a <= b)", False), "cmlt": ("s", "u", "-(a < b)", False),
    "cmhi": ("u", "u", "-(a > b)", False), "cmhs": ("u", "u", "-(a >= b)", False),
    "fcmeq": ("f", "u", "-(a == b)", False), "fcmge": ("f", "u", "-(a >= b)", False),
    "fcmgt": ("f", "u", "-(a > b)", False), "fcmle": ("f", "u", "-(a <= b)", False),
    "fcmlt": ("f", "u", "-(a < b)", False),
    "facge": ("f", "u", "-(fabs{ff}(a) >= fabs{ff}(b))", False), "facgt": ("f", "u", "-(fabs{ff}(a) > fabs{ff}(b))", False),
    "sqadd": ("s", "s", "SATS((__int128)a + b, {E})", False), "uqadd": ("u", "u", "SATU((__int128)a + b, {E})", False),
    "sqsub": ("s", "s", "SATS((__int128)a - b, {E})", False), "uqsub": ("u", "u", "SATU((__int128)a - b, {E})", False),
    "sqdmulh": ("s", "s", "SATS(((__int128)a * b * 2) >> {E}, {E})", False),
    "sqrdmulh": ("s", "s", "SATS(((__int128)a * b * 2 + ((__int128)1 << ({E} - 1))) >> {E}, {E})", False),
    "sshl": ("s", "s", "({S})VSHL(a, (int8_t)b, 0)", False), "ushl": ("u", "u", "({U})VSHL(a, (int8_t)b, 0)", False),
    "srshl": ("s", "s", "({S})VSHL(a, (int8_t)b, 1)", False), "urshl": ("u", "u", "({U})VSHL(a, (int8_t)b, 1)", False),
    "sqshl": ("s", "s", "SATS(VSHL(a, (int8_t)b, 0), {E})", False), "uqshl": ("u", "u", "SATU(VSHL(a, (int8_t)b, 0), {E})", False),
    "sqrshl": ("s", "s", "SATS(VSHL(a, (int8_t)b, 1), {E})", False), "uqrshl": ("u", "u", "SATU(VSHL(a, (int8_t)b, 1), {E})", False),
    "shadd": ("s", "s", "((__int128)a + b) >> 1", False), "uhadd": ("u", "u", "((__int128)a + b) >> 1", False),
    "srhadd": ("s", "s", "((__int128)a + b + 1) >> 1", False), "urhadd": ("u", "u", "((__int128)a + b + 1) >> 1", False),
    "shsub": ("s", "s", "((__int128)a - b) >> 1", False), "uhsub": ("u", "u", "((__int128)a - b) >> 1", False),
}
UN = {
    "neg": ("s", "s", "({S})(0 - ({U})a)"), "abs": ("s", "s", "a < 0 ? ({S})(0 - ({U})a) : a"),
    "not": ("u", "u", "~a"), "mvn": ("u", "u", "~a"),
    "sqabs": ("s", "s", "SATS(a < 0 ? -(__int128)a : (__int128)a, {E})"), "sqneg": ("s", "s", "SATS(-(__int128)a, {E})"),
    "fneg": ("f", "f", "-a"), "fabs": ("f", "f", "fabs{ff}(a)"), "fsqrt": ("f", "f", "sqrt{ff}(a)"),
    "frintm": ("f", "f", "floor{ff}(a)"), "frintp": ("f", "f", "ceil{ff}(a)"), "frintz": ("f", "f", "trunc{ff}(a)"),
    "frinta": ("f", "f", "round{ff}(a)"), "frintn": ("f", "f", "nearbyint{ff}(a)"), "frinti": ("f", "f", "nearbyint{ff}(a)"),
    "frintx": ("f", "f", "rint{ff}(a)"),
    "frecpe": ("f", "f", "FRECPE{fs}(a)"), "frsqrte": ("f", "f", "FRSQRTE{fs}(a)"),
    "cnt": ("u", "u", "__builtin_popcount(a)"),
    "clz": ("u", "u", "a ? __builtin_clzll((uint64_t)a) - (64 - {E}) : {E}"),
    "cls": ("s", "u", "CLSN((int64_t)a, {E})"),
    "scvtf": ("s", "f", "({F})a"), "ucvtf": ("u", "f", "({F})a"),
    "fcvtzs": ("f", "s", "CVT_S{E}(trunc((double)a))"), "fcvtzu": ("f", "u", "CVT_U{E}(trunc((double)a))"),
    "fcvtms": ("f", "s", "CVT_S{E}(floor((double)a))"), "fcvtmu": ("f", "u", "CVT_U{E}(floor((double)a))"),
    "fcvtps": ("f", "s", "CVT_S{E}(ceil((double)a))"), "fcvtpu": ("f", "u", "CVT_U{E}(ceil((double)a))"),
    "fcvtas": ("f", "s", "CVT_S{E}(round((double)a))"), "fcvtau": ("f", "u", "CVT_U{E}(round((double)a))"),
    "fcvtns": ("f", "s", "CVT_S{E}(nearbyint((double)a))"), "fcvtnu": ("f", "u", "CVT_U{E}(nearbyint((double)a))"),
}
# compare-with-zero variants use BIN with b = 0
SHIFT_IMM = {  # mnemonic: (src kind, dst kind, expr using n, accumulate)
    "shl": ("u", "u", "a << {n}", False),
    "ushr": ("u", "u", "{ushr}", False), "sshr": ("s", "s", "a >> {nn}", False),
    "usra": ("u", "u", "d + ({ushr})", True), "ssra": ("s", "s", "d + (a >> {nn})", True),
    "urshr": ("u", "u", "((__int128)a + ((__int128)1 << ({n} - 1))) >> {n}", False),
    "srshr": ("s", "s", "((__int128)a + ((__int128)1 << ({n} - 1))) >> {n}", False),
    "ursra": ("u", "u", "d + (({U})(((__int128)a + ((__int128)1 << ({n} - 1))) >> {n}))", True),
    "srsra": ("s", "s", "d + (({S})(((__int128)a + ((__int128)1 << ({n} - 1))) >> {n}))", True),
    "sli": ("u", "u", "(a << {n}) | (d & {lowmask}ULL)", True),
    "sri": ("u", "u", "{sri}", True),
    "sqshl": ("s", "s", "SATS((__int128)a << {n}, {E})", False), "uqshl": ("u", "u", "SATU((__int128)a << {n}, {E})", False),
    "sqshlu": ("s", "u", "SATU((__int128)a << {n}, {E})", False),
}


def bin_op(tr, ops, mn):
    sk, dk, ex, acc = BIN[mn]
    if mn in ("fmax", "fmin", "fmaxnm", "fminnm") and lanes(ops[0])[0] == 16:
        raise Unimpl("half")
    srcs = list(ops[1:])
    # compare against #0 / #0.0
    for k, o in enumerate(srcs):
        if o.t in ("i", "fp"):
            srcs[k] = type("Z", (), {"t": "i", "imm": 0})()
    return elementwise(tr, ops, sk, dk, ex, acc, srcs=srcs)


def shift_imm(tr, ops, mn):
    sk, dk, ex, acc = SHIFT_IMM[mn]
    es, _ = lanes(ops[0])
    n = ops[2].imm
    ushr = "0" if n >= es else f"a >> {n}"
    nn = min(n, es - 1)
    sri = "d" if n >= es else f"(a >> {n}) | (d & {(~(M(es) >> n)) & M(es):#x}ULL)"
    ex = ex.format(n=n, nn=nn, ushr=ushr, sri=sri, lowmask=f"{(1 << n) - 1:#x}", E=es, U=U(es), S=S(es))
    return elementwise(tr, ops, sk, dk, ex, acc, srcs=[ops[1]])


def widen(tr, ops, mn, sk, ex, acc=False, a_wide=False):
    """d (2E) <- f(a (E or 2E), b (E)); '2' suffix takes upper half of narrow sources"""
    d = ops[0]
    es, cnt = lanes(d)
    up = mn.endswith("2")
    srcs = ops[1:]
    src_es, src_off, kinds = [], [], []
    for k, o in enumerate(srcs):
        if o.t != "r":
            src_es.append(es); src_off.append("0"); kinds.append(sk)
            continue
        if a_wide and k == 0:
            src_es.append(es); src_off.append("0")
        else:
            src_es.append(es // 2); src_off.append(str(cnt) if up and o.vidx is None else "0")
        kinds.append(sk)
    return elementwise(tr, ops, kinds, sk, ex, acc, src_es=src_es, src_off=src_off, srcs=srcs)


def narrow(tr, ops, mn, sk, ex):
    """d (E) <- f(a (2E)); '2' writes the upper half and keeps the lower"""
    d = ops[0]
    es, dcnt = lanes(d)
    up = mn.endswith("2")
    cnt = dcnt // 2 if up else dcnt
    srcs = [o for o in ops[1:] if o.t == "r"]
    extra = [o for o in ops[1:] if o.t == "i"]
    n = extra[0].imm if extra else 0
    e2 = es * 2
    ex = ex.format(n=n, E=es, E2=e2, rnd=f"((__int128)1 << ({n} - 1))" if n else "0")
    decl = " ".join(f"V128 S{k} = c->v[{o.n}];" for k, o in enumerate(srcs))
    names = "ab"
    lane = " ".join(f"{T(sk, e2)} {names[k]} = S{k}.{fld(sk, e2)}[i];" for k in range(len(srcs)))
    init = f"V128 D = c->v[{d.n}];" if up else "V128 D = {0};"
    off = cnt if up else 0
    dk = "u"
    body = (f"{{ {decl} {init} for (int i = 0; i < {cnt}; i++) {{ {lane} D.{fld(dk, es)}[i + {off}] = "
            f"({U(es)})({ex}); }}")
    if up:
        return body + f" c->v[{d.n}] = D; }}"
    return body + finish(d, cnt, es) + " }"


NARROW = {
    "xtn": ("u", "a"), "shrn": ("u", "a >> {n}"), "rshrn": ("u", "((__int128)a + {rnd}) >> {n}"),
    "sqxtn": ("s", "SATS(a, {E})"), "uqxtn": ("u", "SATU(a, {E})"), "sqxtun": ("s", "SATU(a, {E})"),
    "sqshrn": ("s", "SATS(a >> {n}, {E})"), "sqrshrn": ("s", "SATS(((__int128)a + {rnd}) >> {n}, {E})"),
    "uqshrn": ("u", "SATU(a >> {n}, {E})"), "uqrshrn": ("u", "SATU(((__int128)a + {rnd}) >> {n}, {E})"),
    "sqshrun": ("s", "SATU(a >> {n}, {E})"), "sqrshrun": ("s", "SATU(((__int128)a + {rnd}) >> {n}, {E})"),
    "addhn": ("u", "((a + b) >> {E})"), "raddhn": ("u", "((a + b + ((uint64_t)1 << ({E} - 1))) >> {E})"),
    "subhn": ("u", "((a - b) >> {E})"), "rsubhn": ("u", "((a - b + ((uint64_t)1 << ({E} - 1))) >> {E})"),
}
WIDEN = {  # mnemonic(no 2): (kind, expr, acc, a_wide)
    "sshll": ("s", "(int64_t)a << {n}", False, False), "ushll": ("u", "(uint64_t)a << {n}", False, False), "shll": ("u", "(uint64_t)a << {n}", False, False),
    "sxtl": ("s", "a", False, False), "uxtl": ("u", "a", False, False),
    "smull": ("s", "(int64_t)a * b", False, False), "umull": ("u", "(uint64_t)a * b", False, False),
    "smlal": ("s", "d + (int64_t)a * b", True, False), "umlal": ("u", "d + (uint64_t)a * b", True, False),
    "smlsl": ("s", "d - (int64_t)a * b", True, False), "umlsl": ("u", "d - (uint64_t)a * b", True, False),
    "saddl": ("s", "(int64_t)a + b", False, False), "uaddl": ("u", "(uint64_t)a + b", False, False),
    "ssubl": ("s", "(int64_t)a - b", False, False), "usubl": ("u", "(uint64_t)a - b", False, False),
    "saddw": ("s", "a + b", False, True), "uaddw": ("u", "a + b", False, True),
    "ssubw": ("s", "a - b", False, True), "usubw": ("u", "a - b", False, True),
    "sabdl": ("s", "a > b ? (int64_t)a - b : (int64_t)b - a", False, False),
    "uabdl": ("u", "a > b ? (uint64_t)a - b : (uint64_t)b - a", False, False),
    "sabal": ("s", "d + (a > b ? (int64_t)a - b : (int64_t)b - a)", True, False),
    "uabal": ("u", "d + (a > b ? (uint64_t)a - b : (uint64_t)b - a)", True, False),
    "sqdmull": ("s", "SATS((__int128)a * b * 2, {E})", False, False),
    "sqdmlal": ("s", "SATS((__int128)d + SATS((__int128)a * b * 2, {E}), {E})", True, False),
    "sqdmlsl": ("s", "SATS((__int128)d - SATS((__int128)a * b * 2, {E}), {E})", True, False),
}

PAIR = {"addp": ("u", "a + b"), "faddp": ("f", "a + b"), "fmaxp": ("f", "FMAX{fs}(a, b)"), "fminp": ("f", "FMIN{fs}(a, b)"),
        "fmaxnmp": ("f", "FMAXNM{fs}(a, b)"), "fminnmp": ("f", "FMINNM{fs}(a, b)"),
        "smaxp": ("s", "a > b ? a : b"), "sminp": ("s", "a < b ? a : b"), "umaxp": ("u", "a > b ? a : b"),
        "uminp": ("u", "a < b ? a : b")}
REDUCE = {"addv": ("u", "a + b", False), "smaxv": ("s", "a > b ? a : b", False), "sminv": ("s", "a < b ? a : b", False),
          "umaxv": ("u", "a > b ? a : b", False), "uminv": ("u", "a < b ? a : b", False),
          "fmaxv": ("f", "FMAX{fs}(a, b)", False), "fminv": ("f", "FMIN{fs}(a, b)", False),
          "fmaxnmv": ("f", "FMAXNM{fs}(a, b)", False), "fminnmv": ("f", "FMINNM{fs}(a, b)", False),
          "saddlv": ("s", "a + b", True), "uaddlv": ("u", "a + b", True)}


def pairwise(tr, ops, mn):
    k, ex = PAIR[mn]
    d = ops[0]
    if len(ops) == 2:  # scalar: addp d0, v1.2d / faddp s0, v1.2s
        s = ops[1]
        es, cnt = lanes(s)
        t = T(k, es)
        e = ex.format(fs=fs(es))
        return (f"{{ V128 S0 = c->v[{s.n}]; {t} a = S0.{fld(k, es)}[0], b = S0.{fld(k, es)}[1]; V128 D = {{0}}; "
                f"D.{fld(k, es)}[0] = ({t})({e}); c->v[{d.n}] = D; }}")
    es, cnt = lanes(d)
    t = T(k, es)
    e = ex.format(fs=fs(es))
    h = cnt // 2
    f = fld(k, es)
    return (f"{{ V128 S0 = c->v[{ops[1].n}], S1 = c->v[{ops[2].n}], D = {{0}}; for (int i = 0; i < {h}; i++) {{ "
            f"{{ {t} a = S0.{f}[2 * i], b = S0.{f}[2 * i + 1]; D.{f}[i] = ({t})({e}); }} "
            f"{{ {t} a = S1.{f}[2 * i], b = S1.{f}[2 * i + 1]; D.{f}[i + {h}] = ({t})({e}); }} }}" + finish(d, cnt, es) + " }")


def reduce_(tr, ops, mn):
    k, ex, wide = REDUCE[mn]
    d, s = ops
    es, cnt = lanes(s)
    des = d.w
    t = T(k, des if wide else es)
    e = ex.format(fs=fs(es))
    f = fld(k, es)
    if k == "f":  # ARM reduces as a balanced tree
        return (f"{{ V128 S0 = c->v[{s.n}]; {t} x0 = S0.{f}[0], x1 = S0.{f}[1], x2 = S0.{f}[2], x3 = S0.{f}[3]; "
                f"{t} p, q; {{ {t} a = x0, b = x1; p = {e}; }} {{ {t} a = x2, b = x3; q = {e}; }} "
                f"{{ {t} a = p, b = q; p = {e}; }} V128 D = {{0}}; D.{fld(k, des)}[0] = p; c->v[{d.n}] = D; }}")
    return (f"{{ V128 S0 = c->v[{s.n}]; {t} acc = ({t})S0.{f}[0]; for (int i = 1; i < {cnt}; i++) {{ {t} a = acc, "
            f"b = ({t})S0.{f}[i]; acc = ({t})({e}); }} V128 D = {{0}}; D.{fld(k, des)}[0] = acc; c->v[{d.n}] = D; }}")


# ------------------------------------------------------------------ moves / permutes
def simd_mov(tr, ops):
    d, s = ops
    if d.k == "v" and d.vidx is not None:
        es, _ = lanes(d)
        if s.k in ("x", "z"):  # INS from gpr
            return f"c->v[{d.n}].u{es}[{d.vidx}] = (uint{es}_t){tr.R(s)};"
        return f"{{ uint{es}_t t_ = c->v[{s.n}].u{es}[{s.vidx}]; c->v[{d.n}].u{es}[{d.vidx}] = t_; }}"
    if d.k in ("x", "z") and s.k == "v":  # UMOV
        es, _ = lanes(s)
        return tr.W(d, f"c->v[{s.n}].u{es}[{s.vidx}]")
    if d.k == "v" and s.k == "v":
        es, cnt = lanes(d)
        return f"{{ V128 D = c->v[{s.n}];" + finish(d, cnt, es) + " }"
    if d.k == "f" and s.k == "v" and s.vidx is not None:  # DUP scalar
        es, _ = lanes(s)
        return f"{{ V128 D = {{0}}; D.u{es}[0] = c->v[{s.n}].u{es}[{s.vidx}]; c->v[{d.n}] = D; }}"
    raise Unimpl("mov form")


def dup(tr, ops):
    d, s = ops
    if d.k == "f":
        return simd_mov(tr, ops)
    es, cnt = lanes(d)
    v = f"(uint{es}_t){tr.R(s)}" if s.k in ("x", "z") else f"c->v[{s.n}].u{es}[{s.vidx}]"
    return f"{{ uint{es}_t t_ = {v}; V128 D = {{0}}; for (int i = 0; i < {cnt}; i++) D.u{es}[i] = t_;" + finish(d, cnt, es) + " }"


def smov(tr, ops):
    d, s = ops
    es, _ = lanes(s)
    return tr.W(d, f"({U(d.w)})({S(d.w)})c->v[{s.n}].s{es}[{s.vidx}]")


def movi(tr, ops, mn):
    d, imm = ops[0], ops[1]
    es, cnt = lanes(d) if d.k == "v" else (64, 1)
    if imm.t == "fp":
        v = f"({FT(es)}){float(imm.fp)!r}"
        return f"{{ V128 D = {{0}}; for (int i = 0; i < {cnt}; i++) D.{fld('f', es)}[i] = {v};" + finish(d, cnt, es) + " }"
    val = imm.imm & M(64)
    if imm.sh:
        t, n = imm.sh
        val = (val << n) | ((1 << n) - 1 if t == 2 else 0)  # MSL shifts ones in
    val &= M(es)
    if mn == "mvni":
        val = ~val & M(es)
    if mn in ("orr", "bic"):
        op = "|" if mn == "orr" else "& ~"
        return (f"{{ V128 D = c->v[{d.n}]; for (int i = 0; i < {cnt}; i++) D.u{es}[i] = D.u{es}[i] {op}({U(es)}){val:#x}ULL;"
                + finish(d, cnt, es) + " }")
    return f"{{ V128 D = {{0}}; for (int i = 0; i < {cnt}; i++) D.u{es}[i] = ({U(es)}){val:#x}ULL;" + finish(d, cnt, es) + " }"


def ext(tr, ops):
    d, a, b, n = ops[0], ops[1], ops[2], ops[3].imm
    es, cnt = lanes(d)
    nb = cnt * es // 8
    return (f"{{ uint8_t t_[32]; memcpy(t_, &c->v[{a.n}], {nb}); memcpy(t_ + {nb}, &c->v[{b.n}], {nb}); V128 D = {{0}}; "
            f"memcpy(&D, t_ + {n}, {nb}); c->v[{d.n}] = D; }}")


def perm(tr, ops, mn):
    d, a, b = ops
    es, cnt = lanes(d)
    f = f"u{es}"
    h = cnt // 2
    if mn in ("zip1", "zip2"):
        base = 0 if mn == "zip1" else h
        loop = f"for (int i = 0; i < {h}; i++) {{ D.{f}[2 * i] = A.{f}[{base} + i]; D.{f}[2 * i + 1] = B.{f}[{base} + i]; }}"
    elif mn in ("uzp1", "uzp2"):
        o = 0 if mn == "uzp1" else 1
        loop = f"for (int i = 0; i < {h}; i++) {{ D.{f}[i] = A.{f}[2 * i + {o}]; D.{f}[i + {h}] = B.{f}[2 * i + {o}]; }}"
    else:
        o = 0 if mn == "trn1" else 1
        loop = f"for (int i = 0; i < {h}; i++) {{ D.{f}[2 * i] = A.{f}[2 * i + {o}]; D.{f}[2 * i + 1] = B.{f}[2 * i + {o}]; }}"
    return f"{{ V128 A = c->v[{a.n}], B = c->v[{b.n}], D = {{0}}; {loop}" + finish(d, cnt, es) + " }"


def tbl(tr, ops, mn):
    d = ops[0]
    tabs = [o for o in ops[1:-1]]
    idx = ops[-1]
    es, cnt = lanes(d)
    nt = len(tabs)
    cp = " ".join(f"memcpy(t_ + {16 * k}, &c->v[{o.n}], 16);" for k, o in enumerate(tabs))
    init = f"V128 D = c->v[{d.n}];" if mn == "tbx" else "V128 D = {0};"
    return (f"{{ uint8_t t_[64]; {cp} V128 I = c->v[{idx.n}]; {init} for (int i = 0; i < {cnt}; i++) "
            f"{{ if (I.u8[i] < {16 * nt}) D.u8[i] = t_[I.u8[i]]; }}" + finish(d, cnt, es) + " }")


def bitsel(tr, ops, mn):
    d, a, b = ops
    es, cnt = lanes(d)
    ex = {"bsl": "(d & a) | (~d & b)", "bit": "(a & b) | (d & ~b)", "bif": "(d & b) | (a & ~b)"}[mn]
    n64 = cnt * es // 64
    return (f"{{ V128 A = c->v[{a.n}], B = c->v[{b.n}], D = c->v[{d.n}]; for (int i = 0; i < {n64}; i++) {{ uint64_t a = A.u64[i], "
            f"b = B.u64[i], d = D.u64[i]; D.u64[i] = {ex}; }}" + finish(d, cnt, es) + " }")


def logic64(tr, ops, mn):
    d, a, b = ops
    es, cnt = lanes(d)
    ex = {"and": "a & b", "orr": "a | b", "eor": "a ^ b", "bic": "a & ~b", "orn": "a | ~b"}[mn]
    n64 = max(1, cnt * es // 64)
    return (f"{{ V128 A = c->v[{a.n}], B = c->v[{b.n}], D = {{0}}; for (int i = 0; i < {n64}; i++) {{ uint64_t a = A.u64[i], "
            f"b = B.u64[i]; D.u64[i] = {ex}; }}" + finish(d, cnt, es) + " }")


def rev_vec(tr, ops, mn):
    d, s = ops
    es, cnt = lanes(d)
    cont = {"rev16": 16, "rev32": 32, "rev64": 64}[mn]
    per = cont // es
    return (f"{{ V128 A = c->v[{s.n}], D = {{0}}; for (int i = 0; i < {cnt}; i++) D.u{es}[i] = "
            f"A.u{es}[(i / {per}) * {per} + ({per} - 1 - i % {per})];" + finish(d, cnt, es) + " }")


def rbit_vec(tr, ops):
    d, s = ops
    es, cnt = lanes(d)
    return (f"{{ V128 A = c->v[{s.n}], D = {{0}}; for (int i = 0; i < {cnt}; i++) D.u8[i] = "
            f"(uint8_t)(__builtin_bitreverse8(A.u8[i]));" + finish(d, cnt, es) + " }")


def fcvt_long(tr, ops, mn):  # fcvtl/fcvtl2 : narrow float -> wide float
    d, s = ops
    es, cnt = lanes(d)
    off = cnt if mn.endswith("2") else 0
    se = es // 2
    return (f"{{ V128 A = c->v[{s.n}], D = {{0}}; for (int i = 0; i < {cnt}; i++) D.{fld('f', es)}[i] = "
            f"({FT(es)})A.{fld('f', se)}[i + {off}]; c->v[{d.n}] = D; }}")


def fcvt_narrow(tr, ops, mn):  # fcvtn/fcvtn2
    d, s = ops
    es, dcnt = lanes(d)
    up = mn.endswith("2")
    cnt = dcnt // 2 if up else dcnt
    off = cnt if up else 0
    init = f"V128 D = c->v[{d.n}];" if up else "V128 D = {0};"
    body = (f"{{ V128 A = c->v[{s.n}]; {init} for (int i = 0; i < {cnt}; i++) D.{fld('f', es)}[i + {off}] = "
            f"({FT(es)})A.{fld('f', es * 2)}[i];")
    return body + (f" c->v[{d.n}] = D; }}" if up else finish(d, cnt, es) + " }")


def conv_fixed(tr, ops, mn):
    """vector/scalar-SIMD scvtf/ucvtf/fcvtz* (optionally with #fbits)"""
    d, s = ops[0], ops[1]
    es, cnt = lanes(d)
    fb = ops[2].imm if len(ops) > 2 else 0
    sk, dk, ex = UN[mn]
    if fb:
        if mn in ("scvtf", "ucvtf"):
            ex = ex + f" / {float(1 << fb)!r}"
        else:
            ex = ex.replace("(double)a", f"(double)a * {float(1 << fb)!r}")
    return elementwise(tr, ops, sk, dk, ex, srcs=[s])


# ------------------------------------------------------------------ structured loads / stores
def ldst_struct(tr, ops, mn):
    regs = [o for o in ops if o.t == "r" and o.k == "v"]
    mi = next(i for i, o in enumerate(ops) if o.t == "m")
    m = ops[mi]
    b = f"c->x[{m.base[1]}]"
    post = ops[mi + 1] if len(ops) > mi + 1 else None
    load = mn.startswith("ld")
    rep = mn.endswith("r")
    N = int(mn[2])
    es, cnt = VAS[regs[0].vas]
    lane = next((o.vidx for o in regs if o.vidx is not None), None)
    f = f"u{es}"
    eb = es // 8
    code = []
    if rep:  # ldNr: one element per register, replicated
        for r, o in enumerate(regs):
            code.append(f"{{ {U(es)} t_ = RD{es}(ea + {r * eb}); V128 D = {{0}}; for (int i = 0; i < {cnt}; i++) D.{f}[i] = t_;"
                        + finish(o, cnt, es) + " }")
        total = N * eb
    elif lane is not None:  # single lane
        for r, o in enumerate(regs):
            if load:
                code.append(f"c->v[{o.n}].{f}[{lane}] = RD{es}(ea + {r * eb});")
            else:
                code.append(f"WR{es}(ea + {r * eb}, c->v[{o.n}].{f}[{lane}]);")
        total = N * eb
    elif N == 1:  # ld1/st1 with 1-4 consecutive registers
        nb = cnt * eb
        for r, o in enumerate(regs):
            if load:
                code.append(f"LDV(c, {o.n}, ea + {r * nb}, {nb});")
            else:
                code.append(f"STV(c, {o.n}, ea + {r * nb}, {nb});")
        total = nb * len(regs)
    else:  # interleaved
        if load:
            decl = " ".join(f"V128 R{r} = {{0}};" for r in range(N))
            body = " ".join(f"R{r}.{f}[i] = RD{es}(ea + (i * {N} + {r}) * {eb});" for r in range(N))
            store = " ".join(f"c->v[{o.n}] = R{r};" for r, o in enumerate(regs))
            code.append(f"{{ {decl} for (int i = 0; i < {cnt}; i++) {{ {body} }} {store} }}")
        else:
            decl = " ".join(f"V128 R{r} = c->v[{o.n}];" for r, o in enumerate(regs))
            body = " ".join(f"WR{es}(ea + (i * {N} + {r}) * {eb}, R{r}.{f}[i]);" for r in range(N))
            code.append(f"{{ {decl} for (int i = 0; i < {cnt}; i++) {{ {body} }} }}")
        total = N * cnt * eb
    wb = ""
    if post is not None:
        if post.t == "i":
            wb = f"{b} += {post.imm & M(64):#x}ULL;"
        else:
            wb = f"{b} += {tr.R(post)};"
    elif tr.insn.writeback:
        wb = f"{b} += {total};"
    return f"{{ uint64_t ea = {b}; {' '.join(code)} {wb} }}"


CRYPTO2 = {"aese": "AESE", "aesd": "AESD", "sha1su1": "SHA1SU1", "sha256su0": "SHA256SU0"}
CRYPTO1 = {"aesmc": "AESMC", "aesimc": "AESIMC"}
CRYPTO3 = {"sha1c": "SHA1C", "sha1p": "SHA1P", "sha1m": "SHA1M", "sha1su0": "SHA1SU0",
           "sha256h": "SHA256H", "sha256h2": "SHA256H2", "sha256su1": "SHA256SU1"}


def crypto(tr, ops, mn):
    d = ops[0]
    if mn in CRYPTO1:
        return f"{{ V128 D = c->v[{ops[1].n}]; {CRYPTO1[mn]}(&D); c->v[{d.n}] = D; }}"
    if mn in CRYPTO2:
        return f"{{ V128 D = c->v[{d.n}], N = c->v[{ops[1].n}]; {CRYPTO2[mn]}(&D, &N); c->v[{d.n}] = D; }}"
    if mn in CRYPTO3:
        return (f"{{ V128 D = c->v[{d.n}], N = c->v[{ops[1].n}], Mm = c->v[{ops[2].n}]; {CRYPTO3[mn]}(&D, &N, &Mm); "
                f"c->v[{d.n}] = D; }}")
    if mn == "sha1h":
        return f"{{ V128 D = {{0}}; D.u32[0] = ROR32(c->v[{ops[1].n}].u32[0], 2); c->v[{d.n}] = D; }}"
    if mn in ("pmull", "pmull2"):
        es, cnt = lanes(d)  # 8H (from 8B) or 1Q (from 1D)
        hi = mn == "pmull2"
        a, b = ops[1].n, ops[2].n
        if es == 128:
            k = 1 if hi else 0
            return (f"{{ V128 D; PMULL64(c->v[{a}].u64[{k}], c->v[{b}].u64[{k}], &D.u64[0], &D.u64[1]); c->v[{d.n}] = D; }}")
        off = 8 if hi else 0
        return (f"{{ V128 A_ = c->v[{a}], B_ = c->v[{b}], D = {{0}}; for (int i = 0; i < 8; i++) "
                f"D.u16[i] = PMUL8(A_.u8[i + {off}], B_.u8[i + {off}]); c->v[{d.n}] = D; }}")
    raise Unimpl(mn)


# ------------------------------------------------------------------ dispatcher
def simd_translate(tr, ops):
    mn = tr.insn.mnemonic
    if mn in CRYPTO1 or mn in CRYPTO2 or mn in CRYPTO3 or mn in ("sha1h", "pmull", "pmull2"):
        return crypto(tr, ops, mn)
    if mn in ("ld1", "ld2", "ld3", "ld4", "st1", "st2", "st3", "st4", "ld1r", "ld2r", "ld3r", "ld4r"):
        return ldst_struct(tr, ops, mn)
    if mn in ("movi", "mvni") or (mn in ("orr", "bic") and len(ops) == 2):
        return movi(tr, ops, mn)
    if mn == "fmov":
        return movi(tr, ops, mn)
    if mn in ("and", "orr", "eor", "bic", "orn") and len(ops) == 3:
        return logic64(tr, ops, mn)
    if mn in ("mov", "ins", "umov"):
        return simd_mov(tr, ops)
    if mn == "dup":
        return dup(tr, ops)
    if mn == "smov":
        return smov(tr, ops)
    if mn == "ext":
        return ext(tr, ops)
    if mn in ("zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
        return perm(tr, ops, mn)
    if mn in ("tbl", "tbx"):
        return tbl(tr, ops, mn)
    if mn in ("bsl", "bit", "bif"):
        return bitsel(tr, ops, mn)
    if mn in ("rev16", "rev32", "rev64"):
        return rev_vec(tr, ops, mn)
    if mn == "rbit":
        return rbit_vec(tr, ops)
    if mn in ("fcvtl", "fcvtl2"):
        return fcvt_long(tr, ops, mn)
    if mn in ("fcvtn", "fcvtn2"):
        return fcvt_narrow(tr, ops, mn)
    if mn in PAIR:
        return pairwise(tr, ops, mn)
    if mn in REDUCE:
        return reduce_(tr, ops, mn)
    base = mn[:-1] if mn.endswith("2") else mn
    if base in NARROW:
        sk, ex = NARROW[base]
        return narrow(tr, ops, mn, sk, ex)
    if base in WIDEN:
        k, ex, acc, aw = WIDEN[base]
        n = ops[2].imm if base in ("sshll", "ushll", "shll") else 0   # shll: shift = element size
        return widen(tr, ops, mn, k, ex.format(n=n, E=lanes(ops[0])[0]), acc, aw)
    if mn in ("scvtf", "ucvtf", "fcvtzs", "fcvtzu", "fcvtms", "fcvtmu", "fcvtps", "fcvtpu", "fcvtas", "fcvtau",
              "fcvtns", "fcvtnu"):
        return conv_fixed(tr, ops, mn)
    if mn in SHIFT_IMM and len(ops) == 3 and ops[2].t == "i" and mn not in BIN or (mn in ("sqshl", "uqshl") and ops[2].t == "i"):
        return shift_imm(tr, ops, mn)
    if mn in BIN and len(ops) == 3:
        return bin_op(tr, ops, mn)
    if mn in UN and len(ops) == 2:
        sk, dk, ex = UN[mn]
        return elementwise(tr, ops, sk, dk, ex, srcs=[ops[1]])
    raise Unimpl(mn)
