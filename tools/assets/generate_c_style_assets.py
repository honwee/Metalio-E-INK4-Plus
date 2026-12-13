#!/usr/bin/env python3
"""生成 C 风格（暖白细线）系统界面的线性图标与 1 位网点插画。

输出到 main/assets/embedded/，文件名沿用 ic_app_home_*.png 前缀，由
generate_home_icon_pixels.py 在构建时打包成 zlib 压缩的 A1 蒙版嵌入固件。
所有输出为黑色 + 透明度二值（alpha 0/255），深色模式下由控件重新着色。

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


def hills(width=270, height=168):
    """时钟右侧：半落的太阳（网点圆盘 + 稀疏光晕）+ 两重山丘（细线山脊 + 山脊下方淡出的网点）。"""
    xs = np.arange(width, dtype=float)
    far = height * 0.60 - 36 * np.exp(-((xs - width * 0.60) / (width * 0.20)) ** 2) \
        - 16 * np.exp(-((xs - width * 0.90) / (width * 0.10)) ** 2)
    near = height * 0.80 - 30 * np.exp(-((xs - width * 0.30) / (width * 0.20)) ** 2) \
        - 24 * np.exp(-((xs - width * 0.82) / (width * 0.16)) ** 2)
    yy, xx = np.mgrid[0:height, 0:width].astype(float)

    cx, cy, r = width * 0.62, height * 0.36, height * 0.18
    dist = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    density = np.where(dist <= r, 0.55, 0.0)
    halo = np.clip(1 - (dist - r) / (r * 1.3), 0, 1) ** 1.5 * 0.12
    density = np.maximum(density, np.where(dist > r, halo, 0))
    # 远山：山脊下 28px 内由密到疏
    d_far = yy - far[None, :]
    density = np.where(d_far >= 0, np.clip(0.30 * (1 - d_far / 28), 0, 0.30), density)
    # 近山：山脊下由密到疏，覆盖远山
    d_near = yy - near[None, :]
    density = np.where(d_near >= 0, np.clip(0.40 * (1 - d_near / 34), 0.0, 0.40), density)
    # 左侧淡出
    density *= np.clip(xx / (width * 0.22), 0, 1)

    mask = halftone(density, pitch=5, max_r=2.2)
    mask |= (np.abs(dist - r) <= 1.0) & (yy < far[None, :])
    far_line = far.copy()
    far_line[(far >= near - 1) | (xs < width * 0.18)] = np.nan
    near_line = near.copy()
    near_line[xs < width * 0.06] = np.nan
    stroke_curve(mask, far_line, 2)
    stroke_curve(mask, near_line, 2)
    return mask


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
    save_mask(hills(), "deco_hills")
    save_mask(horizon(), "deco_horizon")


if __name__ == "__main__":
    main()
