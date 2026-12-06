"""make_symbol_font - build the stand-in for the console's symbol font (shared font slot 5, "Nintendo Extended").

On the console that font only holds icons, so the game's text engine takes letters from the text fonts. Our stand-in
is Segoe UI Symbol from the Windows installation, which also has Latin/Greek/Cyrillic letters: the engine then draws
every letter with it instead of the chosen game font. This writes a copy without the letter ranges (icons kept).

The console font keeps its controller button icons in the private use area (U+E0A0 A, U+E0A1 B, ...). Segoe UI
Symbol has unrelated Windows glyphs at those code points (the game showed a pilcrow instead of the + button), so the
private range U+E000-E1FF is dropped and simple generic button icons are drawn there instead (a disc with the
button's label cut out, a rounded bar for shoulder buttons). Code points whose meaning is not known stay empty.

The output is generated on the user's machine from their own Windows font and is never distributed.

Usage: py -3 make_symbol_font.py [<source.ttf>] [<out.ttf>] [<label font.ttf>]
       default: %WINDIR%\\Fonts\\seguisym.ttf -> work/fonts/symbols.ttf, labels from tools/third_party/fonts
       (needs fontTools: py -3 -m pip install fonttools)"""
import math, os, sys
from fontTools import subset
from fontTools.ttLib import TTFont
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.reverseContourPen import ReverseContourPen
from fontTools.pens.cu2quPen import Cu2QuPen

LETTER_RANGES = [(0x0000, 0x02FF), (0x0370, 0x052F), (0x1E00, 0x1FFF)]   # Latin, Greek, Cyrillic (+ extended)
PUA_DROP = (0xE000, 0xE1FF)                                              # the console font's icon range

# button icons: code point -> (shape, label). "disc" = round face button, "bar" = shoulder/trigger button.
# Two sets on the console (outlined E0A0.., filled E0E0..): both drawn the same way here.
BUTTONS = {}
for base in (0xE0A0, 0xE0E0):
    for i, (shape, label) in enumerate([("disc", "A"), ("disc", "B"), ("disc", "X"), ("disc", "Y"),
                                        ("bar", "L"), ("bar", "R"), ("bar", "ZL"), ("bar", "ZR"),
                                        ("bar", "SL"), ("bar", "SR")]):
        BUTTONS[base + i] = (shape, label)
BUTTONS[0xE0B3] = ("disc", "+"); BUTTONS[0xE0B4] = ("disc", "-")
BUTTONS[0xE0EF] = ("disc", "+"); BUTTONS[0xE0F0] = ("disc", "-")


def draw_disc(pen, cx, cy, r):
    k = 0.5523 * r      # cubic approximation of a circle, drawn as quadratics by TTGlyphPen
    pen.moveTo((cx + r, cy))
    pen.curveTo((cx + r, cy + k), (cx + k, cy + r), (cx, cy + r))
    pen.curveTo((cx - k, cy + r), (cx - r, cy + k), (cx - r, cy))
    pen.curveTo((cx - r, cy - k), (cx - k, cy - r), (cx, cy - r))
    pen.curveTo((cx + k, cy - r), (cx + r, cy - k), (cx + r, cy))
    pen.closePath()


def draw_bar(pen, x0, y0, x1, y1):
    r = (y1 - y0) / 2; k = 0.5523 * r; cy = (y0 + y1) / 2
    pen.moveTo((x0 + r, y0))
    pen.lineTo((x1 - r, y0))
    pen.curveTo((x1 - r + k, y0), (x1, cy - k), (x1, cy))
    pen.curveTo((x1, cy + k), (x1 - r + k, y1), (x1 - r, y1))
    pen.lineTo((x0 + r, y1))
    pen.curveTo((x0 + r - k, y1), (x0, cy + k), (x0, cy))
    pen.curveTo((x0, cy - k), (x0 + r - k, y0), (x0 + r, y0))
    pen.closePath()


