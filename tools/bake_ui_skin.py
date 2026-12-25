#!/usr/bin/env python3
"""Bake the 2000s Dreamcast Video Player glossy background and icon sheet into a C header.

Outputs src/player/dcv_ui_skin.h containing:
  - dcv_ui_bg_565[256 * 256]      (128 KB RGB565 backdrop with Dreamcast swirl watermarks)
  - dcv_ui_icons_4444[256 * 64]   (32 KB ARGB4444 sheet of 16 32x32 crisp icons)
"""

import math
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

OUT_HDR = Path(r"D:\workspace\dc-homebrew\dc-videocodec\src\player\dcv_ui_skin.h")


def draw_swirl(img, cx, cy, max_r, color, width=3.0, turns=2.3):
    drw = ImageDraw.Draw(img, "RGBA")
    pts = []
    for i in range(160):
        t = i / 159.0
        ang = t * turns * 2.0 * math.pi + 0.3
        rad = t * max_r
        pts.append((cx + math.cos(ang) * rad, cy + math.sin(ang) * rad))
    for i in range(len(pts) - 1):
        drw.line([pts[i], pts[i + 1]], fill=color, width=max(1, int(round(width))))


def bake_bg():
    w, h = 256, 256
    bg = Image.new("RGBA", (w, h), (16, 48, 128, 255))
    drw = ImageDraw.Draw(bg, "RGBA")
    for y in range(h):
        t = y / float(h - 1)
        r = int(20 + 28 * (1.0 - t) + 18 * math.sin(t * math.pi))
        g = int(52 + 64 * (1.0 - t) + 22 * math.sin(t * math.pi))
        b = int(140 + 82 * (1.0 - t) + 16 * math.sin(t * math.pi))
        drw.line([(0, y), (w, y)], fill=(r, g, b, 255))

    glow = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow, "RGBA")
    gd.ellipse([-56, -54, 168, 138], fill=(95, 180, 255, 72))
    gd.ellipse([120, 128, 304, 308], fill=(120, 210, 255, 48))
    glow = glow.filter(ImageFilter.GaussianBlur(18))
    bg = Image.alpha_composite(bg, glow)

    wm = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    draw_swirl(wm, 48, 31, 38, (10, 28, 86, 62), width=6, turns=2.3)
    draw_swirl(wm, 214, 168, 34, (10, 28, 86, 54), width=5, turns=2.2)
    draw_swirl(wm, 24, 228, 36, (10, 28, 86, 50), width=6, turns=2.2)
    bg = Image.alpha_composite(bg, wm).convert("RGB")

    px = bg.tobytes()
    out = []
    for i in range(0, len(px), 3):
        r, g, b = px[i], px[i + 1], px[i + 2]
        out.append(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3))
    return out


