#!/usr/bin/env python3
"""SNOWROLL 素材生成器：把视觉稿的 3D 渲染图切成 360 圆屏用的 RGB565 精灵。

输入：tools/src/snowroll_{main,oncoming,bg_clean}.png （2048×2048）
输出：
  main/apps/snowroll_assets.c / .h   —— 背景 + 精灵 + 标牌（大端 RGB565 + 8bit alpha）
  tools/out/asset_preview.png        —— 拼在棋盘格上的预览，肉眼检查抠图质量
"""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter
from collections import deque

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tools", "src")
OUT = os.path.join(ROOT, "tools", "out")
os.makedirs(OUT, exist_ok=True)

main_img = Image.open(os.path.join(SRC, "snowroll_main.png")).convert("RGB")
onc_img = Image.open(os.path.join(SRC, "snowroll_oncoming.png")).convert("RGB")
bg_img = Image.open(os.path.join(SRC, "snowroll_bg_empty.png")).convert("RGB")


# ---------------- 遮罩工具 ----------------
def ellipse_alpha(w, h, cx, cy, rx, ry, feather=2.0):
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    d = np.sqrt(((xx - cx) / rx) ** 2 + ((yy - cy) / ry) ** 2)
    a = np.clip((1.0 - d) * min(rx, ry) / feather, 0, 1)
    return (a * 255).astype(np.uint8)


def snow_bg_alpha(crop_img, lum_thr=215, sat_thr=42):
    """从裁剪四边向内 flood fill「雪白背景」，剩下的就是物体。"""
    arr = np.asarray(crop_img).astype(np.int32)
    h, w, _ = arr.shape
    lum = arr.mean(axis=2)
    sat = arr.max(axis=2) - arr.min(axis=2)
    snow = (lum > lum_thr) & (sat < sat_thr)
    # 缩小一半做 BFS，快 4 倍
    ds = 2
    sw, sh = w // ds, h // ds
    snow_s = snow[::ds, ::ds][:sh, :sw]
    seen = np.zeros((sh, sw), bool)
    q = deque()
    for x in range(sw):
        for y in (0, sh - 1):
            if snow_s[y, x] and not seen[y, x]:
                seen[y, x] = True; q.append((y, x))
    for y in range(sh):
        for x in (0, sw - 1):
            if snow_s[y, x] and not seen[y, x]:
                seen[y, x] = True; q.append((y, x))
    while q:
        cy, cx = q.popleft()
        for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            ny, nx = cy + dy, cx + dx
            if 0 <= ny < sh and 0 <= nx < sw and snow_s[ny, nx] and not seen[ny, nx]:
                seen[ny, nx] = True; q.append((ny, nx))
    bg_small = seen
    # 上采样回原尺寸（最近邻），再轻微羽化
    bg = np.repeat(np.repeat(bg_small, ds, axis=0), ds, axis=1)
    bg = np.pad(bg, ((0, h - bg.shape[0]), (0, w - bg.shape[1])), mode="edge")
    alpha = (~bg).astype(np.uint8) * 255
    a_img = Image.fromarray(alpha).filter(ImageFilter.GaussianBlur(1.2))
    return np.asarray(a_img)


def bbox_of_alpha(alpha, thr=40):
    ys, xs = np.where(alpha > thr)
    return xs.min(), ys.min(), xs.max() + 1, ys.max() + 1


def make_sprite(src_img, crop, alpha, out_size, name):
    """crop 为 2048 坐标的 (x0,y0,x1,y1)；alpha 与裁剪同尺寸。"""
    x0, y0, x1, y1 = crop
    c = src_img.crop((x0, y0, x1, y1)).convert("RGBA")
    c.putalpha(Image.fromarray(alpha))
    # 按 alpha 收缩包围盒
    bx0, by0, bx1, by1 = bbox_of_alpha(alpha)
    c = c.crop((bx0, by0, bx1, by1))
    # 保持宽高比缩放到 out_size（外接框）
    ow, oh = out_size
    w, h = c.size
    sc = min(ow / w, oh / h)
    nw, nh = max(1, int(round(w * sc))), max(1, int(round(h * sc)))
    c = c.resize((nw, nh), Image.LANCZOS)
    return name, c


