import gzip
import os
import re
import sys

# Soft budget for the gzipped index.html (flash slot is only 1920 KiB)
GZ_LIMIT_KB = 95
I18N_LANGS = ("en", "ru", "ua")

_I18N_ENTRY = re.compile(r"[\s,]*([A-Za-z_]\w*)\s*:\s*'((?:[^'\\]|\\.)*)'")
_I18N_BLOCK_OPEN = re.compile(r"[\s,]*([A-Za-z_]\w*)\s*:\s*\{")
_I18N_BLOCK_CLOSE = re.compile(r"[\s,]*\}")


def _fail(msg: str) -> None:
    print(f"[build_webui] ERROR: {msg}", file=sys.stderr)
    sys.exit(1)


def _read_asset(path: str) -> bytes:
    if not os.path.isfile(path):
        _fail(f"required asset not found: {path}")
    with open(path, "rb") as f:
        data = f.read()
    if not data:
        _fail(f"required asset is empty: {path}")
    return data


def _append_c_array(lines: list[str], sym: str, data: bytes) -> None:
    lines.append(f"static const size_t {sym}_LEN = {len(data)};")
    lines.append(f"static const uint8_t {sym}[] = {{")
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")


def _parse_i18n(html: str) -> dict[str, list[str]]:
    """Reads `const I18N={en:{key:'...'},ru:{...},ua:{...}};` into {lang: [keys]}."""
    marker = "const I18N={"
    start = html.find(marker)
    if start < 0:
        _fail("I18N table not found in web/index.html")
    pos = start + len(marker)
    langs: dict[str, list[str]] = {}
    while True:
        block = _I18N_BLOCK_OPEN.match(html, pos)
        if not block:
            break
        keys: list[str] = []
        pos = block.end()
        while True:
            entry = _I18N_ENTRY.match(html, pos)
            if not entry:
                break
            keys.append(entry.group(1))
            pos = entry.end()
        close = _I18N_BLOCK_CLOSE.match(html, pos)
        if not close:
            line = html.count("\n", 0, pos) + 1
            _fail(f"cannot parse I18N block '{block.group(1)}' near web/index.html:{line}")
        pos = close.end()
        langs[block.group(1)] = keys
    return langs


def _check_i18n(html: str) -> None:
    langs = _parse_i18n(html)
    absent = [lang for lang in I18N_LANGS if lang not in langs]
    if absent:
        _fail(f"I18N languages missing: {', '.join(absent)}")

    all_keys = set().union(*(langs[lang] for lang in I18N_LANGS))
    problems = []
    for lang in I18N_LANGS:
        keys = langs[lang]
        missing = sorted(all_keys - set(keys))
        if missing:
            problems.append(f"{lang}: missing {', '.join(missing)}")
        dups = sorted({k for k in keys if keys.count(k) > 1})
        if dups:
            print(f"[build_webui] WARNING: duplicate I18N keys in {lang}: {', '.join(dups)}")
    if problems:
        _fail("I18N keys are not symmetric -> " + "; ".join(problems))
    print(f"[build_webui] I18N OK: {len(all_keys)} keys x {len(I18N_LANGS)} languages")


def generate_web_ui_header(project_dir: str) -> None:
    web_dir = os.path.join(project_dir, "web")
    out_path = os.path.join(project_dir, "src", "web_ui_gz.h")

    raw = _read_asset(os.path.join(web_dir, "index.html"))
    _check_i18n(raw.decode("utf-8"))

    gz = gzip.compress(raw, compresslevel=9, mtime=0)
    gz_kb = len(gz) / 1024
    print(f"[build_webui] index.html: {len(raw) / 1024:.1f} KB -> {gz_kb:.1f} KB gzip (limit {GZ_LIMIT_KB} KB)")
    if gz_kb > GZ_LIMIT_KB:
        print(f"[build_webui] WARNING: gzipped index.html exceeds the limit by {gz_kb - GZ_LIMIT_KB:.1f} KB")

    lines = [
        "#pragma once",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f"// Auto-generated from web/index.html ({len(raw)} bytes -> {len(gz)} bytes gzip) + icons",
    ]
    _append_c_array(lines, "WEB_UI_GZ", gz)

    assets = [
        ("WEB_ICON_192", os.path.join(web_dir, "icon-192.png")),
        ("WEB_ICON_512", os.path.join(web_dir, "icon-512.png")),
        ("WEB_FAVICON_SVG", os.path.join(web_dir, "favicon.svg")),
        ("WEB_IMG_SOLAR", os.path.join(web_dir, "img", "solar.webp")),
        ("WEB_IMG_GRID", os.path.join(web_dir, "img", "grid.webp")),
        ("WEB_IMG_INVERTER", os.path.join(web_dir, "img", "inverter.webp")),
        ("WEB_IMG_HOUSE", os.path.join(web_dir, "img", "house.webp")),
        ("WEB_IMG_BATTERY", os.path.join(web_dir, "img", "battery.webp")),
    ]
    for sym, apath in assets:
        _append_c_array(lines, sym, _read_asset(apath))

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
