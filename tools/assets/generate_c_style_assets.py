#!/usr/bin/env python3
"""生成 C 风格（暖白细线）系统界面的线性图标与 1 位网点插画。

输出到 main/assets/embedded/，文件名沿用 ic_app_home_*.png 前缀，由
generate_home_icon_pixels.py 在构建时打包成 zlib 压缩的 A1 蒙版嵌入固件。
所有输出为黑色 + 透明度二值（alpha 0/255），深色模式下由控件重新着色。
首页右上山丘插画按天气与昼夜出 9 个同尺寸变体（ic_app_home_deco_hills[_<变体>].png），
另拼一张预览 tools/assets/c_style/hills_scenes_preview.png（不进固件）。输出确定，可重复运行。

依赖：Pillow、numpy、rsvg-convert（Homebrew librsvg）。
用法：python3 tools/assets/generate_c_style_assets.py
"""

import math
import subprocess
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "main/assets/embedded"

# 线性图标：24×24 视口的 SVG 路径（Feather / Lucide 风格，圆头圆角）
ICONS = {
    # 首页应用（Muse 另行缩放原 logo）
    "book": '<path d="M2 4h6a4 4 0 0 1 4 4v13a3 3 0 0 0-3-3H2z"/><path d="M22 4h-6a4 4 0 0 0-4 4v13a3 3 0 0 1 3-3h7z"/>',
    "phone": '<path d="M22 16.92v3a2 2 0 0 1-2.18 2 19.79 19.79 0 0 1-8.63-3.07 19.5 19.5 0 0 1-6-6 '
             '19.79 19.79 0 0 1-3.07-8.67A2 2 0 0 1 4.11 2h3a2 2 0 0 1 2 1.72 12.84 12.84 0 0 0 .7 2.81 '
             '2 2 0 0 1-.45 2.11L8.09 9.91a16 16 0 0 0 6 6l1.27-1.27a2 2 0 0 1 2.11-.45 12.84 12.84 0 0 0 '
             '2.81.7A2 2 0 0 1 22 16.92z"/>',
    "esim": '<path d="M7 2h8l5 5v13a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2z"/>'
            '<rect x="8.5" y="10.5" width="8" height="8" rx="1.2"/><path d="M12.5 10.5v8M8.5 14.5h8"/>',
    "minutes": '<path d="M3 10v4M6.6 7v10M10.2 4v16M13.8 8v8M17.4 5.5v13M21 10v4"/>',
    "remote": '<rect x="6.5" y="2" width="11" height="20" rx="3.5"/><circle cx="12" cy="8" r="2.4"/>'
              '<path d="M9.8 14h.01M14.2 14h.01M10 18h4"/>',
    "setting": '<circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 0 1 0 '
               '2.83 2 2 0 0 1-2.83 0l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-2 '
               '2 2 2 0 0 1-2-2v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83 0 '
               '2 2 0 0 1 0-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1-2-2 2 2 0 '
               '0 1 2-2h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 0 1 0-2.83 2 2 0 0 1 '
               '2.83 0l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 2-2 2 2 0 0 1 2 '
               '2v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 0 2 2 0 0 1 0 '
               '2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 2 2 2 2 0 0 1-2 '
               '2h-.09a1.65 1.65 0 0 0-1.51 1z"/>',
    "cloud": '<path d="M7 3v17M3 7l4-4 4 4M17 21V4M13 17l4 4 4-4"/>',
    "wallpaper": '<rect x="3" y="3" width="18" height="18" rx="2.5"/><circle cx="8.5" cy="8.5" r="1.6"/>'
                 '<path d="M21 15l-5-5L5 21"/>',
    # 设置分组
    "set_net": '<path d="M5 12.55a11 11 0 0 1 14.08 0M1.42 9a16 16 0 0 1 21.16 0M8.53 16.11a6 6 0 0 1 6.95 0"/>'
               '<path d="M12 20h.01"/>',
    "set_esim": '<rect x="2.5" y="5" width="19" height="14" rx="2.5"/><rect x="5.5" y="8.5" width="6" height="7" rx="1"/>'
                '<path d="M8.5 8.5v7M14.5 10h4M14.5 14h4"/>',
    "set_display": '<circle cx="12" cy="12" r="4.5"/><path d="M12 1.5v2.5M12 20v2.5M4.6 4.6l1.8 1.8M17.6 17.6l1.8 1.8'
                   'M1.5 12H4M20 12h2.5M4.6 19.4l1.8-1.8M17.6 6.4l1.8-1.8"/>',
    "set_power": '<path d="M18.36 6.64a9 9 0 1 1-12.73 0"/><path d="M12 2v10"/>',
    "set_weather": '<path d="M12 2v2M4.93 4.93l1.41 1.41M20 12h2M19.07 4.93l-1.41 1.41M15.95 12.65a4 4 0 0 0-5.93-4.13"/>'
                   '<path d="M13 22H7a5 5 0 1 1 4.9-6H13a3 3 0 0 1 0 6z"/>',
    "set_keys": '<rect x="2" y="6" width="20" height="12" rx="6"/><path d="M8 12h.01M16 12h.01"/>',
    "set_storage": '<ellipse cx="12" cy="5" rx="8.5" ry="3"/><path d="M20.5 12c0 1.66-3.8 3-8.5 3s-8.5-1.34-8.5-3"/>'
                   '<path d="M3.5 5v14c0 1.66 3.8 3 8.5 3s8.5-1.34 8.5-3V5"/>',
    "set_about": '<circle cx="12" cy="12" r="10"/><path d="M12 16.5v-5.5M12 7.5h.01"/>',
    "set_general": '<path d="M4 21v-7M4 10V3M12 21v-9M12 8V3M20 21v-5M20 12V3M1.5 14h5M9.5 8h5M17.5 16h5"/>',
    # 公共小图标
    "ui_user": '<circle cx="12" cy="8" r="4.2"/><path d="M4 21.5v-1.5a5.5 5.5 0 0 1 5.5-5.5h5a5.5 5.5 0 0 1 5.5 5.5v1.5"/>',
    "ui_pen": '<path d="M13 21h8"/><path d="M16.5 3.5a2.12 2.12 0 0 1 3 3L7 19l-4 1 1-4z"/>',
    "ui_sparkle": '<path d="M10 3l1.9 5.1L17 10l-5.1 1.9L10 17l-1.9-5.1L3 10l5.1-1.9z"/>'
                  '<path d="M18.5 14.5l.8 2.2 2.2.8-2.2.8-.8 2.2-.8-2.2-2.2-.8 2.2-.8z"/>',
    "ui_sprout": '<path d="M12 22v-9"/><path d="M12 13c0-4-3-6.5-8-6.5 0 4.2 3 6.5 8 6.5z"/>'
                 '<path d="M12 11c0-3.4 2.6-5.5 7-5.5 0 3.6-2.6 5.5-7 5.5z"/>',
}