sprites = []

# 1) 背景 360×360（圆屏：r>180 涂黑，直接推屏时不依赖 LVGL 裁剪）
bg = bg_img.resize((360, 360), Image.LANCZOS).convert("RGB")
_bg_arr = np.asarray(bg).copy().astype(np.float32)

# 1a) 抹掉路面上的静态红虚线（运行时按深度滚动绘制动态虚线，制造前进感）
_yy, _xx = np.mgrid[0:360, 0:360].astype(np.float32)
_s = (_yy - 150.0) / 112.0
_band = np.zeros((360, 360), bool)
for _sign in (-1.0, 0.0, 1.0):
    _xc = 180.0 + _sign * 44.0 * _s
    _band |= (_yy > 150) & (_yy < 359) & (np.abs(_xx - _xc) < 18.0)
_R, _G, _B = _bg_arr[..., 0], _bg_arr[..., 1], _bg_arr[..., 2]
_redmask = _band & (_R - _G > 20) & (_R - _B > 12) & (_R > 85)
# 膨胀 2px，吃掉抗锯齿的粉边
for _it in range(2):
    _m = _redmask.copy()
    for _dy in (-1, 0, 1):
        for _dx in (-1, 0, 1):
            _m |= np.roll(np.roll(_redmask, _dy, 0), _dx, 1)
    _redmask = _m & _band
if _redmask.any():
    _orig = _bg_arr.copy()
    _keep = ~_redmask
    _fill = _bg_arr.copy()
    _fill[_redmask] = 0.0
    _w = _keep.astype(np.float32)
    for _it in range(80):
        # 3x3 邻域扩散填充
        _sum = np.zeros_like(_fill)
        _cnt = np.zeros((360, 360), np.float32)
        for _dy in (-1, 0, 1):
            for _dx in (-1, 0, 1):
                _sum += np.roll(np.roll(_fill, _dy, 0), _dx, 1)
                _cnt += np.roll(np.roll(_w, _dy, 0), _dx, 1)
        _upd = (_cnt > 0) & _redmask
        _fill[_upd] = _sum[_upd] / _cnt[_upd][:, None]
        _w = np.where(_upd, 1.0, _w)
    # 填充区再做 2 次轻微平滑，避免纹理生硬
    for _it in range(2):
        _blur = np.zeros_like(_fill)
        for _dy in (-1, 0, 1):
            for _dx in (-1, 0, 1):
                _blur += np.roll(np.roll(_fill, _dy, 0), _dx, 1)
        _blur /= 9.0
        _fill[_redmask] = _blur[_redmask]
    _bg_arr = _fill
    print("erased dashes px:", int(_redmask.sum()))
_bg_arr = np.clip(_bg_arr, 0, 255).astype(np.uint8)
_yy, _xx = np.mgrid[0:360, 0:360].astype(np.float32)
_d = np.sqrt((_xx - 179.5) ** 2 + (_yy - 179.5) ** 2)
_mask = _d <= 180.0
_bg_arr[~_mask] = 0
bg = Image.fromarray(_bg_arr)
sprites.append(("bg", bg))

# 2) 雪球（圆）
cx, cy, r = 1025, 1554, 226
crop = (cx - r - 4, cy - r - 4, cx + r + 4, cy + r + 4)
alpha = ellipse_alpha(crop[2] - crop[0], crop[3] - crop[1], cx - crop[0], cy - crop[1], r, r, 2.5)
ball_name, ball_im = make_sprite(main_img, crop, alpha, (100, 100), "ball")
sprites.append((ball_name, ball_im))

