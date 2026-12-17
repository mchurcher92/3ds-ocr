#!/usr/bin/env python3
"""Generate an embedded 8px hiragana bitmap font header for 3DS furigana overlays."""

import os
from PIL import Image, ImageDraw, ImageFont

OUT_PATH = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "3gx_plugin_universal",
    "Includes",
    "furigana_font.hpp",
)


def _pick_font_path() -> str:
    candidates = [
        r"C:\Windows\Fonts\msgothic.ttc",
        r"C:\Windows\Fonts\BIZ-UDGothicR.ttc",
        r"C:\Windows\Fonts\YuGothM.ttc",
        r"C:\Windows\Fonts\meiryo.ttc",
    ]
    for p in candidates:
        if os.path.exists(p):
            return p
    raise FileNotFoundError("No Japanese TrueType font found in C:\\Windows\\Fonts")


def main():
    font_path = _pick_font_path()
    font = ImageFont.truetype(font_path, 8)

    cps = list(range(0x3041, 0x3097)) + [0x30FB, 0x30FC]  # 86 hiragana + ・ + ー = 88 glyphs
    cps = sorted(set(cps))

    glyph_meta = []
    bitmap_bytes = bytearray()

    for cp in cps:
        ch = chr(cp)
        canvas = Image.new("L", (16, 16), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text((2, 2), ch, fill=255, font=font)

        bbox = canvas.getbbox()
        adv = max(4, min(10, int(round(font.getlength(ch)))))
        if bbox is None:
            glyph_meta.append((cp, 0, 0, adv, 0, 0, len(bitmap_bytes)))
            continue

        x0, y0, x1, y1 = bbox
        # Clamp to max 9x9
        if x1 - x0 > 9:
            x1 = x0 + 9
        if y1 - y0 > 9:
            y1 = y0 + 9
        w = x1 - x0
        h = y1 - y0
        ox = max(-128, min(127, x0 - 2))
        oy = max(-128, min(127, y0 - 2))

        data_off = len(bitmap_bytes)
        pixels = []
        for py in range(y0, y1):
            for px in range(x0, x1):
                a4 = (canvas.getpixel((px, py)) + 8) // 17
                if a4 > 15:
                    a4 = 15
                pixels.append(a4)

        for i in range(0, len(pixels), 2):
            hi = pixels[i]
            lo = pixels[i + 1] if (i + 1) < len(pixels) else 0
            bitmap_bytes.append((hi << 4) | lo)

        glyph_meta.append((cp, w, h, adv, ox, oy, data_off))

    lines = [
        "#ifndef FURIGANA_FONT_HPP",
        "#define FURIGANA_FONT_HPP",
        "",
        "#include <cstdint>",
        "#include <string>",
        "",
        "namespace FuriganaFont {",
        "",
        "struct FuriganaGlyph {",
        "    uint16_t cp;",
        "    uint8_t w;",
        "    uint8_t h;",
        "    uint8_t adv;",
        "    int8_t ox;",
        "    int8_t oy;",
        "    uint16_t dataOff;",
        "};",
        "",
        f"static const uint32_t kFuriganaGlyphCount = {len(glyph_meta)};",
        "",
        "static const FuriganaGlyph kFuriganaGlyphs[] = {",
    ]

    for cp, w, h, adv, ox, oy, off in glyph_meta:
        lines.append(
            f"    {{ 0x{cp:04X}, {w}, {h}, {adv}, {ox}, {oy}, {off} }},"
        )

    lines.extend([
        "};",
        "",
        "static const uint8_t kFuriganaBitmapData[] = {",
    ])

    for i in range(0, len(bitmap_bytes), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in bitmap_bytes[i : i + 16])
        lines.append(f"    {chunk},")

    lines.extend([
        "};",
        "",
        "inline const FuriganaGlyph *FindFuriganaGlyph(uint32_t cp) {",
        "    if (cp > 0xFFFFu) return nullptr;",
        "    int lo = 0;",
        "    int hi = (int)kFuriganaGlyphCount - 1;",
        "    while (lo <= hi) {",
        "        int mid = lo + (hi - lo) / 2;",
        "        uint32_t gcp = kFuriganaGlyphs[mid].cp;",
        "        if (gcp == cp) return &kFuriganaGlyphs[mid];",
        "        if (gcp < cp) lo = mid + 1;",
        "        else hi = mid - 1;",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "inline int MeasureFuriganaWidth(const std::string &utf8) {",
        "    int total = 0;",
        "    size_t i = 0;",
        "    while (i < utf8.size()) {",
        "        uint8_t c0 = (uint8_t)utf8[i];",
        "        uint32_t cp = 0;",
        "        if (c0 < 0x80) { cp = c0; i += 1; }",
        "        else if ((c0 & 0xE0) == 0xC0 && i + 1 < utf8.size()) {",
        "            cp = ((uint32_t)(c0 & 0x1F) << 6) | ((uint8_t)utf8[i + 1] & 0x3F);",
        "            i += 2;",
        "        } else if ((c0 & 0xF0) == 0xE0 && i + 2 < utf8.size()) {",
        "            cp = ((uint32_t)(c0 & 0x0F) << 12) | (((uint8_t)utf8[i + 1] & 0x3F) << 6) | ((uint8_t)utf8[i + 2] & 0x3F);",
        "            i += 3;",
        "        } else if ((c0 & 0xF8) == 0xF0 && i + 3 < utf8.size()) {",
        "            cp = ((uint32_t)(c0 & 0x07) << 18) | (((uint8_t)utf8[i + 1] & 0x3F) << 12) | (((uint8_t)utf8[i + 2] & 0x3F) << 6) | ((uint8_t)utf8[i + 3] & 0x3F);",
        "            i += 4;",
        "        } else { i += 1; continue; }",
        "        const FuriganaGlyph *g = FindFuriganaGlyph(cp);",
        "        total += g ? (int)g->adv : 6;",
        "    }",
        "    return total;",
        "}",
        "",
        "} // namespace FuriganaFont",
        "",
        "#endif // FURIGANA_FONT_HPP",
        "",
    ])

    with open(OUT_PATH, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))

    print(f"Generated {OUT_PATH}: {len(glyph_meta)} glyphs, {len(bitmap_bytes)} bitmap bytes (font={font_path})")


if __name__ == "__main__":
    main()