# 名称 → (边长 px, 线宽（视口单位）)
SIZES = {
    "book": (72, 1.45), "phone": (72, 1.45), "esim": (72, 1.45), "minutes": (72, 1.6), "remote": (72, 1.45),
    "setting": (72, 1.45), "cloud": (72, 1.6), "wallpaper": (72, 1.45),
    "set_net": (48, 1.9), "set_esim": (48, 1.8), "set_display": (48, 1.9), "set_power": (48, 1.9),
    "set_weather": (48, 1.8), "set_keys": (48, 1.9), "set_storage": (48, 1.8), "set_about": (48, 1.9),
    "set_general": (48, 1.9),
    "ui_user": (52, 1.8), "ui_pen": (36, 2.0), "ui_sparkle": (44, 1.9), "ui_sprout": (56, 1.6),
}


def save_mask(mask, name):
    """mask：bool/0-255 数组，True 为墨色。保存为黑色 + 二值透明度 PNG。"""
    alpha = np.where(np.asarray(mask) > 0, 255, 0).astype(np.uint8)
    h, w = alpha.shape
    rgba = np.zeros((h, w, 4), dtype=np.uint8)
    rgba[..., 3] = alpha
    path = OUT / f"ic_app_home_{name}.png"
    Image.fromarray(rgba, "RGBA").save(path, optimize=True)
    print("wrote", path.relative_to(ROOT), f"{w}x{h}")