# 2b) 雪球滚动帧：球面绕水平轴（屏幕 x 轴）旋转 12 帧，运行时按行进距离切帧
def roll_frames(im_rgba, n=12):
    arr = np.asarray(im_rgba.convert("RGBA")).astype(np.float32)
    w, h = im_rgba.size
    cx, cy = (w - 1) / 2.0, (h - 1) / 2.0
    r = w / 2.0
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    nx = (xx - cx) / r
    ny = (yy - cy) / r
    rr2 = nx * nx + ny * ny
    nz = np.sqrt(np.clip(1.0 - rr2, 0.0, 1.0))
    frames = [im_rgba.convert("RGBA")]
    for k in range(1, n):
        th = 2.0 * np.pi * k / n
        ct, st = np.cos(th), np.sin(th)
        # 绕 x 轴旋转（纹理向下滚动）
        y2 = ny * ct - nz * st
        # 采样点必须落在原球面圆盘内（背面映射到圆盘内同高度）
        rr = nx * nx + y2 * y2
        over = rr > 0.96
        scale = np.where(over, np.sqrt(0.96 / np.maximum(rr, 1e-6)), 1.0)
        sx = cx + nx * scale * r
        sy = cy + y2 * scale * r
        x0 = np.floor(sx).astype(int); y0 = np.floor(sy).astype(int)
        fx = (sx - x0)[..., None]; fy = (sy - y0)[..., None]
        x0c = np.clip(x0, 0, w - 2); y0c = np.clip(y0, 0, h - 2)
        c00 = arr[y0c, x0c]; c10 = arr[y0c, x0c + 1]
        c01 = arr[y0c + 1, x0c]; c11 = arr[y0c + 1, x0c + 1]
        out = (c00 * (1 - fx) + c10 * fx) * (1 - fy) + (c01 * (1 - fx) + c11 * fx) * fy
        # 圆形 alpha 遮罩（与原球边缘一致的羽化）
        a = np.clip((1.0 - np.sqrt(rr2)) * r / 2.5, 0.0, 1.0)
        out[..., 3] = a * 255.0
        frames.append(Image.fromarray(np.clip(out, 0, 255).astype(np.uint8), "RGBA"))
    return frames

ball_frames = roll_frames(ball_im, 12)
for i in range(1, 12):
    sprites.append(("ball_f%d" % i, ball_frames[i]))

def ellipse_no_blue(src_img, crop, cx, cy, rx, ry, feather=4.0):
    """椭圆遮罩 + 扣掉穿过背后的蓝色车道线像素（B 明显高于 R）。"""
    c = src_img.crop(crop)
    a = ellipse_alpha(crop[2] - crop[0], crop[3] - crop[1], cx - crop[0], cy - crop[1], rx, ry, feather)
    arr = np.asarray(c).astype(np.int32)
    blue = (arr[..., 2] - arr[..., 0] > 38) & (arr[..., 2] > 120)
    a = a.copy()
    a[blue] = 0
    return np.asarray(Image.fromarray(a).filter(ImageFilter.GaussianBlur(1.0)))

# 3) 岩石障碍
crop = (630, 970, 850, 1200)
alpha = ellipse_no_blue(main_img, crop, 735, 1088, 92, 100, 4.0)
sprites.append(make_sprite(main_img, crop, alpha, (64, 64), "rock"))

# 4) 姜饼人
crop = (1226, 1000, 1478, 1300)
alpha = ellipse_no_blue(main_img, crop, 1350, 1152, 108, 134, 4.0)
sprites.append(make_sprite(main_img, crop, alpha, (72, 88), "ginger"))

# 5) 雪堆（椭圆）
crop = (400, 1370, 670, 1610)
alpha = ellipse_alpha(crop[2] - crop[0], crop[3] - crop[1], 534 - crop[0], 1491 - crop[1], 130, 108, 3.0)
sprites.append(make_sprite(main_img, crop, alpha, (60, 52), "pile"))