def bake_icons():
    # 256 x 64 = 8 columns x 2 rows of 32x32 cells
    sheet = Image.new("RGBA", (256, 64), (0, 0, 0, 0))
    col = (255, 255, 255, 255)
    orange = (255, 120, 44, 255)

    def cell(idx):
        return (idx % 8) * 32 + 16, (idx // 8) * 32 + 16

    d = ImageDraw.Draw(sheet, "RGBA")
    # 0: stop
    cx, cy = cell(0)
    d.rectangle((cx - 8, cy - 8, cx + 8, cy + 8), fill=col)
    # 1: play
    cx, cy = cell(1)
    d.polygon([(cx - 7, cy - 10), (cx - 7, cy + 10), (cx + 10, cy)], fill=col)
    # 2: pause
    cx, cy = cell(2)
    d.rectangle((cx - 8, cy - 10, cx - 2, cy + 10), fill=col)
    d.rectangle((cx + 2, cy - 10, cx + 8, cy + 10), fill=col)
    # 3: rw
    cx, cy = cell(3)
    d.polygon([(cx, cy - 8), (cx, cy + 8), (cx - 11, cy)], fill=col)
    d.polygon([(cx + 11, cy - 8), (cx + 11, cy + 8), (cx, cy)], fill=col)
    # 4: ff
    cx, cy = cell(4)
    d.polygon([(cx - 11, cy - 8), (cx - 11, cy + 8), (cx, cy)], fill=col)
    d.polygon([(cx, cy - 8), (cx, cy + 8), (cx + 11, cy)], fill=col)
    # 5: prev
    cx, cy = cell(5)
    d.rectangle((cx - 10, cy - 8, cx - 6, cy + 8), fill=col)
    d.polygon([(cx + 9, cy - 8), (cx + 9, cy + 8), (cx - 5, cy)], fill=col)
    # 6: next
    cx, cy = cell(6)
    d.polygon([(cx - 9, cy - 8), (cx - 9, cy + 8), (cx + 5, cy)], fill=col)
    d.rectangle((cx + 6, cy - 8, cx + 10, cy + 8), fill=col)
    # 7: full
    cx, cy = cell(7)
    d.line([(cx - 10, cy - 4), (cx - 10, cy - 10), (cx - 4, cy - 10)], fill=col, width=3)
    d.line([(cx + 4, cy - 10), (cx + 10, cy - 10), (cx + 10, cy - 4)], fill=col, width=3)
    d.line([(cx - 10, cy + 4), (cx - 10, cy + 10), (cx - 4, cy + 10)], fill=col, width=3)
    d.line([(cx + 4, cy + 10), (cx + 10, cy + 10), (cx + 10, cy + 4)], fill=col, width=3)
    # 8: mode
    cx, cy = cell(8)
    d.rounded_rectangle((cx - 10, cy - 7, cx + 10, cy + 7), radius=3, outline=col, width=3)
    d.line([(cx - 5, cy), (cx + 5, cy)], fill=col, width=2)
    # 9: config gear
    cx, cy = cell(9)
    d.ellipse((cx - 8, cy - 8, cx + 8, cy + 8), outline=col, width=4)
    for k in range(8):
        a = k * math.pi / 4.0
        d.ellipse((cx + math.cos(a) * 9 - 2, cy + math.sin(a) * 9 - 2,
                   cx + math.cos(a) * 9 + 2, cy + math.sin(a) * 9 + 2), fill=col)
    # 10: exit orange swirl
    cx, cy = cell(10)
    draw_swirl(sheet, cx, cy, 11.5, orange, width=2.8, turns=2.2)
    # 11: logo swirl (slightly larger)
    cx, cy = cell(11)
    draw_swirl(sheet, cx, cy, 13.0, orange, width=3.2, turns=2.25)
    # 12: scrubber thumb
    cx, cy = cell(12)
    d.ellipse((cx - 11, cy - 11, cx + 11, cy + 11), fill=(215, 245, 255, 255),
              outline=(65, 165, 255, 255), width=3)
    # 13: left triangle
    cx, cy = cell(13)
    d.polygon([(cx + 5, cy - 8), (cx + 5, cy + 8), (cx - 6, cy)], fill=col)
    # 14: right triangle
    cx, cy = cell(14)
    d.polygon([(cx - 5, cy - 8), (cx - 5, cy + 8), (cx + 6, cy)], fill=col)
    # 15: small play arrow
    cx, cy = cell(15)
    d.polygon([(cx - 5, cy - 7), (cx - 5, cy + 7), (cx + 7, cy)], fill=col)

    px = sheet.tobytes()
    out = []
    for i in range(0, len(px), 4):
        r, g, b, a = px[i], px[i + 1], px[i + 2], px[i + 3]
        out.append(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4))
    return out


def format_u16_array(name, data):
    lines = [
        f"static const uint16_t {name}[{len(data)}u] __attribute__((aligned(32))) = {{"
    ]
    for i in range(0, len(data), 12):
        chunk = ", ".join(f"0x{v:04x}u" for v in data[i:i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main():
    bg = bake_bg()
    icons = bake_icons()
    hdr = "\n".join([
        "/* dc-videocodec: Baked 2000s glossy UI backdrop & icon atlas",
        "   Generated by tools/bake_ui_skin.py. */",
        "#ifndef DCV_UI_SKIN_H",
        "#define DCV_UI_SKIN_H",
        "",
        "#include <stdint.h>",
        "",
        "#define DCV_UI_BG_W      256u",
        "#define DCV_UI_BG_H      256u",
        "#define DCV_UI_ICONS_W   256u",
        "#define DCV_UI_ICONS_H    64u",
        "",
        format_u16_array("dcv_ui_bg_565", bg),
        "",
        format_u16_array("dcv_ui_icons_4444", icons),
        "",
        "#endif /* DCV_UI_SKIN_H */",
        "",
    ])
    OUT_HDR.write_text(hdr, encoding="utf-8", newline="\n")
    print(f"Wrote {OUT_HDR} (bg={len(bg)*2}B, icons={len(icons)*2}B)")


if __name__ == "__main__":
    main()
