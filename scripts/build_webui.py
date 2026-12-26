import gzip
import os
import sys


def _append_c_array(lines: list[str], sym: str, data: bytes) -> None:
    lines.append(f"static const size_t {sym}_LEN = {len(data)};")
    lines.append(f"static const uint8_t {sym}[] = {{")
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")


def generate_web_ui_header(project_dir: str) -> None:
    html_path = os.path.join(project_dir, "web", "index.html")
    out_path = os.path.join(project_dir, "src", "web_ui_gz.h")
    if not os.path.exists(html_path):
        print(f"[build_webui] WARNING: {html_path} not found, skipping.")
        return

    with open(html_path, "rb") as f:
        raw = f.read()

    gz = gzip.compress(raw, compresslevel=9, mtime=0)

    lines = [
        "#pragma once",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f"// Auto-generated from web/index.html ({len(raw)} bytes -> {len(gz)} bytes gzip) + icons",
    ]
    _append_c_array(lines, "WEB_UI_GZ", gz)

    assets = [
        ("WEB_ICON_192", os.path.join(project_dir, "web", "icon-192.png")),
        ("WEB_ICON_512", os.path.join(project_dir, "web", "icon-512.png")),
        ("WEB_FAVICON_SVG", os.path.join(project_dir, "web", "favicon.svg")),
        ("WEB_IMG_SOLAR", os.path.join(project_dir, "web", "img", "solar.webp")),
        ("WEB_IMG_GRID", os.path.join(project_dir, "web", "img", "grid.webp")),
        ("WEB_IMG_INVERTER", os.path.join(project_dir, "web", "img", "inverter.webp")),
        ("WEB_IMG_HOUSE", os.path.join(project_dir, "web", "img", "house.webp")),
        ("WEB_IMG_BATTERY", os.path.join(project_dir, "web", "img", "battery.webp")),
    ]
    for sym, apath in assets:
        if os.path.exists(apath):
            with open(apath, "rb") as af:
                _append_c_array(lines, sym, af.read())
        else:
            print(f"[build_webui] WARNING: {apath} not found.")
            _append_c_array(lines, sym, b"")

    content = "\n".join(lines)

    if os.path.exists(out_path):
        with open(out_path, "r", encoding="utf-8") as f:
            if f.read() == content:
                return

    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    print(f"[build_webui] Generated {out_path} ({len(raw)} -> {len(gz)} bytes gzip + icons)")


if "Import" in globals():
    Import("env")  # type: ignore[name-defined]
    generate_web_ui_header(env["PROJECT_DIR"])  # type: ignore[name-defined]
elif __name__ == "__main__":
    proj = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if len(sys.argv) > 1:
        proj = os.path.abspath(sys.argv[1])
    generate_web_ui_header(proj)