def render_svg(body, size, stroke):
    svg = ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#000" '
           f'stroke-width="{stroke}" stroke-linecap="round" stroke-linejoin="round">{body}</svg>')
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "icon.svg"
        dst = Path(tmp) / "icon.png"
        src.write_text(svg, encoding="utf-8")
        # 先 4 倍渲染再缩小，阈值化后线条粗细更均匀
        subprocess.run(["rsvg-convert", "-w", str(size * 4), "-h", str(size * 4), str(src), "-o", str(dst)],
                       check=True)
        image = Image.open(dst).convert("RGBA").resize((size, size), Image.LANCZOS)
    return np.asarray(image)[..., 3] >= 110


def muse_logo(size):
    """沿用 Muse 原 logo 的 M 笔画，按 C 卡片尺寸重新缩放。"""
    src = Image.open(ROOT / "tools/assets/c_style/muse_logo_src.png").convert("RGBA")
    alpha = src.split()[3]
    box = alpha.point(lambda v: 255 if v >= 128 else 0).getbbox()
    alpha = alpha.crop(box)
    w, h = alpha.size
    scale = (size * 0.86) / max(w, h)
    alpha = alpha.resize((max(1, round(w * scale)), max(1, round(h * scale))), Image.LANCZOS)
    canvas = Image.new("L", (size, size), 0)
    canvas.paste(alpha, ((size - alpha.width) // 2, (size - alpha.height) // 2))
    return np.asarray(canvas) >= 128


# ---------------- 1 位网点插画 ----------------

def halftone(density, pitch=6, max_r=None, stagger=True):
    """按 density（0..1）生成规则网点：每个网格中心画一个圆点，半径随密度变化；
    密度很低时不再缩小点，而是按确定性哈希稀疏地保留单像素点，避免出现均匀灰块。"""
    h, w = density.shape
    max_r = max_r if max_r is not None else pitch * 0.5
    out = np.zeros((h, w), dtype=bool)
    yy, xx = np.mgrid[0:h, 0:w]
    for gy in range(pitch // 2, h, pitch):
        offset = (pitch // 2) if (stagger and (gy // pitch) % 2) else 0
        for gx in range(pitch // 2 + offset, w, pitch):
            d = float(density[gy, gx])
            if d <= 0.01:
                continue
            r = max_r * math.sqrt(min(1.0, d))
            if r < 1.0:
                # 稀疏单点：保留概率与密度成正比
                if ((gx * 73856093) ^ (gy * 19349663)) % 1000 < d / 0.2 * 1000:
                    out[gy, gx] = True
                continue
            y0, y1 = max(0, int(gy - r - 1)), min(h, int(gy + r + 2))
            x0, x1 = max(0, int(gx - r - 1)), min(w, int(gx + r + 2))
            sub = (yy[y0:y1, x0:x1] - gy) ** 2 + (xx[y0:y1, x0:x1] - gx) ** 2 <= r * r
            out[y0:y1, x0:x1] |= sub
    return out


def stroke_curve(mask, ys, width=2):
    """沿 x 方向的曲线 ys[x] 画实线轮廓。"""
    h, w = mask.shape
    for x in range(w):
        y = ys[x]
        if np.isnan(y):
            continue
        y0 = int(round(y)) - width // 2
        for k in range(width):
            if 0 <= y0 + k < h:
                mask[y0 + k, x] = True
        # 补竖向缺口，保证陡坡连续
        if x > 0 and not np.isnan(ys[x - 1]):
            a, b = sorted((int(round(ys[x - 1])), int(round(y))))
            mask[max(0, a):min(h, b + 1), x] = True


HILLS_W, HILLS_H = 270, 168


class Sky:
    """山丘上方的天空层：按从后到前的顺序叠放太阳、月亮、云。
    每层有「内部」（盖住后面层的网点与线条）、内部网点密度和轮廓线。"""

    def __init__(self, width, height):
        self.yy, self.xx = np.mgrid[0:height, 0:width].astype(float)
        self.density = np.zeros((height, width))
        self.lines = np.zeros((height, width), dtype=bool)

    def add(self, inside, density, outline):
        self.density = np.where(inside, density, self.density)
        self.lines &= ~inside
        self.lines |= outline


def sun_layer(sky, cx, cy, r, disc=0.55, halo=0.12, outline=True):
    """网点圆盘 + 稀疏光晕（现有首页插画的太阳）。"""
    dist = np.sqrt((sky.xx - cx) ** 2 + (sky.yy - cy) ** 2)
    density = np.where(dist <= r, disc, 0.0)
    glow = np.clip(1 - (dist - r) / (r * 1.3), 0, 1) ** 1.5 * halo
    density = np.maximum(density, np.where(dist > r, glow, 0))
    # 光晕不盖住已有的层，只在空白处补
    sky.density = np.maximum(sky.density, density)
    if outline:
        sky.lines |= np.abs(dist - r) <= 1.0


def moon_layer(sky, cx, cy, r):
    """月牙：大圆减去向右上偏移的小圆，内部网点、外加细线轮廓；带一圈很淡的光晕。"""
    d1 = np.sqrt((sky.xx - cx) ** 2 + (sky.yy - cy) ** 2)
    ox, oy, r2 = cx + r * 0.45, cy - r * 0.30, r * 0.86
    d2 = np.sqrt((sky.xx - ox) ** 2 + (sky.yy - oy) ** 2)
    sd = np.maximum(d1 - r, r2 - d2)  # 月牙的有向距离（近似）
    inside = sd <= 0
    glow = np.clip(1 - (d1 - r) / (r * 1.0), 0, 1) ** 1.5 * 0.07
    sky.density = np.maximum(sky.density, np.where(d1 > r, glow, 0))
    sky.add(inside, np.full(inside.shape, 0.55), np.abs(sd) <= 1.0)


def stars_layer(sky, points):
    """星星：四角星芒（十字 + 中心点）或单个小圆点。points：(x, y, 大小)；大小 0 为小圆点。"""
    for x, y, size in points:
        dx, dy = np.abs(sky.xx - x), np.abs(sky.yy - y)
        if size <= 0:
            star = dx ** 2 + dy ** 2 <= 1.6 ** 2
        else:
            # 细十字，越靠外越细，中心 3×3 加粗
            star = ((dx <= 0.6) & (dy <= size)) | ((dy <= 0.6) & (dx <= size)) | ((dx <= 1.1) & (dy <= 1.1))
        sky.add(star, np.zeros(star.shape), star)


def cloud_sdf(sky, cx, base, w):
    """云朵的有向距离（<0 在内部）：平底胶囊 + 三个鼓包圆。cx 为中心，base 为底边 y，w 为宽度。"""
    xx, yy = sky.xx, sky.yy
    cap_r = w * 0.15
    x0, x1, ycap = cx - w * 0.5 + cap_r, cx + w * 0.5 - cap_r, base - cap_r
    px = np.clip(xx, x0, x1)
    sd = np.sqrt((xx - px) ** 2 + (yy - ycap) ** 2) - cap_r
    for bx, by, br in ((-0.20, 0.25, 0.20), (0.06, 0.34, 0.26), (0.28, 0.22, 0.16)):
        ccx, ccy, rr = cx + bx * w, base - by * w, br * w
        sd = np.minimum(sd, np.sqrt((xx - ccx) ** 2 + (yy - ccy) ** 2) - rr)
    return sd


def cloud_layer(sky, cx, base, w, shade=0.16):
    """云：内部遮住后面的太阳/月亮/别的云；底部网点渐密（shade 为最深处密度），外加细线轮廓。"""
    sd = cloud_sdf(sky, cx, base, w)
    inside = sd <= 0
    top = base - w * 0.60
    t = np.clip((sky.yy - top) / (base - top), 0, 1)
    sky.add(inside, shade * t ** 1.3, np.abs(sd) <= 1.0)
    return sd


def segment_mask(shape, x0, y0, x1, y1, half_width):
    """线段（到线段距离 ≤ half_width 的像素）。"""
    h, w = shape
    yy, xx = np.mgrid[0:h, 0:w].astype(float)
    vx, vy = x1 - x0, y1 - y0
    t = np.clip(((xx - x0) * vx + (yy - y0) * vy) / (vx * vx + vy * vy), 0, 1)
    return (xx - (x0 + t * vx)) ** 2 + (yy - (y0 + t * vy)) ** 2 <= half_width ** 2


def rain_mask(shape, x_from, x_to, y_from, y_to, seed=0):
    """斜雨丝：右上到左下的短线段，交错两行排开，长度略有变化（确定性）。"""
    out = np.zeros(shape, dtype=bool)
    step_x, row_h, slant = 15, 17, 0.42
    row = 0
    y = y_from
    while y < y_to:
        offset = (row % 2) * step_x // 2
        for i, x in enumerate(range(int(x_from) + offset, int(x_to), step_x)):
            length = 9 + ((i * 7 + row * 5 + seed) % 4) * 1.5
            out |= segment_mask(shape, x, y, x - length * slant, y + length, 0.85)
        y += row_h
        row += 1
    return out


def snow_mask(shape, points):
    """雪花：小六角星（三条短线交叉）或圆点。points：(x, y, 大小)；大小 0 为圆点。"""
    out = np.zeros(shape, dtype=bool)
    yy, xx = np.mgrid[0:shape[0], 0:shape[1]].astype(float)
    for x, y, size in points:
        if size <= 0:
            out |= (xx - x) ** 2 + (yy - y) ** 2 <= 1.8 ** 2
            continue
        for angle in (90, 30, 150):
            dx, dy = size * math.cos(math.radians(angle)), size * math.sin(math.radians(angle))
            out |= segment_mask(shape, x - dx, y - dy, x + dx, y + dy, 0.75)
    return out


def bolt_mask(shape, x, y, scale):
    """闪电：Z 字形实心多边形，(x, y) 为顶端。"""
    from PIL import ImageDraw
    pts = [(0.30, 0.00), (0.70, 0.00), (0.48, 0.40), (0.78, 0.40), (0.18, 1.00), (0.34, 0.55), (0.06, 0.55)]
    image = Image.new("L", (shape[1], shape[0]), 0)
    ImageDraw.Draw(image).polygon([(x + px * scale, y + py * scale) for px, py in pts], fill=255)
    return np.asarray(image) > 0


def fog_bands(mask, width, height):
    """横向雾带：在山腰处抹掉三条带（连同山脊线），带内换成两三行长短交错的细虚线，左右两端渐短渐稀。"""
    yy, xx = np.mgrid[0:height, 0:width].astype(float)
    # (中心 y, 起点 x 比例, 终点 x 比例, 行偏移)
    bands = ((height * 0.47, 0.30, 1.00, (-4, 0, 4)), (height * 0.66, 0.16, 0.96, (-4, 0, 4)),
             (height * 0.85, 0.24, 1.00, (-3, 2)))
    out = mask.copy()
    for k, (yc, x_start, x_end, rows) in enumerate(bands):
        centre = yc + 2.5 * np.sin(xx / width * math.pi * 2.0 + k * 1.7)
        x0, x1 = width * x_start, width * x_end
        span = (xx >= x0 - 6) & (xx <= x1 + 6)
        out &= ~((np.abs(yy - centre) <= max(abs(r) for r in rows) + 3) & span)
        for j, dy in enumerate(rows):
            line = np.zeros(width, dtype=bool)
            x = x0 + ((k * 5 + j * 9) % 14)
            n = 0
            while x < x1:
                # 越靠两端虚线越短、间隔越大
                edge = min(x - x0, x1 - x) / max(1.0, (x1 - x0) / 2)
                dash = 6 + ((n * 7 + j * 3 + k) % 4) * 5 * min(1.0, edge * 2.2)
                gap = 5 + ((n * 5 + k) % 3) * 2 + (1 - min(1.0, edge * 2.2)) * 6
                line[int(x):int(min(x1, x + dash))] = True
                x += dash + gap
                n += 1
            out |= (np.abs(yy - (centre + dy)) <= 0.5) & line[None, :]
    return out


def hills(kind="sun", width=HILLS_W, height=HILLS_H):
    """时钟右侧插画：天空（按天气画太阳、月亮、云）+ 两重山丘（细线山脊 + 山脊下方淡出的网点）+ 雨雪雾等前景。
    kind="sun" 与改版前的插画逐像素一致。"""
    xs = np.arange(width, dtype=float)
    far = height * 0.60 - 36 * np.exp(-((xs - width * 0.60) / (width * 0.20)) ** 2) \
        - 16 * np.exp(-((xs - width * 0.90) / (width * 0.10)) ** 2)
    near = height * 0.80 - 30 * np.exp(-((xs - width * 0.30) / (width * 0.20)) ** 2) \
        - 24 * np.exp(-((xs - width * 0.82) / (width * 0.16)) ** 2)
    yy, xx = np.mgrid[0:height, 0:width].astype(float)
    W, H = width, height
    sky = Sky(width, height)
    sun = (W * 0.62, H * 0.36, H * 0.18)
    moon = (W * 0.64, H * 0.23, H * 0.15)
    stars = [(W * 0.40, H * 0.12, 4), (W * 0.90, H * 0.10, 5), (W * 0.84, H * 0.30, 0), (W * 0.47, H * 0.30, 0),
             (W * 0.96, H * 0.36, 0), (W * 0.33, H * 0.32, 3), (W * 0.76, H * 0.04, 0)]
    front = np.zeros((height, width), dtype=bool)  # 压在山丘之上的前景（雨丝、雪花、闪电）
    # 前景不压山脊线：远山脊线上下 3px 与近山脊线以下都留白，山丘轮廓保持连续
    far_ridge = np.where(far[None, :] < near[None, :] - 1, np.abs(yy - far[None, :]) <= 3, False)
    allowed = (yy < near[None, :] - 3) & ~far_ridge
    bolt = np.zeros((height, width), dtype=bool)  # 闪电整块压在远山前面（连同远山脊线），只避开近山

    if kind == "sun":
        sun_layer(sky, *sun)
    elif kind == "partly":
        sun_layer(sky, *sun)
        cloud_layer(sky, W * 0.47, H * 0.43, W * 0.30)
    elif kind == "overcast":
        cloud_layer(sky, W * 0.80, H * 0.30, W * 0.26, shade=0.30)
        cloud_layer(sky, W * 0.43, H * 0.27, W * 0.22, shade=0.24)
        cloud_layer(sky, W * 0.62, H * 0.43, W * 0.32, shade=0.14)
    elif kind in ("rain", "thunder", "snow"):
        dark = kind != "snow"
        back = (W * 0.85, H * 0.26, W * 0.22)
        main_cloud = (W * 0.58, H * 0.38, W * 0.36)
        cloud_layer(sky, *back, shade=0.30 if dark else 0.20)
        cloud_layer(sky, *main_cloud, shade=0.40 if dark else 0.16)
        if kind == "rain":
            front |= rain_mask(yy.shape, W * 0.44, W * 0.74, main_cloud[1] + 6, H, seed=1)
            front |= rain_mask(yy.shape, W * 0.80, W * 0.97, back[1] + 6, H, seed=3)
        elif kind == "snow":
            top = main_cloud[1]
            flakes = [(W * 0.45, top + 11, 5.5), (W * 0.54, top + 24, 0), (W * 0.63, top + 9, 0),
                      (W * 0.70, top + 20, 5.5), (W * 0.44, top + 36, 0), (W * 0.60, top + 40, 5),
                      (W * 0.80, back[1] + 10, 0), (W * 0.88, back[1] + 22, 5.5), (W * 0.96, back[1] + 12, 0),
                      (W * 0.82, back[1] + 38, 5), (W * 0.94, back[1] + 44, 0), (W * 0.75, top + 36, 0)]
            front |= snow_mask(yy.shape, flakes)
        else:
            bolt = bolt_mask(yy.shape, W * 0.50, main_cloud[1] - 8, 50) & (yy < near[None, :] - 3)
            front |= rain_mask(yy.shape, W * 0.66, W * 0.74, main_cloud[1] + 6, H, seed=2)
            front |= rain_mask(yy.shape, W * 0.80, W * 0.97, back[1] + 6, H, seed=4)
    elif kind == "fog":
        sun_layer(sky, *sun, disc=0.16, halo=0.06, outline=False)
    elif kind == "night":
        moon_layer(sky, *moon)
        stars_layer(sky, stars)
    elif kind == "night_cloudy":
        moon_layer(sky, *moon)
        stars_layer(sky, [stars[i] for i in (0, 1, 3, 5)])
        cloud_layer(sky, W * 0.76, H * 0.40, W * 0.30)
    else:
        raise ValueError(kind)

    density = sky.density
    # 远山：山脊下 28px 内由密到疏
    d_far = yy - far[None, :]
    density = np.where(d_far >= 0, np.clip(0.30 * (1 - d_far / 28), 0, 0.30), density)
    # 近山：山脊下由密到疏，覆盖远山
    d_near = yy - near[None, :]
    density = np.where(d_near >= 0, np.clip(0.40 * (1 - d_near / 34), 0.0, 0.40), density)
    if kind == "fog":
        density = density * 0.6  # 雾里山色变淡
    # 左侧淡出
    density *= np.clip(xx / (width * 0.22), 0, 1)

    mask = halftone(density, pitch=5, max_r=2.2)
    mask |= sky.lines & (yy < far[None, :])
    far_line = far.copy()
    far_line[(far >= near - 1) | (xs < width * 0.18)] = np.nan
    near_line = near.copy()
    near_line[xs < width * 0.06] = np.nan
    stroke_curve(mask, far_line, 2)
    stroke_curve(mask, near_line, 2)
    # 前景先在周围留 1px 白边再画，压在网点上也看得清
    for layer, region in ((front & allowed, allowed), (bolt, np.ones_like(bolt))):
        if not layer.any():
            continue
        halo = np.zeros_like(layer)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                halo |= np.roll(np.roll(layer, dy, 0), dx, 1)
        mask &= ~(halo & region)
        mask |= layer
    if kind == "fog":
        mask = fog_bands(mask, width, height)
    return mask


# 首页插画变体：名称 → 文件名后缀（与 main/ui/common/widgets/weather_scene.cc 的 kNames 顺序一致）
HILLS_SCENES = ("sun", "partly", "overcast", "rain", "thunder", "snow", "fog", "night", "night_cloudy")


def horizon(width=680, height=88):
    """首页底部：网点地平线（缓坡起伏，自上而下渐密），只有网点、不画硬线。"""
    xs = np.arange(width, dtype=float)
    top = height * 0.40 + 9 * np.sin(xs / width * math.pi * 2.2 + 0.6) + 5 * np.sin(xs / width * math.pi * 5.3)
    yy, _ = np.mgrid[0:height, 0:width].astype(float)
    t = np.clip((yy - top[None, :]) / (height - top.min()), 0, 1)
    density = np.where(yy >= top[None, :], 0.10 + 0.32 * t, 0.0)
    above = np.clip(1 - (top[None, :] - yy) / 14, 0, 1) * 0.05
    density = np.maximum(density, np.where(yy < top[None, :], above, 0))
    return halftone(density, pitch=6, max_r=2.4)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for name, body in ICONS.items():
        size, stroke = SIZES[name]
        save_mask(render_svg(body, size, stroke), name)
    save_mask(muse_logo(72), "muse")
    scenes = {}
    for kind in HILLS_SCENES:
        scenes[kind] = hills(kind)
        # 晴天沿用原文件名，其余加后缀
        save_mask(scenes[kind], "deco_hills" if kind == "sun" else f"deco_hills_{kind}")
    save_scene_preview(scenes)
    save_mask(horizon(), "deco_horizon")


def save_scene_preview(scenes, cols=3, gap=12):
    """把各天气变体拼成一张 3 列预览图（白底黑点），只给人看，不进固件。"""
    first = next(iter(scenes.values()))
    h, w = first.shape
    rows = (len(scenes) + cols - 1) // cols
    sheet = np.full((rows * (h + gap) + gap, cols * (w + gap) + gap), 255, dtype=np.uint8)
    for i, mask in enumerate(scenes.values()):
        r, c = divmod(i, cols)
        y, x = gap + r * (h + gap), gap + c * (w + gap)
        sheet[y:y + h, x:x + w] = np.where(mask, 0, 255)
        sheet[y - 1, x - 1:x + w + 1] = sheet[y + h, x - 1:x + w + 1] = 200
        sheet[y - 1:y + h + 1, x - 1] = sheet[y - 1:y + h + 1, x + w] = 200
    path = ROOT / "tools/assets/c_style/hills_scenes_preview.png"
    Image.fromarray(sheet, "L").save(path, optimize=True)
    print("wrote", path.relative_to(ROOT), "(" + ", ".join(scenes) + ")")


if __name__ == "__main__":
    main()
