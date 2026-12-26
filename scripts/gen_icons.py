"""Generate crisp maskable Android PWA icons (192/512 PNG) and favicon.svg."""
import math
import os
from PIL import Image, ImageDraw

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB_DIR = os.path.join(ROOT, "web")


def lerp_rgb(c1, c2, t: float):
    t = max(0.0, min(1.0, t))
    return tuple(int(c1[i] + (c2[i] - c1[i]) * t) for i in range(3))


def render_icon(size: int, out_path: str) -> None:
    s = size * 4  # 4x supersampling for clean anti-aliased edges
    img = Image.new("RGBA", (s, s), (9, 13, 22, 255))
    px = img.load()
    cx, cy = s * 0.5, s * 0.42
    max_r = s * 0.72
    c_in = (24, 42, 74)
    c_out = (9, 13, 22)
    for y in range(s):
        dy = y - cy
        for x in range(s):
            dx = x - cx
            d = math.hypot(dx, dy) / max_r
            r, g, b = lerp_rgb(c_in, c_out, d ** 1.15)
            px[x, y] = (r, g, b, 255)

    draw = ImageDraw.Draw(img, "RGBA")

    # Subtle outer accent ring inside Android maskable 72% safe zone
    pad = int(s * 0.14)
    draw.ellipse(
        [pad, pad, s - pad, s - pad],
        outline=(56, 189, 248, 52),
        width=max(2, int(s * 0.008)),
    )

    # Golden Sun in upper-right (inside safe zone)
    sx, sy = s * 0.61, s * 0.36
    sr = s * 0.095
    draw.ellipse([sx - sr * 1.45, sy - sr * 1.45, sx + sr * 1.45, sy + sr * 1.45], fill=(245, 158, 11, 36))
    for i in range(8):
        ang = i * math.pi / 4.0
        r1 = sr * 1.25
        r2 = sr * 1.72
        draw.line(
            [(sx + math.cos(ang) * r1, sy + math.sin(ang) * r1),
             (sx + math.cos(ang) * r2, sy + math.sin(ang) * r2)],
            fill=(251, 191, 36, 255),
            width=max(3, int(s * 0.022)),
        )
    draw.ellipse([sx - sr, sy - sr, sx + sr, sy + sr], fill=(251, 191, 36, 255))

    # Isometric Solar Panel (center-left)
    panel = [
        (s * 0.27, s * 0.39),
        (s * 0.56, s * 0.39),
        (s * 0.62, s * 0.63),
        (s * 0.21, s * 0.63),
    ]
    draw.polygon(panel, fill=(15, 43, 82, 245))
    lw = max(3, int(s * 0.018))
    draw.line(panel + [panel[0]], fill=(56, 189, 248, 255), width=lw, joint="curve")

    # Internal PV grid lines
    gw = max(2, int(s * 0.010))
    for frac in (0.35, 0.68):
        x0 = s * (0.27 - 0.06 * frac)
        x1 = s * (0.56 + 0.06 * frac)
        y = s * (0.39 + 0.24 * frac)
        draw.line([(x0, y), (x1, y)], fill=(56, 189, 248, 175), width=gw)
    for frac in (0.34, 0.67):
        xt = s * (0.27 + 0.29 * frac)
        xb = s * (0.21 + 0.41 * frac)
        draw.line([(xt, s * 0.39), (xb, s * 0.63)], fill=(56, 189, 248, 175), width=gw)

    # Panel stand
    stand_w = max(3, int(s * 0.020))
    draw.line([(s * 0.415, s * 0.63), (s * 0.415, s * 0.72)], fill=(148, 163, 184, 255), width=stand_w)
    draw.line([(s * 0.32, s * 0.72), (s * 0.51, s * 0.72)], fill=(148, 163, 184, 255), width=stand_w)

    # Emerald Energy Bolt (lower-right inside safe zone)
    bx, by = s * 0.69, s * 0.63
    br = s * 0.115
    draw.ellipse([bx - br, by - br, bx + br, by + br], fill=(16, 185, 129, 235), outline=(74, 222, 128, 255), width=max(2, int(s * 0.012)))
    bolt = [
        (bx + s * 0.012, by - s * 0.062),
        (bx - s * 0.042, by + s * 0.008),
        (bx - s * 0.004, by + s * 0.008),
        (bx - s * 0.018, by + s * 0.062),
        (bx + s * 0.042, by - s * 0.008),
        (bx + s * 0.004, by - s * 0.008),
    ]
    draw.polygon(bolt, fill=(248, 250, 252, 255))

    out = img.resize((size, size), Image.Resampling.LANCZOS).convert("RGB")
    out = out.quantize(colors=128, method=Image.Quantize.MEDIANCUT)
    out.save(out_path, format="PNG", optimize=True)


def write_svg(out_path: str) -> None:
    svg = (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
        '<rect width="64" height="64" rx="14" fill="#0d172a"/>'
        '<circle cx="40" cy="22" r="6" fill="#fbbf24"/>'
        '<path d="M40 11v3M40 30v3M29 22h3M48 22h3M32.2 14.2l2.1 2.1M45.7 27.7l2.1 2.1M32.2 29.8l2.1-2.1M45.7 16.3l2.1-2.1" stroke="#fbbf24" stroke-width="2" stroke-linecap="round"/>'
        '<polygon points="16,25 36,25 40,42 12,42" fill="#0f2b52" stroke="#38bdf8" stroke-width="2" stroke-linejoin="round"/>'
        '<path d="M14 33h24M26 25v17" stroke="#38bdf8" stroke-width="1.2" opacity=".8"/>'
        '<path d="M26 42v6M20 48h12" stroke="#94a3b8" stroke-width="2.2" stroke-linecap="round"/>'
        '<circle cx="46" cy="43" r="8" fill="#10b981"/>'
        '<polygon points="47,38 43,43 46,43 45,48 49,43 46,43" fill="#fff"/>'
        '</svg>\n'
    )
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(svg)


if __name__ == "__main__":
    p192 = os.path.join(WEB_DIR, "icon-192.png")
    p512 = os.path.join(WEB_DIR, "icon-512.png")
    psvg = os.path.join(WEB_DIR, "favicon.svg")
    render_icon(192, p192)
    render_icon(512, p512)
    write_svg(psvg)
    print(f"Generated: 192={os.path.getsize(p192)}B, 512={os.path.getsize(p512)}B, svg={os.path.getsize(psvg)}B")
