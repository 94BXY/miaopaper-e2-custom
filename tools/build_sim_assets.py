#!/usr/bin/env python3
"""
build_sim_assets.py — 构建固件与模拟器 100% 同源的 7 档点阵字库资产 (8/10/12/14/16/20/24 px)

字号梯队设计（每一档均采用专门调校的手工点阵或清晰像素源，确保最小字也能清晰分辨）：
-  8px : Fusion Pixel 8px 单色手工像素字库 (8178 × 8 B  =  65,424 B, 1 B/行)
- 10px : Fusion Pixel 10px 单色手工像素字库 (8178 × 20 B = 163,560 B, 2 B/行)
- 12px : SimSun 内嵌 12×12 手工精修点阵     (8178 × 24 B = 196,272 B, 2 B/行)
- 14px : SimSun 内嵌 14×14 手工精修点阵     (8178 × 28 B = 228,984 B, 2 B/行)
- 16px : 固件原装 HZK16 点阵                (8178 × 32 B = 261,696 B, 2 B/行)
- 20px : SimSun 20×20 清晰点阵              (8178 × 60 B = 490,680 B, 3 B/行)
- 24px : SimSun 24×24 护眼特大点阵          (8178 × 72 B = 588,816 B, 3 B/行)
"""

from __future__ import annotations

import json
import re
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
TOOLS_FONTS = ROOT / "tools" / "fonts"
FW_DIR = ROOT / "firmware" / "e2_e2s_mp"
FW_TEXT_ASSETS = FW_DIR / "components" / "text" / "assets"
FW_FONTS_H = FW_DIR / "main" / "fonts"
WEB_ASSETS = ROOT / "web" / "assets"

GB_ZONES = 87  # 0xA1..0xF7
GB_COLS = 94   # 0xA1..0xFE
TOTAL_SLOTS = GB_ZONES * GB_COLS  # 8178


def find_simsun() -> str:
    for p in (
        "C:/Windows/Fonts/simsun.ttc",
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/simhei.ttf",
    ):
        if Path(p).exists():
            return p
    raise FileNotFoundError("未找到中文字体 simsun.ttc")


def render_gb2312_font_bin(px: int, row_bytes: int, font_path: str, baseline_y: int) -> bytes:
    """为全部 8178 个 GB2312 区位槽生成 px×px 1bpp 点阵 (MSB-first)。"""
    font = ImageFont.truetype(font_path, px)
    glyph_bytes = px * row_bytes
    out = bytearray(TOTAL_SLOTS * glyph_bytes)

    canvas = Image.new("1", (px * 2, px * 2), 0)
    draw = ImageDraw.Draw(canvas)

    for zone in range(GB_ZONES):
        hi = 0xA1 + zone
        for col in range(GB_COLS):
            lo = 0xA1 + col
            slot = zone * GB_COLS + col
            try:
                ch = bytes([hi, lo]).decode("gb2312")
            except UnicodeDecodeError:
                continue

            draw.rectangle([0, 0, px * 2 - 1, px * 2 - 1], fill=0)
            draw.text((0, baseline_y), ch, fill=1, font=font, anchor="ls")

            base = slot * glyph_bytes
            for y in range(px):
                row_val = 0
                for x in range(px):
                    if canvas.getpixel((x, y)):
                        row_val |= 1 << (row_bytes * 8 - 1 - x)
                for b_idx in range(row_bytes):
                    shift = (row_bytes - 1 - b_idx) * 8
                    out[base + y * row_bytes + b_idx] = (row_val >> shift) & 0xFF

    return bytes(out)


def render_fixed_ascii(w: int, h: int, font_path: str, font_sz: int, baseline_y: int | None = None) -> list[list[int]]:
    """生成 0x20..0x7E 共 95 个 ASCII 字符的紧凑 1bpp 点阵。"""
    font = ImageFont.truetype(font_path, font_sz)
    canvas = Image.new("1", (w * 3, h * 3), 0)
    draw = ImageDraw.Draw(canvas)
    glyphs: list[list[int]] = []

    for code in range(0x20, 0x7F):
        ch = chr(code)
        draw.rectangle([0, 0, w * 3 - 1, h * 3 - 1], fill=0)
        if baseline_y is not None:
            draw.text((0, baseline_y), ch, fill=1, font=font, anchor="ls")
        else:
            draw.text((0, 0), ch, fill=1, font=font)
        rows: list[int] = []
        for y in range(h):
            bits = 0
            for x in range(w):
                if canvas.getpixel((x, y)):
                    bits |= 1 << (w - 1 - x)
            rows.append(bits)
        glyphs.append(rows)
    return glyphs