# 6) 三色迎面球（椭圆）
for name, (ecx, ecy, erx, ery), out in [
    ("ball_blue", (998, 980, 47, 48), (48, 48)),
    ("ball_green", (1366, 1208, 114, 95), (56, 56)),
    ("ball_red", (543, 1453, 154, 151), (72, 72)),
]:
    crop = (ecx - erx - 4, ecy - ery - 4, ecx + erx + 4, ecy + ery + 4)
    alpha = ellipse_alpha(crop[2] - crop[0], crop[3] - crop[1],
                          ecx - crop[0], ecy - crop[1], erx, ery, 2.5)
    sprites.append(make_sprite(onc_img, crop, alpha, out, name))

# ---------------- 路侧滚动道具（AI 生成在纯洋红底上，抠图） ----------------
def key_magenta_sheet(path, quads):
    sheet = Image.open(path).convert("RGB")
    pa = np.asarray(sheet).astype(np.int32)
    R, G, B = pa[..., 0], pa[..., 1], pa[..., 2]
    t = np.minimum(R - G, B - G)          # 洋红程度：R、B 都比 G 高很多
    alpha = np.clip((70.0 - t) / 45.0, 0.0, 1.0)
    R2 = np.where(t > 8, G + (R - G) * 0.25, R)
    B2 = np.where(t > 8, G + (B - G) * 0.25, B)
    img = Image.fromarray(np.dstack([R2, G, B2, alpha * 255.0]).astype(np.uint8), "RGBA")
    pw, ph = img.size
    out = []
    for name, (qx, qy, ox, oy) in quads.items():
        x0 = 0 if qx == 0 else pw // 2
        x1 = pw // 2 if qx == 0 else pw
        y0 = 0 if qy == 0 else ph // 2
        y1 = ph // 2 if qy == 0 else ph
        c = img.crop((x0, y0, x1, y1))
        aa = np.asarray(c)[..., 3]
        ys, xs = np.where(aa > 40)
        c = c.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))
        w, h = c.size
        sc = min(ox / w, oy / h)
        nw, nh = max(1, int(round(w * sc))), max(1, int(round(h * sc)))
        out.append((name, c.resize((nw, nh), Image.LANCZOS)))
    return out

sprites += key_magenta_sheet(os.path.join(SRC, "snowroll_props_sheet.png"), {
    "prop_tree":    (0, 0, 60, 78),
    "prop_lamp":    (1, 0, 30, 84),
    "prop_snowman": (0, 1, 46, 56),
    "prop_gift":    (1, 1, 42, 38),
})
sprites += key_magenta_sheet(os.path.join(SRC, "snowroll_props_sheet2.png"), {
    "prop_house": (0, 0, 80, 70),
    "prop_pine":  (1, 0, 58, 82),
    "prop_candy": (0, 1, 42, 74),
    "prop_mound": (1, 1, 66, 46),
})

# ---------------- 跳跃玩法素材：地面雪堤路障（AI 生成，洋红底抠图） ----------------
def key_magenta_image(path, out_size):
    sheet = Image.open(path).convert("RGB")
    pa = np.asarray(sheet).astype(np.int32)
    R, G, B = pa[..., 0], pa[..., 1], pa[..., 2]
    t = np.minimum(R - G, B - G)
    alpha = np.clip((70.0 - t) / 45.0, 0.0, 1.0)
    R2 = np.where(t > 8, G + (R - G) * 0.25, R)
    B2 = np.where(t > 8, G + (B - G) * 0.25, B)
    img = Image.fromarray(np.dstack([R2, G, B2, alpha * 255.0]).astype(np.uint8), "RGBA")
    aa = np.asarray(img)[..., 3]
    ys, xs = np.where(aa > 40)
    img = img.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))
    w, h = img.size
    sc = min(out_size[0] / w, out_size[1] / h)
    return img.resize((max(1, int(round(w * sc))), max(1, int(round(h * sc)))), Image.LANCZOS)

