#!/usr/bin/env python3
"""Convert a PNG/JPG portrait into a circular-masked LVGL 9 RGB565 C image asset.

Usage:
    python3 convert_hologram.py [input.png] [output_prefix] [--size 300]

Defaults:
    input:         firmware/assets/cyberbot_hologram.png
    output_prefix: firmware/main/cyberbot_hologram  (writes .h and .c)
    size:          300 (300x300 RGB565 = 180 KB in Flash XIP, 0 B DRAM/PSRAM)

Swap in your own artwork at any time by replacing
`firmware/assets/cyberbot_hologram.png` and re-running this script.
"""

from __future__ import annotations

import argparse
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def load_rgb_image(path: Path, size: int) -> tuple[int, int, bytes]:
    """Load and resize input image to (size, size) RGB24 bytes."""
    try:
        from PIL import Image  # type: ignore[import-not-found]

        img = Image.open(path).convert("RGB")
        # Center-crop to square before resizing
        w, h = img.size
        side = min(w, h)
        left = (w - side) // 2
        top = (h - side) // 2
        img = img.crop((left, top, left + side, top + side))
        img = img.resize((size, size), Image.Resampling.LANCZOS)
        return size, size, img.tobytes()
    except ImportError:
        pass

    # Zero-dependency fallback on macOS using built-in `sips` -> 24/32-bit BMP
    sips = shutil.which("sips")
    if sips:
        with tempfile.TemporaryDirectory() as tmpdir:
            bmp_path = Path(tmpdir) / "resized.bmp"
            subprocess.run(
                [
                    sips,
                    "-z",
                    str(size),
                    str(size),
                    "-s",
                    "format",
                    "bmp",
                    str(path),
                    "--out",
                    str(bmp_path),
                ],
                check=True,
                capture_output=True,
            )
            return decode_bmp_to_rgb(bmp_path.read_bytes())

    raise RuntimeError(
        "Install Pillow (`pip install pillow`) or run on macOS with `sips` available."
    )


def decode_bmp_to_rgb(data: bytes) -> tuple[int, int, bytes]:
    """Decode an uncompressed 24-bit or 32-bit BMP into top-down RGB24 bytes."""
    if data[:2] != b"BM":
        raise ValueError("Invalid BMP header")
    pixel_offset = struct.unpack_from("<I", data, 10)[0]
    width, height_signed = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    top_down = height_signed < 0
    height = abs(height_signed)

    if bpp not in (24, 32):
        raise ValueError(f"Unsupported BMP bpp: {bpp}")

    bytes_per_px = bpp // 8
    row_stride = ((width * bytes_per_px + 3) // 4) * 4
    out = bytearray(width * height * 3)

    for y in range(height):
        src_y = y if top_down else (height - 1 - y)
        row_start = pixel_offset + src_y * row_stride
        dst_row = y * width * 3
        for x in range(width):
            px = row_start + x * bytes_per_px
            b = data[px]
            g = data[px + 1]
            r = data[px + 2]
            out[dst_row + x * 3] = r
            out[dst_row + x * 3 + 1] = g
            out[dst_row + x * 3 + 2] = b

    return width, height, bytes(out)


def convert_to_circular_rgb565(width: int, height: int, rgb: bytes) -> bytes:
    """Apply a smooth circular fade-to-black mask and encode little-endian RGB565."""
    cx = (width - 1) / 2.0
    cy = (height - 1) / 2.0
    radius = min(width, height) / 2.0
    inner_fade = radius * 0.84  # Start smooth holographic vignette fade at 84% radius

    out = bytearray(width * height * 2)
    idx = 0
    for y in range(height):
        dy = y - cy
        for x in range(width):
            dx = x - cx
            dist = math.hypot(dx, dy)
            r = rgb[idx]
            g = rgb[idx + 1]
            b = rgb[idx + 2]
            idx += 3

            if dist >= radius:
                r = g = b = 0
            elif dist > inner_fade:
                t = (radius - dist) / (radius - inner_fade)
                # Smoothstep ease into pure OLED black (#000000)
                fade = t * t * (3.0 - 2.0 * t)
                r = int(r * fade)
                g = int(g * fade)
                b = int(b * fade)

            # Pure black background threshold cleanup (avoid faint dark gray halo on AMOLED)
            if r < 6 and g < 8 and b < 10:
                r = g = b = 0

            rgb565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out_pos = (y * width + x) * 2
            out[out_pos] = rgb565 & 0xFF
            out[out_pos + 1] = (rgb565 >> 8) & 0xFF

    return bytes(out)


def write_lvgl_c_asset(
    symbol: str,
    width: int,
    height: int,
    rgb565: bytes,
    out_prefix: Path,
) -> None:
    """Emit LVGL 9 `lv_image_dsc_t` header and Flash-resident C source."""
    h_path = out_prefix.with_suffix(".h")
    c_path = out_prefix.with_suffix(".c")

    h_content = f"""#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {{
#endif

extern const lv_image_dsc_t {symbol};

#ifdef __cplusplus
}}
#endif
"""
    h_path.write_text(h_content, encoding="utf-8")

    stride = width * 2
    lines = [
        "/* Auto-generated by firmware/assets/convert_hologram.py — do not hand-edit. */",
        f'#include "{h_path.name}"',
        "",
        "#ifndef LV_ATTRIBUTE_MEM_ALIGN",
        "#define LV_ATTRIBUTE_MEM_ALIGN",
        "#endif",
        "",
        f"static const LV_ATTRIBUTE_MEM_ALIGN uint8_t {symbol}_map[{len(rgb565)}] = {{",
    ]

    for offset in range(0, len(rgb565), 16):
        chunk = rgb565[offset : offset + 16]
        hex_vals = ", ".join(f"0x{b:02x}" for b in chunk)
        lines.append(f"    {hex_vals},")

    lines.extend(
        [
            "};",
            "",
            f"const lv_image_dsc_t {symbol} = {{",
            "    .header = {",
            "        .magic = LV_IMAGE_HEADER_MAGIC,",
            "        .cf = LV_COLOR_FORMAT_RGB565,",
            "        .flags = 0,",
            f"        .w = {width},",
            f"        .h = {height},",
            f"        .stride = {stride},",
            "        .reserved_2 = 0,",
            "    },",
            f"    .data_size = sizeof({symbol}_map),",
            f"    .data = {symbol}_map,",
            "};",
            "",
        ]
    )
    c_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {h_path} and {c_path} ({width}x{height} RGB565, {len(rgb565)} bytes in Flash)")


def main() -> int:
    script_dir = Path(__file__).resolve().parent
    default_in = script_dir / "cyberbot_hologram.png"
    default_out = script_dir.parent / "main" / "cyberbot_hologram"

    parser = argparse.ArgumentParser(description="Convert PNG portrait to LVGL 9 RGB565 C array.")
    parser.add_argument("input", nargs="?", default=str(default_in), help="Input PNG/JPG path")
    parser.add_argument("output_prefix", nargs="?", default=str(default_out), help="Output prefix (.h/.c)")
    parser.add_argument("--size", type=int, default=300, help="Square output resolution (default: 300)")
    parser.add_argument("--symbol", default="cyberbot_hologram_img", help="C symbol name")
    args = parser.parse_args()

    in_path = Path(args.input)
    if not in_path.exists():
        print(f"Error: input image not found: {in_path}", file=sys.stderr)
        return 1

    w, h, rgb = load_rgb_image(in_path, args.size)
    rgb565 = convert_to_circular_rgb565(w, h, rgb)
    write_lvgl_c_asset(args.symbol, w, h, rgb565, Path(args.output_prefix))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