def parse_gfx_header(header_path: Path, font_symbol: str) -> dict:
    raw_text = header_path.read_text(encoding="utf-8", errors="ignore")
    text = re.sub(r"/\*.*?\*/", "", raw_text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)

    bmp_match = re.search(r"Bitmaps\[\]\s*(?:PROGMEM)?\s*=\s*\{([^}]+)\}", text, re.DOTALL)
    if not bmp_match:
        raise ValueError(f"未在 {header_path} 找到 Bitmaps 数组")
    bmp_bytes = [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", bmp_match.group(1))]

    gly_match = re.search(r"Glyphs\[\]\s*(?:PROGMEM)?\s*=\s*\{(.*?)\};", text, re.DOTALL)
    if not gly_match:
        raise ValueError(f"未在 {header_path} 找到 Glyphs 数组")
    glyphs = []
    for tup in re.findall(r"\{\s*([^}]+)\}", gly_match.group(1)):
        nums = [int(n.strip(), 0) for n in tup.split(",") if n.strip()]
        if len(nums) >= 6:
            glyphs.append(nums[:6])

    meta_match = re.search(
        rf"GFXfont\s+{re.escape(font_symbol)}\s*(?:PROGMEM)?\s*=\s*\{{([^}}]+)\}}",
        text,
        re.DOTALL,
    )
    if not meta_match:
        raise ValueError(f"未在 {header_path} 找到 GFXfont {font_symbol}")
    parts = meta_match.group(1).split(",")
    tail_nums = re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", ",".join(parts[-3:]))
    first, last, y_adv = [int(x, 0) for x in tail_nums[-3:]]

    return {
        "first": first,
        "last": last,
        "yAdvance": y_adv,
        "bitmap": bmp_bytes,
        "glyphs": glyphs,
    }


def main() -> None:
    WEB_ASSETS.mkdir(parents=True, exist_ok=True)
    simsun = find_simsun()
    consola = "C:/Windows/Fonts/consola.ttf" if Path("C:/Windows/Fonts/consola.ttf").exists() else simsun
    fp8 = str(TOOLS_FONTS / "fusion-pixel-8px-monospaced-zh_hans.ms.bitmap.ttf")
    fp10 = str(TOOLS_FONTS / "fusion-pixel-10px-monospaced-zh_hans.ms.bitmap.ttf")

    specs = [
        (8, 1, fp8, 7),
        (10, 2, fp10, 9),
        (12, 2, simsun, 10),
        (14, 2, simsun, 12),
        (20, 3, simsun, 17),
        (24, 3, simsun, 21),
    ]

    generated: dict[int, bytes] = {}
    for px, rb, fpath, base_y in specs:
        blob = render_gb2312_font_bin(px, rb, fpath, base_y)
        generated[px] = blob
        fname = f"hz{px}_gb2312.bin"
        (WEB_ASSETS / fname).write_bytes(blob)
        (FW_TEXT_ASSETS / fname).write_bytes(blob)
        print(f"[OK] {fname}: {len(blob):,} B")

    hz16 = (FW_TEXT_ASSETS / "hz16_gb2312.bin").read_bytes()
    generated[16] = hz16
    (WEB_ASSETS / "hz16_gb2312.bin").write_bytes(hz16)
    print(f"[OK] hz16_gb2312.bin (原装 HZK16): {len(hz16):,} B")

    gfx_bundle = {
        "Inter_UI_16": parse_gfx_header(FW_FONTS_H / "font_ui16.h", "Inter_UI_16"),
        "Inter_Num_26": parse_gfx_header(FW_FONTS_H / "font_num26.h", "Inter_Num_26"),
        "Inter_Clock_66": parse_gfx_header(FW_FONTS_H / "font_clock.h", "Inter_Clock_66"),
        "Dialog_plain_16": parse_gfx_header(FW_FONTS_H / "font16.h", "Dialog_plain_16"),
        "Ascii_4x8": {"w": 4, "h": 8, "rows": render_fixed_ascii(4, 8, fp8, 8, 7)},
        "Ascii_5x10": {"w": 5, "h": 10, "rows": render_fixed_ascii(5, 10, fp10, 10, 9)},
        "Ascii_6x12": {"w": 6, "h": 12, "rows": render_fixed_ascii(6, 12, consola, 12)},
        "Ascii_7x14": {"w": 7, "h": 14, "rows": render_fixed_ascii(7, 14, consola, 14)},
        "Ascii_10x20": {"w": 10, "h": 20, "rows": render_fixed_ascii(10, 20, consola, 20)},
        "Ascii_12x24": {"w": 12, "h": 24, "rows": render_fixed_ascii(12, 24, consola, 24)},
    }
    js_out = (
        "/* Auto-generated 7-tier font bundle — DO NOT EDIT */\n"
        "window.MP_FW_FONTS = "
        + json.dumps(gfx_bundle, separators=(",", ":"))
        + ";\n"
    )
    (WEB_ASSETS / "fw_gfx_fonts.js").write_text(js_out, encoding="utf-8")
    print(f"[OK] fw_gfx_fonts.js: {len(js_out):,} B")


if __name__ == "__main__":
    main()