sprites.append(("barrier", key_magenta_image(os.path.join(SRC, "snowroll_barrier.png"), (200, 58))))

# ---------------- 标牌（PIL 矢量绘制） ----------------
FONT_BOLD = "/System/Library/Fonts/Supplemental/Arial Bold.ttf"


def draw_pill(w, h, color, text, fs, pad=0):
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((0, 0, w - 1, h - 1), radius=h // 2, fill=color, outline=(255, 255, 255, 255), width=2)
    f = ImageFont.truetype(FONT_BOLD, fs)
    bb = d.textbbox((0, 0), text, font=f)
    tw, th = bb[2] - bb[0], bb[3] - bb[1]
    d.text(((w - tw) / 2 - bb[0], (h - th) / 2 - bb[1]), text, font=f, fill=(255, 255, 255, 255))
    return im


sprites.append(("tag_minus", draw_pill(46, 24, (229, 72, 77, 255), "-25", 15)))
sprites.append(("tag_plus", draw_pill(46, 24, (35, 165, 90, 255), "+24", 15)))
sprites.append(("tag_plus20", draw_pill(46, 24, (35, 165, 90, 255), "+20", 15)))
sprites.append(("tag_minus30", draw_pill(46, 24, (229, 72, 77, 255), "-30", 15)))


def draw_plate(size, color, kind):
    s = size * 4  # 4x 超采样
    im = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    r = s // 5
    d.rounded_rectangle((2, 2, s - 3, s - 3), radius=r, fill=color, outline=(255, 255, 255, 255), width=max(3, s // 12))
    c = s / 2
    lw = max(3, int(s * 0.11))
    if kind == "check":
        d.line([(c - s * 0.22, c + s * 0.02), (c - s * 0.05, c + s * 0.19), (c + s * 0.24, c - s * 0.16)],
               fill=(255, 255, 255, 255), width=lw, joint="curve")
    elif kind == "cross":
        d.line([(c - s * 0.18, c - s * 0.18), (c + s * 0.18, c + s * 0.18)], fill=(255, 255, 255, 255), width=lw)
        d.line([(c + s * 0.18, c - s * 0.18), (c - s * 0.18, c + s * 0.18)], fill=(255, 255, 255, 255), width=lw)
    else:  # snowflake
        for ang in (0, 60, 120):
            rad = np.deg2rad(ang)
            dx, dy = np.cos(rad) * s * 0.22, np.sin(rad) * s * 0.22
            d.line([(c - dx, c - dy), (c + dx, c + dy)], fill=(255, 255, 255, 255), width=lw)
    return im.resize((size, size), Image.LANCZOS)


sprites.append(("plate_blue", draw_plate(26, (43, 143, 224, 255), "flake")))
sprites.append(("plate_green", draw_plate(28, (35, 165, 90, 255), "check")))
sprites.append(("plate_red", draw_plate(32, (229, 72, 77, 255), "cross")))

# ---------------- 预览拼图 ----------------
def checker(w, h, cell=12):
    yy, xx = np.mgrid[0:h, 0:w]
    c = (((xx // cell) + (yy // cell)) % 2).astype(np.uint8)
    arr = np.where(c[..., None] == 0, 200, 140).astype(np.uint8)
    return Image.fromarray(np.repeat(arr, 3, axis=2), "RGB")


prev = Image.new("RGB", (1100, 720), (24, 28, 36))
prev.paste(bg, (20, 20))
x = 420
y = 20
for name, im in sprites:
    if name == "bg":
        continue
    if name.startswith("tag_") or name.startswith("plate_"):
        prev.paste(im, (x, y), im)
        x += im.size[0] + 14
        if x > 900:
            x = 420; y += 46
        continue
    # 放大 2x 展示
    im2 = im.resize((im.size[0] * 2, im.size[1] * 2), Image.LANCZOS)
    cb = checker(im2.size[0], im2.size[1])
    cb.paste(im2, (0, 0), im2)
    prev.paste(cb, (x, y))
    x += cb.size[0] + 16
    if x > 860:
        x = 420; y += 200
prev.save(os.path.join(OUT, "asset_preview.png"))

# ---------------- 输出 C 数组 ----------------
def to_rgb565_be(im_rgba):
    """返回 (rgb565 大端字节数组, alpha 字节数组 or None)"""
    arr = np.asarray(im_rgba)
    r = arr[..., 0].astype(np.uint16) >> 3
    g = arr[..., 1].astype(np.uint16) >> 2
    b = arr[..., 2].astype(np.uint16) >> 3
    c = (r << 11) | (g << 5) | b
    hi = (c >> 8).astype(np.uint8)
    lo = (c & 0xFF).astype(np.uint8)
    px = np.empty((c.size * 2,), dtype=np.uint8)
    px[0::2] = hi.reshape(-1)
    px[1::2] = lo.reshape(-1)
    a = arr[..., 3].reshape(-1) if arr.shape[2] == 4 else None
    return px, a


hdr = """/* SNOWROLL assets —— 由 tools/gen_snowroll_assets.py 生成，请勿手改 */
#pragma once
#include <stdint.h>

typedef struct {
    uint16_t w, h;
    const uint8_t *px;   /* w*h*2 字节，大端 RGB565（= LV_COLOR_16_SWAP 内存序） */
    const uint8_t *a;    /* w*h 字节 alpha；NULL 表示不透明 */
} sr_sprite_t;

"""
c_parts = ['/* SNOWROLL assets —— 由 tools/gen_snowroll_assets.py 生成，请勿手改 */\n#include "snowroll_assets.h"\n']
for name, im in sprites:
    if name == "bg":
        rgba = im.convert("RGB")
        px, a = to_rgb565_be(rgba)
        c_parts.append("static const uint8_t s_%s_px[] = {\n" % name)
        c_parts.append(",".join(str(int(v)) for v in px))
        c_parts.append("\n};\n")
        c_parts.append("const sr_sprite_t sr_bg = { %d, %d, s_bg_px, 0 };\n" % (im.size[0], im.size[1]))
        hdr += "extern const sr_sprite_t sr_bg;\n"
        continue
    rgba = im.convert("RGBA")
    px, a = to_rgb565_be(rgba)
    c_parts.append("static const uint8_t s_%s_px[] = {\n" % name)
    c_parts.append(",".join(str(int(v)) for v in px))
    c_parts.append("\n};\n")
    c_parts.append("static const uint8_t s_%s_a[] = {\n" % name)
    c_parts.append(",".join(str(int(v)) for v in a))
    c_parts.append("\n};\n")
    c_parts.append("const sr_sprite_t sr_%s = { %d, %d, s_%s_px, s_%s_a };\n" % (name, im.size[0], im.size[1], name, name))
    hdr += "extern const sr_sprite_t sr_%s;\n" % name

hdr += "extern const sr_sprite_t sr_ball_frames[12];\n"
c_parts.append("const sr_sprite_t sr_ball_frames[12] = { sr_ball, sr_ball_f1, sr_ball_f2, sr_ball_f3, sr_ball_f4, sr_ball_f5, sr_ball_f6, sr_ball_f7, sr_ball_f8, sr_ball_f9, sr_ball_f10, sr_ball_f11 };\n")
open(os.path.join(ROOT, "main", "apps", "snowroll_assets.h"), "w").write(hdr)
open(os.path.join(ROOT, "main", "apps", "snowroll_assets.c"), "w").write("\n".join(c_parts))
print("generated", [n for n, _ in sprites])
print("c size:", os.path.getsize(os.path.join(ROOT, "main", "apps", "snowroll_assets.c")))
