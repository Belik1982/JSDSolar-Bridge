#!/usr/bin/env python3
"""Convert raw isometric node illustrations on white background into transparent 240x240 WebP icons."""

from collections import deque
import glob
import os
import sys
from PIL import Image


def remove_white_bg_flood(img: Image.Image, remove_enclosed_white: bool = False) -> Image.Image:
    rgba = img.convert("RGBA")
    w, h = rgba.size
    px = rgba.load()

    def whiten_dist(r: int, g: int, b: int) -> float:
        # Max channel distance from pure white (255,255,255)
        dr = 255 - r
        dg = 255 - g
        db = 255 - b
        return (dr * dr + dg * dg + db * db) ** 0.5

    # Thresholds for JPG compression noise on pure white background
    T_FULL = 36.0
    T_SOFT = 72.0

    visited = bytearray(w * h)
    q = deque()

    def try_seed(x: int, y: int) -> None:
        idx = y * w + x
        if visited[idx]:
            return
        r, g, b, _ = px[x, y]
        if whiten_dist(r, g, b) <= T_FULL:
            visited[idx] = 1
            q.append((x, y))

    for x in range(w):
        try_seed(x, 0)
        try_seed(x, h - 1)
    for y in range(h):
        try_seed(0, y)
        try_seed(w - 1, y)

    # For lattice structures (like grid pylon), enclosed near-pure-white pockets are sky holes
    if remove_enclosed_white:
        for y in range(h):
            for x in range(w):
                r, g, b, _ = px[x, y]
                if r >= 242 and g >= 242 and b >= 242 and max(r, g, b) - min(r, g, b) <= 8:
                    idx = y * w + x
                    if not visited[idx]:
                        visited[idx] = 1
                        q.append((x, y))

    while q:
        cx, cy = q.popleft()
        px[cx, cy] = (0, 0, 0, 0)
        for nx, ny in ((cx - 1, cy), (cx + 1, cy), (cx, cy - 1), (cx, cy + 1)):
            if 0 <= nx < w and 0 <= ny < h:
                nidx = ny * w + nx
                if not visited[nidx]:
                    r, g, b, _ = px[nx, ny]
                    if whiten_dist(r, g, b) <= T_FULL:
                        visited[nidx] = 1
                        q.append((nx, ny))

    # Feather & decontaminate 2px fringe adjacent to transparent background
    for _ in range(2):
        updates = []
        for y in range(h):
            for x in range(w):
                r, g, b, a = px[x, y]
                if a == 0:
                    continue
                adj_bg = False
                for nx, ny in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
                    if 0 <= nx < w and 0 <= ny < h and px[nx, ny][3] == 0:
                        adj_bg = True
                        break
                if not adj_bg:
                    continue
                d = whiten_dist(r, g, b)
                if d <= T_FULL:
                    updates.append((x, y, (0, 0, 0, 0)))
                elif d < T_SOFT:
                    t = (d - T_FULL) / (T_SOFT - T_FULL)
                    new_a = max(1, min(254, int(a * t)))
                    alpha_f = new_a / 255.0
                    # Decontaminate white background bleed: C_fg = (C_obs - (1 - a)*255) / a
                    nr = max(0, min(255, int((r - (1.0 - alpha_f) * 255.0) / alpha_f)))
                    ng = max(0, min(255, int((g - (1.0 - alpha_f) * 255.0) / alpha_f)))
                    nb = max(0, min(255, int((b - (1.0 - alpha_f) * 255.0) / alpha_f)))
                    updates.append((x, y, (nr, ng, nb, new_a)))
        for x, y, col in updates:
            px[x, y] = col

    return rgba


def fit_tight_webp(rgba: Image.Image, max_dim: int = 240, pad: int = 2) -> Image.Image:
    bbox = rgba.getbbox()
    if bbox:
        rgba = rgba.crop(bbox)
    cw, ch = rgba.size
    target = max(1, max_dim - 2 * pad)
    scale = min(target / max(cw, 1), target / max(ch, 1))
    nw = max(1, int(round(cw * scale)))
    nh = max(1, int(round(ch * scale)))
    resized = rgba.resize((nw, nh), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (nw + 2 * pad, nh + 2 * pad), (0, 0, 0, 0))
    canvas.paste(resized, (pad, pad), resized)
    return canvas


def main() -> None:
    if len(sys.argv) < 3:
        print("Usage: process_node_icons.py <artifact_dir> <out_dir> [sheet_path]")
        sys.exit(1)

    art_dir = sys.argv[1]
    out_dir = sys.argv[2]
    sheet_path = sys.argv[3] if len(sys.argv) > 3 else None
    os.makedirs(out_dir, exist_ok=True)

    specs = [
        ("solar", "raw_solar_*.jpg", False),
        ("grid", "raw_grid_*.jpg", True),
        ("inverter", "raw_inverter_*.jpg", False),
        ("house", "raw_house_clean_*.jpg", False),
        ("battery", "raw_battery_*.jpg", False),
    ]

    processed = []
    for name, pat, enc_white in specs:
        matches = sorted(glob.glob(os.path.join(art_dir, pat)))
        if not matches:
            raise FileNotFoundError(f"No match for {pat} in {art_dir}")
        src = matches[-1]
        img = Image.open(src)
        rgba = remove_white_bg_flood(img, remove_enclosed_white=enc_white)
        final = fit_tight_webp(rgba, max_dim=240, pad=2)
        out_webp = os.path.join(out_dir, f"{name}.webp")
        final.save(out_webp, format="WEBP", quality=76, method=6)
        sz = os.path.getsize(out_webp)
        print(f"{name}.webp: {sz} bytes {final.size} (from {os.path.basename(src)})")
        processed.append((name, final))

    if sheet_path:
        os.makedirs(os.path.dirname(sheet_path), exist_ok=True)
        # Render dark (#090d16) top row and light (#fffaf4) bottom row for visual verification
        tile = 240
        sheet = Image.new("RGB", (tile * len(processed), tile * 2), (9, 13, 22))
        light_strip = Image.new("RGB", (tile * len(processed), tile), (255, 250, 244))
        sheet.paste(light_strip, (0, tile))
        for idx, (_, im) in enumerate(processed):
            ox = idx * tile + (tile - im.width) // 2
            oy = (tile - im.height) // 2
            sheet.paste(im, (ox, oy), im)
            sheet.paste(im, (ox, tile + oy), im)
        sheet.save(sheet_path)
        print(f"Verification sheet saved to {sheet_path}")


if __name__ == "__main__":
    main()
