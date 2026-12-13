#!/usr/bin/env python3
"""生成首页大时钟用的粗体数字字体（0-9 与冒号），输出 LVGL fmt_txt C 源并做 RLE 压缩。

字体来源：MiSans-Bold.ttf（与原 font_misans_regular_160_2 同族，只换字重与字号）。
用法：python3 tools/assets/generate_clock_font.py --size 124
"""

import argparse
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compress_lvgl_font import compress_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
CHARS = "0123456789:"


def pack_bits(values, bpp):
    bits = []
    for v in values:
        bits.extend((v >> s) & 1 for s in range(bpp - 1, -1, -1))
    bits.extend([0] * ((-len(bits)) % 8))
    return bytes(sum(bits[i + j] << (7 - j) for j in range(8)) for i in range(0, len(bits), 8))


def generate(ttf, size, symbol, bpp=2):
    font = ImageFont.truetype(str(ttf), size)
    # 行高按数字实际墨迹收紧（上下各留 2px），时钟标签不带字体自带的大段行距
    tops = [font.getbbox(ch, anchor="ls")[1] for ch in CHARS]
    bottoms = [font.getbbox(ch, anchor="ls")[3] for ch in CHARS]
    ascent, descent = -min(tops) + 2, max(0, max(bottoms)) + 2
    bitmap = bytearray()
    glyphs = ['    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0} /* id = 0 reserved */,']
    for ch in CHARS:
        left, top, right, bottom = font.getbbox(ch, anchor="ls")
        w, h = right - left, bottom - top
        image = Image.new("L", (w, h), 0)
        ImageDraw.Draw(image).text((-left, -top), ch, font=font, fill=255, anchor="ls")
        values = [v >> (8 - bpp) for v in image.tobytes()]
        index = len(bitmap)
        bitmap.extend(pack_bits(values, bpp))
        adv = round(font.getlength(ch) * 16)
        glyphs.append(f'    {{.bitmap_index = {index}, .adv_w = {adv}, .box_w = {w}, .box_h = {h}, '
                      f'.ofs_x = {left}, .ofs_y = {-bottom}}},')
    data = "\n".join("    " + ", ".join(f"0x{b:02x}" for b in bitmap[i:i + 20]) + ","
                     for i in range(0, len(bitmap), 20))
    source = f"""/* 由 tools/assets/generate_clock_font.py 生成：MiSans-Bold {size}px，{bpp} 位，仅 0-9 与冒号 */
#include "lvgl.h"

static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {{
{data}
}};

static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {{
{chr(10).join(glyphs)}
}};

static const lv_font_fmt_txt_cmap_t cmaps[] = {{
    {{
        .range_start = 48, .range_length = 11, .glyph_id_start = 1,
        .unicode_list = NULL, .glyph_id_ofs_list = NULL, .list_length = 0, .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY
    }},
}};

static const lv_font_fmt_txt_dsc_t font_dsc = {{
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 0,
    .cmap_num = 1,
    .bpp = {bpp},
    .kern_classes = 0,
    .bitmap_format = 0,
}};

const lv_font_t {symbol} = {{
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = {ascent + descent},
    .base_line = {descent},
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -1,
    .underline_thickness = 1,
    .dsc = &font_dsc,
    .fallback = NULL,
    .user_data = NULL,
}};
"""
    return compress_source(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ttf", type=Path, default=ROOT / "tools/ttf-fonts/MiSans/MiSans-Bold.ttf")
    parser.add_argument("--size", type=int, default=124)
    parser.add_argument("--symbol", default="font_misans_bold_clock")
    parser.add_argument("--output", type=Path,
                        default=ROOT / "main/ui/common/drawing/font/font_misans_bold_clock.c")
    args = parser.parse_args()
    args.output.write_text(generate(args.ttf, args.size, args.symbol), encoding="utf-8", newline="\n")
    print("wrote", args.output)


if __name__ == "__main__":
    main()
