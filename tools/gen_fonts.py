#!/usr/bin/env python3
"""
Genera main/fonts_aa.h: fonts amb antialiasing (cobertura 8 bits) per a la pantalla.

  font_ip[]  : 0-9 . - : A-F, dígits d'amplada fixa  -> adreces IP i MAC
               alçades de dígit 12, 10, 8 px
  font_txt[] : ASCII imprimible (32-126), proporcional -> nom del switch i port
               alçades de majúscula 16, 13, 10 px

Ús:
    python tools/gen_fonts.py <font.otf|ttf> main/fonts_aa.h

Font usada: Source Han Sans JP Bold (© Adobe, SIL Open Font License 1.1).
Requereix Pillow (pip install pillow).
"""
import sys
from PIL import Image, ImageDraw, ImageFont

IP_CHARS = "0123456789.-:ABCDEF"
IP_HEIGHTS = [12, 10, 8]            # alçada del dígit '0'
TXT_CHARS = "".join(chr(c) for c in range(32, 127))
TXT_HEIGHTS = [16, 13, 10]          # alçada de la majúscula 'H'


def render(font, ch):
    """Glif sobre un llenç gran. Retorna (imatge, x origen, y baseline)."""
    asc, desc = font.getmetrics()
    ox, oy = font.size, font.size // 2
    im = Image.new("L", (font.size * 3, asc + desc + font.size), 0)
    ImageDraw.Draw(im).text((ox, oy), ch, font=font, fill=255)
    return im, ox, oy + asc


def pick_size(path, ref, H):
    """Mida de font amb què la tinta de 'ref' fa H px d'alçada (o la més propera)."""
    best = None
    for s in range(6, 100):
        f = ImageFont.truetype(path, s)
        bb = render(f, ref)[0].getbbox()
        h = bb[3] - bb[1]
        if best is None or abs(h - H) < abs(best[1] - H):
            best = (s, h)
        if h > H + 1:
            break
    return best[0]


def build_ip(path, H):
    f = ImageFont.truetype(path, pick_size(path, "0", H))
    _, top, _, bot = render(f, "0")[0].getbbox()      # franja = alçada del dígit
    glyphs = []
    for ch in IP_CHARS:
        im, ox, _ = render(f, ch)
        if ch in ".-:":                                # estrets: tinta + 1 px a cada costat
            bb = im.getbbox()
            x0, x1 = bb[0] - 1, bb[2] + 1
        else:                                          # amplada fixa: avanç de la font
            x0, x1 = ox, ox + round(f.getlength(ch))
        glyphs.append((im.crop((x0, top, x1, bot)), 0, x1 - x0))
    return f.size, bot - top, glyphs


def build_txt(path, H):
    f = ImageFont.truetype(path, pick_size(path, "H", H))
    # franja vertical: tinta de tots els caràcters (ascendents i descendents)
    top, bot = 10 ** 6, -1
    for ch in TXT_CHARS:
        bb = render(f, ch)[0].getbbox()
        if bb:
            top, bot = min(top, bb[1]), max(bot, bb[3])
    glyphs = []
    for ch in TXT_CHARS:
        im, ox, _ = render(f, ch)
        adv = round(f.getlength(ch))
        bb = im.getbbox()
        if bb is None:                                 # espai
            glyphs.append((Image.new("L", (0, bot - top)), 0, adv))
            continue
        x0, x1 = bb[0], bb[2]                          # només la tinta
        glyphs.append((im.crop((x0, top, x1, bot)), x0 - ox, adv))
    return f.size, bot - top, glyphs


def emit(lines, prefix, chars, size, h, glyphs):
    data, gl = [], []
    for img, xoff, adv in glyphs:
        gl.append(f"{{{img.width},{xoff},{adv},{len(data)}}}")
        data.extend(img.tobytes())
    if len(data) > 0xFFFF:
        raise SystemExit(f"{prefix}: massa dades per a offsets de 16 bits")
    lines.append(f"// {prefix}: {h} px d'alçada (font size {size})")
    lines.append(f"static const aaglyph_t {prefix}_g[] = {{")
    for i in range(0, len(gl), 8):
        lines.append("    " + ", ".join(gl[i:i + 8]) + ",")
    lines.append("};")
    lines.append(f"static const uint8_t {prefix}_a[] = {{")
    for i in range(0, len(data), 24):
        lines.append("    " + ",".join(f"{v:3d}" for v in data[i:i + 24]) + ",")
    lines.append("};")
    lines.append("")
    return f"    {{ {h}, {prefix}_chars, {prefix}_g, {prefix}_a }},"


def c_string(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    path, out = sys.argv[1], sys.argv[2]
    L = [
        "// Generat per tools/gen_fonts.py - NO editar a mà.",
        "//",
        "// Glifs rasteritzats a partir de Source Han Sans JP Bold.",
        "// © 2014-2019 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'.",
        "// Licensed under the SIL Open Font License, Version 1.1 (https://openfontlicense.org).",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "typedef struct {",
        "    uint8_t  w;      // amplada del bitmap (px)",
        "    int8_t   xoff;   // desplaçament del bitmap respecte al cursor",
        "    uint8_t  adv;    // avanç del cursor (px)",
        "    uint16_t off;    // offset dins de l'array de cobertura",
        "} aaglyph_t;",
        "",
        "typedef struct {",
        "    uint8_t          h;       // alçada de la franja (px)",
        "    const char      *chars;   // caràcters disponibles, en ordre",
        "    const aaglyph_t *g;",
        "    const uint8_t   *a;       // cobertura 0-255, fila a fila",
        "} aafont_t;",
        "",
        f"static const char font_ip_chars[] = {c_string(IP_CHARS)};",
        f"static const char font_txt_chars[] = {c_string(TXT_CHARS)};",
        "",
    ]
    ip_rows, txt_rows = [], []
    for H in IP_HEIGHTS:
        size, h, g = build_ip(path, H)
        ip_rows.append(emit(L, f"ip{H}", IP_CHARS, size, h, g).replace(f"ip{H}_chars", "font_ip_chars"))
    for H in TXT_HEIGHTS:
        size, h, g = build_txt(path, H)
        txt_rows.append(emit(L, f"txt{H}", TXT_CHARS, size, h, g).replace(f"txt{H}_chars", "font_txt_chars"))
    L += ["// De més gran a més petita", "static const aafont_t font_ip[] = {"] + ip_rows + ["};"]
    L += ["#define FONT_IP_N  (int)(sizeof(font_ip) / sizeof(font_ip[0]))", ""]
    L += ["static const aafont_t font_txt[] = {"] + txt_rows + ["};"]
    L += ["#define FONT_TXT_N (int)(sizeof(font_txt) / sizeof(font_txt[0]))", ""]
    with open(out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(L))
    print(f"OK -> {out}")


if __name__ == "__main__":
    main()
