#!/usr/bin/env python3
"""
wallpaper_converter.py — 喵喵机 E2 / E2S (250×122 1-bit 墨水屏) 彩色图片转壁纸工具

功能特性：
1. 支持任意彩色/透明底图片 (PNG/JPG/WEBP/BMP)，自动处理 EXIF 方向与白底合成；
2. 支持横屏 (250×122) 与竖屏握持 (122×250 自动逆时针转 90° 写入帧)；
3. 内置墨水屏预处理增强：自动对比度拉伸、亮度/对比度调节、UnsharpMask 锐化（消除低分屏缩图发糊）；
4. 内置 5 种 1-bit 算法：
   - atkinson  : 清晰（Atkinson 误差扩散，高光通透，最适合插画/二次元/人像，默认推荐）
   - floyd     : 细腻（Floyd-Steinberg 误差扩散，灰阶过渡最自然，适合风景/摄影）
   - stucki    : 锐利（Stucki 宽核误差扩散，适合建筑/复杂细节）
   - bayer     : 网点（4×4 Bayer 有序抖动，复古漫画/报刊网点感）
   - threshold : 黑白（Otsu 自动阈值或手动阈值，适合文字语录/书法/简笔画/Logo）
5. 输出标准 4000 字节固件锁屏格式（250×128 列向打包，sy=y+6, bit=1 为黑），以及仿真墨水屏预览图与四宫格对比总表。
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageOps

LOCK_W = 250
LOCK_VISIBLE_H = 122
LOCK_TOTAL_H = 128
LOCK_Y_OFFSET = 6
LOCK_BYTES = (LOCK_W * LOCK_TOTAL_H) // 8  # 4000 bytes

PAPER_RGB = (250, 250, 245)  # 墨水屏纸白底色预览
INK_RGB = (22, 22, 24)       # 墨水屏墨黑预览

DitherMode = Literal["atkinson", "floyd", "stucki", "bayer", "threshold"]

MODE_LABELS: dict[str, str] = {
    "atkinson": "清晰 (Atkinson)",
    "floyd": "细腻 (Floyd-Steinberg)",
    "stucki": "锐利 (Stucki)",
    "bayer": "网点 (Bayer 4x4)",
    "threshold": "黑白 (Threshold)",
}

BAYER_4X4 = np.array(
    [
        [1, 9, 3, 11],
        [13, 5, 15, 7],
        [4, 12, 2, 10],
        [16, 8, 14, 6],
    ],
    dtype=np.float32,
)


@dataclass
class ConvertParams:
    fit: Literal["fill", "contain"] = "fill"
    portrait: bool = False          # True = 按 122x250 竖屏构图后逆时针转 90° 适配顺时针竖握
    dither: DitherMode = "atkinson"
    brightness: int = 0             # -100 .. +100
    contrast: int = 10              # -100 .. +100（默认微增 10 提升墨水屏通透感）
    sharpen: float = 0.65           # 0.0 .. 2.0（默认轻度锐化保留小屏边缘）
    autocontrast: bool = True       # 自动裁掉 0.8% 极值拉伸动态范围
    invert: bool = False
    focus_x: float = 0.5            # fill 裁剪中心 X (0.0 左 .. 1.0 右)
    focus_y: float = 0.5            # fill 裁剪中心 Y (0.0 上 .. 1.0 下)
    zoom: float = 1.0               # 额外缩放倍率 (0.25 .. 4.0)


def load_clean_rgb(src: Path | Image.Image) -> Image.Image:
    """加载图片，修正 EXIF 旋转并将透明区域合成至纯白背景。"""
    im = Image.open(src) if isinstance(src, (str, Path)) else src.copy()
    im = ImageOps.exif_transpose(im)
    if im.mode in ("RGBA", "LA") or (im.mode == "P" and "transparency" in im.info):
        rgba = im.convert("RGBA")
        bg = Image.new("RGBA", rgba.size, (255, 255, 255, 255))
        im = Image.alpha_composite(bg, rgba).convert("RGB")
    else:
        im = im.convert("RGB")
    return im


def compose_canvas(src: Image.Image, params: ConvertParams) -> Image.Image:
    """将源图按横屏 250×122（或竖屏 122×250）构图缩放裁剪，最终返回 250×122 RGB 画布。"""
    target_w = LOCK_VISIBLE_H if params.portrait else LOCK_W
    target_h = LOCK_W if params.portrait else LOCK_VISIBLE_H

    sw, sh = src.size
    zoom = max(0.25, min(4.0, float(params.zoom)))
    if params.fit == "fill":
        base_scale = max(target_w / max(1, sw), target_h / max(1, sh))
    else:
        base_scale = min(target_w / max(1, sw), target_h / max(1, sh))

    scale = base_scale * zoom
    nw = max(1, int(round(sw * scale)))
    nh = max(1, int(round(sh * scale)))
    resized = src.resize((nw, nh), Image.Resampling.LANCZOS)

    canvas = Image.new("RGB", (target_w, target_h), (255, 255, 255))
    fx = max(0.0, min(1.0, float(params.focus_x)))
    fy = max(0.0, min(1.0, float(params.focus_y)))

    if nw >= target_w:
        sx = int(round((nw - target_w) * fx))
        dx = 0
        cw = target_w
    else:
        sx = 0
        dx = (target_w - nw) // 2
        cw = nw

    if nh >= target_h:
        sy = int(round((nh - target_h) * fy))
        dy = 0
        ch = target_h
    else:
        sy = 0
        dy = (target_h - nh) // 2
        ch = nh

    crop = resized.crop((sx, sy, sx + cw, sy + ch))
    canvas.paste(crop, (dx, dy))

    if params.portrait:
        # 机身顺时针转 90° 竖握时，逻辑帧需逆时针转 90° 写入（与 mp_ui_read_portrait 一致）
        canvas = canvas.transpose(Image.Transpose.ROTATE_90)
    return canvas


def preprocess_gray(canvas_rgb: Image.Image, params: ConvertParams) -> np.ndarray:
    """转为浮点灰度并执行自动色阶、锐化、对比度与亮度调节。返回 shape=(122, 250) float32 [0..255]。"""
    gray_im = canvas_rgb.convert("L")
    if params.autocontrast:
        gray_im = ImageOps.autocontrast(gray_im, cutoff=0.8)

    if params.sharpen > 0.01:
        percent = int(round(max(0.0, min(2.0, params.sharpen)) * 110))
        gray_im = gray_im.filter(ImageFilter.UnsharpMask(radius=1.1, percent=percent, threshold=2))

    arr = np.asarray(gray_im, dtype=np.float32)

    if params.contrast != 0:
        cv = max(-100.0, min(100.0, float(params.contrast))) * 1.6
        factor = (259.0 * (cv + 255.0)) / (255.0 * (259.0 - cv))
        arr = (arr - 128.0) * factor + 128.0

    if params.brightness != 0:
        bd = max(-100.0, min(100.0, float(params.brightness))) * 1.25
        arr = arr + bd

    arr = np.clip(arr, 0.0, 255.0)
    if params.invert:
        arr = 255.0 - arr
    return arr


def otsu_threshold(gray: np.ndarray) -> float:
    """计算 Otsu 自适应二值化最佳阈值。"""
    hist, _ = np.histogram(gray.ravel(), bins=256, range=(0, 256))
    total = gray.size
    sum_total = float(np.dot(np.arange(256), hist))
    sum_b = 0.0
    w_b = 0
    max_var = -1.0
    best_t = 128.0
    for t in range(256):
        w_b += int(hist[t])
        if w_b == 0:
            continue
        w_f = total - w_b
        if w_f == 0:
            break
        sum_b += float(t * hist[t])
        m_b = sum_b / w_b
        m_f = (sum_total - sum_b) / w_f
        var_between = float(w_b) * float(w_f) * (m_b - m_f) ** 2
        if var_between > max_var:
            max_var = var_between
            best_t = float(t)
    return best_t


def dither_1bit(gray: np.ndarray, mode: DitherMode = "atkinson", manual_bias: int = 0) -> np.ndarray:
    """
    执行 1-bit 二值化/误差扩散，返回 bool 数组 shape=(122, 250)，True 表示黑墨点 (bit=1)。
    """
    h, w = gray.shape
    work = gray.astype(np.float32).copy()

    if mode == "threshold":
        t = otsu_threshold(work) if manual_bias == 0 else np.clip(128.0 - manual_bias * 1.1, 8.0, 248.0)
        return work < t

    if mode == "bayer":
        tiled = np.tile(BAYER_4X4, (h // 4 + 1, w // 4 + 1))[:h, :w]
        thresh = tiled * 16.0 - 8.0
        return work < thresh

    is_black = np.zeros((h, w), dtype=bool)
    if mode == "atkinson":
        for y in range(h):
            for x in range(w):
                old = work[y, x]
                new_val = 0.0 if old < 128.0 else 255.0
                is_black[y, x] = new_val == 0.0
                err = (old - new_val) / 8.0
                if x + 1 < w:
                    work[y, x + 1] += err
                if x + 2 < w:
                    work[y, x + 2] += err
                if y + 1 < h:
                    if x > 0:
                        work[y + 1, x - 1] += err
                    work[y + 1, x] += err
                    if x + 1 < w:
                        work[y + 1, x + 1] += err
                if y + 2 < h:
                    work[y + 2, x] += err
    elif mode == "floyd":
        for y in range(h):
            for x in range(w):
                old = work[y, x]
                new_val = 0.0 if old < 128.0 else 255.0
                is_black[y, x] = new_val == 0.0
                err = old - new_val
                if x + 1 < w:
                    work[y, x + 1] += err * (7.0 / 16.0)
                if y + 1 < h:
                    if x > 0:
                        work[y + 1, x - 1] += err * (3.0 / 16.0)
                    work[y + 1, x] += err * (5.0 / 16.0)
                    if x + 1 < w:
                        work[y + 1, x + 1] += err * (1.0 / 16.0)
    elif mode == "stucki":
        for y in range(h):
            for x in range(w):
                old = work[y, x]
                new_val = 0.0 if old < 128.0 else 255.0
                is_black[y, x] = new_val == 0.0
                err = old - new_val
                for dy, row_weights in (
                    (0, ((1, 8.0), (2, 4.0))),
                    (1, ((-2, 2.0), (-1, 4.0), (0, 8.0), (1, 4.0), (2, 2.0))),
                    (2, ((-2, 1.0), (-1, 2.0), (0, 4.0), (1, 2.0), (2, 1.0))),
                ):
                    ny = y + dy
                    if ny >= h:
                        continue
                    for dx, wt in row_weights:
                        nx = x + dx
                        if 0 <= nx < w:
                            work[ny, nx] += err * (wt / 42.0)
    else:
        raise ValueError(f"Unsupported dither mode: {mode}")

    return is_black


def pack_lock_bin(is_black: np.ndarray, include_top_black: bool = False) -> bytes:
    """
    按 Miaopaper_e2_e2s 固件规范打包为精确 4000 字节：
    - 虚拟画布 250 × 128，按 8 行一个 band 分组，共 16 个 band；
    - 可见像素 y=0..121 写入 sy = y + 6 (即 6..127)；
    - 字节索引 = (sy >> 3) * 250 + x，位掩码 = 1 << (sy & 7)，bit=1 代表黑像素。
    （注：TransferMedia.kt 默认将隐藏行 sy=0..5 留 0，mp_ui.c 只读取 sy=6..127。）
    """
    if is_black.shape != (LOCK_VISIBLE_H, LOCK_W):
        raise ValueError(f"Expected (122, 250), got {is_black.shape}")

    out = bytearray(LOCK_BYTES)
    if include_top_black:
        for sy in range(LOCK_Y_OFFSET):
            band = (sy >> 3) * LOCK_W
            mask = 1 << (sy & 7)
            for x in range(LOCK_W):
                out[band + x] |= mask

    ys, xs = np.nonzero(is_black)
    for y, x in zip(ys.tolist(), xs.tolist()):
        sy = y + LOCK_Y_OFFSET
        out[(sy >> 3) * LOCK_W + x] |= 1 << (sy & 7)
    return bytes(out)


def unpack_lock_bin(payload: bytes) -> np.ndarray:
    """从 4000B（或 4096B lock.bin）反向解包出 (122, 250) bool 矩阵，用于核验无损一致性。"""
    if len(payload) < LOCK_BYTES:
        raise ValueError(f"Payload too short: {len(payload)} < {LOCK_BYTES}")
    is_black = np.zeros((LOCK_VISIBLE_H, LOCK_W), dtype=bool)
    for y in range(LOCK_VISIBLE_H):
        sy = y + LOCK_Y_OFFSET
        band = (sy >> 3) * LOCK_W
        mask = 1 << (sy & 7)
        for x in range(LOCK_W):
            is_black[y, x] = bool(payload[band + x] & mask)
    return is_black


def render_preview_image(is_black: np.ndarray, scale: int = 3, portrait_view: bool = False) -> Image.Image:
    """生成仿真墨水屏质感预览 PNG（默认放大 3 倍像素点对点无模糊）。"""
    rgb = np.empty((LOCK_VISIBLE_H, LOCK_W, 3), dtype=np.uint8)
    rgb[:, :] = PAPER_RGB
    rgb[is_black] = INK_RGB
    im = Image.fromarray(rgb, mode="RGB")
    if portrait_view:
        # 如果用户选择竖屏壁纸，预览图顺时针转 90° 展示真实竖握观感
        im = im.transpose(Image.Transpose.ROTATE_270)
    if scale > 1:
        im = im.resize((im.width * scale, im.height * scale), Image.Resampling.NEAREST)
    return im


def convert_image(src: Path | Image.Image, params: ConvertParams | None = None) -> tuple[bytes, np.ndarray, Image.Image]:
    """一站式转换：返回 (4000B payload, 122x250 bool 矩阵, 3x 仿真预览图)。"""
    p = params or ConvertParams()
    clean = load_clean_rgb(src)
    canvas = compose_canvas(clean, p)
    gray = preprocess_gray(canvas, p)
    bits = dither_1bit(gray, p.dither, manual_bias=p.brightness if p.dither == "threshold" else 0)
    payload = pack_lock_bin(bits)
    preview = render_preview_image(bits, scale=3, portrait_view=p.portrait)
    return payload, bits, preview


def _load_label_font(size: int = 16) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    for candidate in (
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/simhei.ttf",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    ):
        if Path(candidate).exists():
            try:
                return ImageFont.truetype(candidate, size)
            except OSError:
                pass
    return ImageFont.load_default()


def build_comparison_sheet(
    src: Path | Image.Image,
    out_dir: Path,
    stem: str = "wallpaper",
    base_params: ConvertParams | None = None,
) -> Path:
    """
    一键生成 4 种算法对比总表 PNG，并在 out_dir 下同时输出每种算法对应的 4000B .bin 文件！
    方便用户一眼挑选最满意的墨水屏效果。
    """
    out_dir.mkdir(parents=True, exist_ok=True)
    bp = base_params or ConvertParams()
    clean = load_clean_rgb(src)
    cropped_rgb = compose_canvas(clean, bp)
    cropped_disp = cropped_rgb.transpose(Image.Transpose.ROTATE_270) if bp.portrait else cropped_rgb
    scale = 2
    tile_w = cropped_disp.width * scale
    tile_h = cropped_disp.height * scale

    modes: list[DitherMode] = ["atkinson", "floyd", "bayer", "threshold"]
    tiles: list[tuple[str, Image.Image]] = [
        ("原图裁剪参考", cropped_disp.resize((tile_w, tile_h), Image.Resampling.LANCZOS))
    ]

    for m in modes:
        mp = ConvertParams(
            fit=bp.fit,
            portrait=bp.portrait,
            dither=m,
            brightness=bp.brightness,
            contrast=bp.contrast,
            sharpen=bp.sharpen,
            autocontrast=bp.autocontrast,
            invert=bp.invert,
            focus_x=bp.focus_x,
            focus_y=bp.focus_y,
            zoom=bp.zoom,
        )
        payload, bits, _ = convert_image(clean, mp)
        bin_path = out_dir / f"{stem}_{m}.bin"
        bin_path.write_bytes(payload)
        prev_2x = render_preview_image(bits, scale=scale, portrait_view=bp.portrait)
        prev_3x = render_preview_image(bits, scale=3, portrait_view=bp.portrait)
        prev_3x.save(out_dir / f"{stem}_{m}_preview.png")
        tiles.append((f"{MODE_LABELS[m]} -> {bin_path.name}", prev_2x))

    # 排版为 2 列（首行置中放原图或 3+2 卡片网格）
    pad = 20
    header_h = 34
    card_w = tile_w + 16
    card_h = tile_h + header_h + 16
    cols = 2
    rows = (len(tiles) + cols - 1) // cols
    sheet_w = pad + cols * (card_w + pad)
    sheet_h = pad + rows * (card_h + pad)

    sheet = Image.new("RGB", (sheet_w, sheet_h), (238, 239, 242))
    draw = ImageDraw.Draw(sheet)
    font = _load_label_font(15)

    for idx, (label, tile_im) in enumerate(tiles):
        r, c = divmod(idx, cols)
        x0 = pad + c * (card_w + pad)
        y0 = pad + r * (card_h + pad)
        draw.rounded_rectangle(
            [x0, y0, x0 + card_w, y0 + card_h],
            radius=10,
            fill=(255, 255, 255),
            outline=(205, 208, 214),
            width=1,
        )
        draw.text((x0 + 10, y0 + 8), label, fill=(32, 35, 40), font=font)
        ix = x0 + 8
        iy = y0 + header_h + 4
        sheet.paste(tile_im, (ix, iy))
        draw.rectangle([ix - 1, iy - 1, ix + tile_w, iy + tile_h], outline=(180, 182, 186), width=1)

    sheet_path = out_dir / f"{stem}_comparison_sheet.png"
    sheet.save(sheet_path)
    return sheet_path


def main() -> None:
    ap = argparse.ArgumentParser(description="喵喵机 E2/E2S 彩色图片转 250x122 墨水屏壁纸工具")
    ap.add_argument("input", type=Path, help="输入图片路径 (PNG/JPG/WEBP/BMP)")
    ap.add_argument("-o", "--out-dir", type=Path, default=Path("output"), help="输出目录")
    ap.add_argument("--name", type=str, default="", help="输出文件名前缀（默认取原图名）")
    ap.add_argument("--mode", choices=["atkinson", "floyd", "stucki", "bayer", "threshold"], default="atkinson")
    ap.add_argument("--fit", choices=["fill", "contain"], default="fill", help="fill=铺满裁切, contain=完整留白")
    ap.add_argument("--portrait", action="store_true", help="生成竖屏壁纸（顺时针旋转 90° 竖握观看）")
    ap.add_argument("--brightness", type=int, default=0, help="亮度 -100..100")
    ap.add_argument("--contrast", type=int, default=10, help="对比度 -100..100")
    ap.add_argument("--sharpen", type=float, default=0.65, help="锐化强度 0.0..2.0")
    ap.add_argument("--no-autocontrast", action="store_true", help="关闭自动色阶拉伸")
    ap.add_argument("--invert", action="store_true", help="黑白反色")
    ap.add_argument("--sheet", action="store_true", help="同时生成 4 种算法对比总表与全套 .bin")
    args = ap.parse_args()

    stem = args.name.strip() or args.input.stem
    params = ConvertParams(
        fit=args.fit,
        portrait=args.portrait,
        dither=args.mode,
        brightness=args.brightness,
        contrast=args.contrast,
        sharpen=args.sharpen,
        autocontrast=not args.no_autocontrast,
        invert=args.invert,
    )

    args.out_dir.mkdir(parents=True, exist_ok=True)
    if args.sheet:
        sheet = build_comparison_sheet(args.input, args.out_dir, stem=stem, base_params=params)
        print(f"[OK] 已生成 4 种算法对比总表与全套 .bin: {sheet}")
    else:
        payload, _, preview = convert_image(args.input, params)
        bin_path = args.out_dir / f"{stem}_{args.mode}.bin"
        png_path = args.out_dir / f"{stem}_{args.mode}_preview.png"
        bin_path.write_bytes(payload)
        preview.save(png_path)
        print(f"[OK] 壁纸数据 ({len(payload)} B): {bin_path}")
        print(f"[OK] 预览图片 ({preview.width}x{preview.height}): {png_path}")


if __name__ == "__main__":
    main()