def make_icon(shape, label, upm, lab_font):
    """glyph: filled shape with the label cut out (reversed contours = holes), plus its advance width"""
    tt = TTGlyphPen(None)
    pen = Cu2QuPen(tt, max_err=0.5)      # TrueType outlines are quadratic
    h = 0.78 * upm; y0 = -0.08 * upm; y1 = y0 + h
    if shape == "disc":
        w = h; draw_disc(pen, 0.06 * upm + w / 2, (y0 + y1) / 2, h / 2)
    else:
        w = h * (1.35 if len(label) > 1 else 1.15); draw_bar(pen, 0.06 * upm, y0, 0.06 * upm + w, y1)
    adv = int(w + 0.12 * upm)
    # label: glyphs of the label font, scaled to fit inside the shape, drawn reversed (holes)
    gs = lab_font.getGlyphSet(); cmap = lab_font.getBestCmap(); lupm = lab_font["head"].unitsPerEm
    names = [cmap.get(ord(ch)) for ch in label]
    if all(names):
        widths = [lab_font["hmtx"][n][0] for n in names]
        cap = lab_font["OS/2"].sCapHeight or 0.7 * lupm
        s = min(0.46 * h / cap, 0.62 * w / sum(widths))
        x = 0.06 * upm + (w - sum(widths) * s) / 2; ybase = (y0 + y1) / 2 - cap * s / 2
        for n, wd in zip(names, widths):
            gs[n].draw(ReverseContourPen(TransformPen(pen, (s, 0, 0, s, x, ybase))))
            x += wd * s
    return tt.glyph(), adv


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "seguisym.ttf")
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, "work", "fonts", "symbols.ttf")
    lab = sys.argv[3] if len(sys.argv) > 3 else os.path.join(root, "tools", "third_party", "fonts", "rajdhani", "Rajdhani-Bold.ttf")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    font = TTFont(src)
    cps = set()
    for t in font["cmap"].tables:
        cps.update(t.cmap.keys())
    keep = sorted(c for c in cps if not any(a <= c <= b for a, b in LETTER_RANGES + [PUA_DROP]))
    opts = subset.Options()
    opts.name_IDs = ["*"]; opts.name_languages = ["*"]; opts.notdef_outline = True; opts.layout_features = ["*"]
    s = subset.Subsetter(opts)
    s.populate(unicodes=keep)
    s.subset(font)
    # generic button icons in the console font's private range
    upm = font["head"].unitsPerEm
    lab_font = TTFont(lab)
    for tag in ("hdmx", "LTSH", "VDMX", "DSIG"):   # optional per-glyph caches / signature, stale once glyphs are added
        if tag in font:
            del font[tag]
    glyf, hmtx = font["glyf"], font["hmtx"]
    for cp, (shape, label) in sorted(BUTTONS.items()):
        name = "btn%04X" % cp
        g, adv = make_icon(shape, label, upm, lab_font)
        glyf[name] = g                      # also appends the name to the font's glyph order
        g.recalcBounds(glyf)
        hmtx[name] = (adv, getattr(g, "xMin", 0))
        for t in font["cmap"].tables:
            if t.isUnicode() and (t.format != 4 or cp <= 0xFFFF):
                t.cmap[cp] = name
    # the other console icon code points: an empty glyph (a missing one would show the "unknown character" box)
    blank = TTGlyphPen(None).glyph()
    glyf["btnBlank"] = blank
    hmtx["btnBlank"] = (int(0.9 * upm), 0)
    for cp in range(PUA_DROP[0], PUA_DROP[1] + 1):
        if cp in BUTTONS:
            continue
        for t in font["cmap"].tables:
            if t.isUnicode():
                t.cmap[cp] = "btnBlank"
    font.save(out)
    print(f"{out}: {len(keep)} of {len(cps)} characters kept, {len(BUTTONS)} button icons ({os.path.getsize(out):,} bytes)")


if __name__ == "__main__":
    main()
