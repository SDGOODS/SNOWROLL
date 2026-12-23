#!/usr/bin/env python3
"""
gen_doodle_assets.py —— 生成「纸飞机大战」涂鸦风精灵，并导出 LVGL C 数组。

美术为本工程原创（铅笔/墨水手绘风），不复制任何第三方游戏素材。
生成物：main/apps/doodle_assets.c / doodle_assets.h

用法：python3 tools/gen_doodle_assets.py
依赖：Pillow
"""
import math
import os
import random

from PIL import Image, ImageDraw, ImageFilter

OUT_C = os.path.join(os.path.dirname(__file__), "..", "main", "apps", "doodle_assets.c")
OUT_H = os.path.join(os.path.dirname(__file__), "..", "main", "apps", "doodle_assets.h")

S = 4  # 超采样倍率

INK = (34, 32, 30, 255)
INK_SOFT = (60, 57, 52, 255)
PAPER = (255, 253, 246, 255)
RED = (198, 62, 50, 255)
BLUE = (52, 96, 148, 255)
AMBER = (214, 150, 44, 255)
GREY = (120, 116, 108, 255)


def canvas(w, h, bg=(0, 0, 0, 0)):
    im = Image.new("RGBA", (w * S, h * S), bg)
    return im, ImageDraw.Draw(im)


def jitter(pts, amp, rnd):
    return [(x + rnd.uniform(-amp, amp), y + rnd.uniform(-amp, amp)) for x, y in pts]


def stroke(d, pts, w=1.6, color=INK, amp=0.5, passes=2, rnd=None, alpha=255):
    """手绘线：多遍轻微抖动 + 圆头，模拟铅笔/针管笔"""
    rnd = rnd or random
    for p in range(passes):
        jp = jitter(pts, amp * (1 + p * 0.6), rnd)
        col = (color[0], color[1], color[2], alpha if p == 0 else max(40, alpha // 2))
        d.line([(x * S, y * S) for x, y in jp], fill=col, width=max(1, int(w * S)), joint="curve")
        r = w * S / 2
        for x, y in jp:
            d.ellipse([x * S - r, y * S - r, x * S + r, y * S + r], fill=col)


def closed(pts):
    return pts + [pts[0]]


def poly(d, pts, fill=None, outline=INK, w=1.8, amp=0.45, rnd=None):
    rnd = rnd or random
    if fill:
        d.polygon([(x * S, y * S) for x, y in pts], fill=fill)
    stroke(d, closed(pts), w=w, color=outline, amp=amp, rnd=rnd)


def ellipse(d, box, fill=None, outline=INK, w=1.6, amp=0.35, rnd=None):
    rnd = rnd or random
    x0, y0, x1, y1 = box
    if fill:
        d.ellipse([x0 * S, y0 * S, x1 * S, y1 * S], fill=fill)
    pts = []
    n = 28
    for i in range(n):
        a = 2 * math.pi * i / n
        pts.append(((x0 + x1) / 2 + (x1 - x0) / 2 * math.cos(a),
                    (y0 + y1) / 2 + (y1 - y0) / 2 * math.sin(a)))
    stroke(d, closed(pts), w=w, color=outline, amp=amp, rnd=rnd)


def shade(d, lines, w=0.8, alpha=110):
    rnd = random
    for pts in lines:
        stroke(d, pts, w=w, color=INK_SOFT, amp=0.5, passes=1, rnd=rnd, alpha=alpha)


def finish(im, w, h, name, blur=0.5):
    im = im.resize((w, h), Image.LANCZOS)
    if blur:
        im = im.filter(ImageFilter.GaussianBlur(blur))
    # 轻微纸纹噪点：只在已有像素上做明暗扰动，不新增不透明像素
    px = im.load()
    rnd = random.Random(hash(name) & 0xFFFF)
    for y in range(h):
        for x in range(w):
            r, g, b, a = px[x, y]
            if a > 8:
                k = rnd.randint(-7, 7)
                px[x, y] = (max(0, min(255, r + k)), max(0, min(255, g + k)),
                            max(0, min(255, b + k)), a)
    return im


# ---------------------------------------------------------------- 玩家飞机
def make_player():
    w, h = 62, 68
    im, d = canvas(w, h)
    rnd = random.Random(11)
    cx = 31
    # 主翼（大后掠三角翼，先画在机身下面）
    lw = [(26, 24), (3, 48), (6, 55), (27, 45)]
    rw = [(36, 24), (59, 48), (56, 55), (35, 45)]
    poly(d, lw, fill=(250, 246, 234, 255), w=2.2, rnd=rnd)
    poly(d, rw, fill=(250, 246, 234, 255), w=2.2, rnd=rnd)
    # 尾翼
    lt = [(25, 49), (15, 62), (20, 65), (29, 57)]
    rt = [(37, 49), (47, 62), (42, 65), (33, 57)]
    poly(d, lt, fill=(250, 246, 234, 255), w=1.9, rnd=rnd)
    poly(d, rt, fill=(250, 246, 234, 255), w=1.9, rnd=rnd)
    # 机身
    body = [(cx, 4), (38, 15), (40, 34), (38, 50), (cx, 60), (24, 50), (22, 34), (24, 15)]
    poly(d, body, fill=(255, 253, 246, 255), w=2.3, rnd=rnd)
    # 机头桨
    stroke(d, [(cx - 8, 9), (cx + 8, 9)], w=2.6, amp=0.4, rnd=rnd)
    stroke(d, [(cx, 3), (cx, 8)], w=2.0, amp=0.2, rnd=rnd)
    # 座舱
    ellipse(d, (26, 18, 36, 29), fill=(206, 224, 238, 255), w=1.9, rnd=rnd)
    ellipse(d, (29, 21, 33, 26), fill=None, w=1.0, rnd=rnd)
    # 铆钉线
    stroke(d, [(cx, 30), (cx, 56)], w=1.0, amp=0.3, passes=1, alpha=120, rnd=rnd)
    shade(d, [[(25, 38), (29, 47)], [(27, 50), (30, 55)],
              [(37, 38), (33, 47)], [(35, 50), (32, 55)],
              [(9, 50), (21, 40)], [(53, 50), (41, 40)]], w=1.0, alpha=120)
    # 尾焰
    for i, x in enumerate((25, 31, 37)):
        stroke(d, [(x, 60), (x - 2 + i, 66), (x + 1, 64)], w=1.8,
               color=(196, 88, 42, 255), amp=0.4, passes=1, rnd=rnd)
    return finish(im, w, h, "player", blur=0.25)


# ---------------------------------------------------------------- 小型敌机
def make_enemy():
    w, h = 46, 48
    im, d = canvas(w, h)
    rnd = random.Random(23)
    cx = 23
    # 机头朝下：大三角翼在上，尾翼在下
    lw = [(19, 20), (2, 7), (1, 15), (18, 32)]
    rw = [(27, 20), (44, 7), (45, 15), (28, 32)]
    poly(d, lw, fill=(248, 243, 230, 255), w=2.0, rnd=rnd)
    poly(d, rw, fill=(248, 243, 230, 255), w=2.0, rnd=rnd)
    # 机头（朝下）
    body = [(cx, 45), (17, 33), (18, 16), (cx, 5), (28, 16), (29, 33)]
    poly(d, body, fill=(255, 253, 246, 255), w=2.2, rnd=rnd)
    # 尾翼（上端）
    poly(d, [(19, 12), (12, 4), (17, 3), (23, 10)], fill=(248, 243, 230, 255), w=1.6, rnd=rnd)
    poly(d, [(27, 12), (34, 4), (29, 3), (23, 10)], fill=(248, 243, 230, 255), w=1.6, rnd=rnd)
    ellipse(d, (20, 26, 26, 33), fill=(228, 210, 206, 255), w=1.5, rnd=rnd)
    # 双发动机圆
    ellipse(d, (10, 11, 16, 17), fill=None, w=1.4, rnd=rnd)
    ellipse(d, (30, 11, 36, 17), fill=None, w=1.4, rnd=rnd)
    shade(d, [[(18, 22), (22, 31)], [(28, 22), (24, 31)],
              [(6, 12), (14, 22)], [(40, 12), (32, 22)]], w=0.9, alpha=120)
    return finish(im, w, h, "enemy", blur=0.25)


# ---------------------------------------------------------------- 运输机
def make_freighter():
    w, h = 66, 72
    im, d = canvas(w, h)
    rnd = random.Random(37)
    cx = 33
    # 宽直翼
    lw = [(25, 26), (2, 20), (2, 30), (24, 40)]
    rw = [(41, 26), (64, 20), (64, 30), (42, 40)]
    poly(d, lw, fill=(247, 241, 227, 255), w=2.1, rnd=rnd)
    poly(d, rw, fill=(247, 241, 227, 255), w=2.1, rnd=rnd)
    # 尾翼（机尾在上，机头朝下）
    poly(d, [(24, 14), (14, 3), (19, 1), (28, 9)], fill=(247, 241, 227, 255), w=1.8, rnd=rnd)
    poly(d, [(42, 14), (52, 3), (47, 1), (38, 9)], fill=(247, 241, 227, 255), w=1.8, rnd=rnd)
    # 机身（圆角矩形，机头朝下）
    body = [(cx, 68), (24, 58), (23, 20), (27, 9), (cx, 5), (39, 9), (43, 20), (42, 58)]
    poly(d, body, fill=(255, 253, 246, 255), w=2.3, rnd=rnd)
    # 货舱门/箱
    for by in (22, 38):
        d.rectangle([24 * S, by * S, 42 * S, (by + 12) * S], fill=(244, 236, 216, 255))
        stroke(d, closed([(24, by), (42, by), (42, by + 12), (24, by + 12)]),
               w=1.5, amp=0.4, rnd=rnd)
        stroke(d, [(27, by + 6), (39, by + 6)], w=0.9, amp=0.3, passes=1, alpha=120, rnd=rnd)
    # 驾驶舱（靠近机头）
    ellipse(d, (28, 52, 38, 61), fill=(208, 224, 236, 255), w=1.7, rnd=rnd)
    # 发动机
    for x in (9, 47):
        ellipse(d, (x, 14, x + 10, 24), fill=(236, 230, 214, 255), w=1.5, rnd=rnd)
        stroke(d, [(x + 5, 14), (x + 5, 24)], w=1.0, amp=0.3, passes=1, alpha=120, rnd=rnd)
    shade(d, [[(22, 34), (26, 44)], [(44, 34), (40, 44)], [(8, 32), (18, 26)]], w=0.9, alpha=110)
    return finish(im, w, h, "freighter", blur=0.25)


# ---------------------------------------------------------------- 子弹
def make_bullet():
    w, h = 12, 26
    im, d = canvas(w, h)
    rnd = random.Random(5)
    body = [(6, 1), (10, 8), (9.5, 21), (6, 25), (2.5, 21), (2, 8)]
    poly(d, body, fill=(88, 82, 72, 255), w=1.8, rnd=rnd)
    poly(d, [(5, 3), (8, 8), (7.5, 16), (5, 18), (3.5, 16), (3, 8)],
         fill=(230, 170, 70, 255), w=1.0, rnd=rnd)
    return finish(im, w, h, "bullet", blur=0.2)


# ---------------------------------------------------------------- 爆炸三帧
def make_explosion(idx):
    w = h = 58
    im, d = canvas(w, h)
    rnd = random.Random(100 + idx)
    cx = cy = w / 2
    scale = (0.55, 0.8, 1.0)[idx]
    # 放射状短线
    n = 12 + idx * 4
    for i in range(n):
        a = 2 * math.pi * i / n + rnd.uniform(-0.12, 0.12)
        r0 = (5 + rnd.uniform(0, 4)) * scale
        r1 = (16 + rnd.uniform(0, 9)) * scale
        stroke(d, [(cx + r0 * math.cos(a), cy + r0 * math.sin(a)),
                   (cx + r1 * math.cos(a), cy + r1 * math.sin(a))],
               w=1.5 + idx * 0.3, amp=0.7, passes=1, rnd=rnd,
               alpha=255 - idx * 25)
    # 内圈烟团
    for i in range(3 + idx):
        a = 2 * math.pi * i / (3 + idx) + 0.4
        rr = (6 + i * 1.5) * scale
        x = cx + rr * math.cos(a)
        y = cy + rr * math.sin(a)
        ellipse(d, (x - 5 * scale, y - 5 * scale, x + 5 * scale, y + 5 * scale),
                fill=None, w=1.2, amp=0.8, rnd=rnd)
    return finish(im, w, h, f"exp{idx}")


# ---------------------------------------------------------------- 道具
def make_powerup(kind):
    w = h = 44
    im, d = canvas(w, h)
    rnd = random.Random(200 + hash(kind) % 50)
    # 手绘圆牌
    ring = {"bullet": BLUE, "bomb": INK, "heart": RED}[kind]
    ellipse(d, (3, 3, 41, 41), fill=(255, 251, 236, 245), outline=ring, w=2.6, amp=0.6, rnd=rnd)
    ellipse(d, (7, 7, 37, 37), fill=None, outline=ring, w=1.0, amp=0.8, rnd=rnd)
    if kind == "bullet":
        # 三发小子弹
        for x in (16, 22, 28):
            poly(d, [(x, 13), (x + 2.5, 19), (x, 31), (x - 2.5, 19)],
                 fill=(252, 238, 196, 255), w=1.2, rnd=rnd)
    elif kind == "bomb":
        ellipse(d, (14, 16, 30, 32), fill=(52, 50, 48, 235), w=1.4, rnd=rnd)
        stroke(d, [(27, 17), (31, 12), (34, 14)], w=1.6, color=RED, amp=0.5, rnd=rnd)
        for a in (0, 1.2, 2.4):
            stroke(d, [(34 + 3 * math.cos(a), 12 + 3 * math.sin(a)),
                       (35 + 5 * math.cos(a), 11 + 5 * math.sin(a))],
                   w=1.0, color=AMBER, passes=1, amp=0.3, rnd=rnd)
    else:  # heart
        pts = []
        for i in range(40):
            t = 2 * math.pi * i / 40
            x = 22 + 9.5 * (math.sin(t) ** 3)
            y = 23 - (7.2 * math.cos(t) - 3.0 * math.cos(2 * t) - 1.6 * math.cos(3 * t)
                      - 0.9 * math.cos(4 * t))
            pts.append((x, y + 1))
        poly(d, pts, fill=(206, 78, 66, 235), w=1.6, rnd=rnd)
    return finish(im, w, h, f"pw_{kind}")


# ---------------------------------------------------------------- 背景小涂鸦
def make_doodle(kind):
    w, h = (72, 46) if kind == "cloud" else (54, 54)
    im, d = canvas(w, h)
    rnd = random.Random(300 + hash(kind) % 40)
    c = (176, 170, 156, 255)
    if kind == "cloud":
        pts = [(10, 30), (16, 18), (26, 20), (32, 12), (44, 16), (50, 26), (62, 28),
               (60, 36), (14, 36)]
        stroke(d, closed(pts), w=1.5, color=c, amp=0.9, rnd=rnd)
        stroke(d, [(20, 36), (26, 28), (33, 32)], w=1.0, color=c, amp=0.6, passes=1, rnd=rnd)
    elif kind == "star":
        pts = []
        for i in range(10):
            a = -math.pi / 2 + i * math.pi / 5
            r = 17 if i % 2 == 0 else 7
            pts.append((27 + r * math.cos(a), 27 + r * math.sin(a)))
        stroke(d, closed(pts), w=1.5, color=c, amp=0.8, rnd=rnd)
    elif kind == "spiral":
        pts = []
        for i in range(46):
            t = i / 45 * 3.2 * math.pi
            r = 3 + t * 2.0
            pts.append((27 + r * math.cos(t), 27 + r * math.sin(t)))
        stroke(d, pts, w=1.4, color=c, amp=0.5, rnd=rnd)
    else:  # paperplane
        body = [(6, 30), (44, 10), (30, 42)]
        poly(d, body, fill=None, outline=c, w=1.5, rnd=rnd)
        stroke(d, [(30, 42), (26, 28), (44, 10)], w=1.2, color=c, amp=0.6, rnd=rnd)
        stroke(d, [(26, 28), (8, 22)], w=1.0, color=c, amp=0.5, passes=1, rnd=rnd)
    return finish(im, w, h, f"doodle_{kind}", blur=0.8)


# ---------------------------------------------------------------- 标题字（手写感）
def make_title():
    from PIL import ImageFont
    w, h = 214, 70
    im, d = canvas(w, h)
    rnd = random.Random(909)
    font_path = "/System/Library/Fonts/Supplemental/Songti.ttc"
    try:
        f = ImageFont.truetype(font_path, 44 * S, index=1)   # 宋体粗
    except Exception:
        f = ImageFont.truetype(font_path, 44 * S)
    txt = "飞机大战"
    # 多遍轻微错位，模拟手写描边
    for k, off in enumerate([(-1.2, 0.8), (1.0, -0.6), (0, 0)]):
        layer = Image.new("RGBA", im.size, (0, 0, 0, 0))
        ld = ImageDraw.Draw(layer)
        ld.text((18 * S + off[0] * S, 4 * S + off[1] * S), txt, font=f,
                fill=(34, 32, 30, 255 if k == 2 else 90))
        im.alpha_composite(layer)
    # 下划线（手绘）
    stroke(d, [(16, 58), (62, 60), (118, 57), (172, 60), (198, 58)], w=2.2,
           amp=0.9, passes=2, rnd=rnd)
    # 小星星点缀
    for (x, y, r) in ((10, 20, 3), (204, 26, 2.4), (190, 10, 2)):
        pts = []
        for i in range(10):
            a = -math.pi / 2 + i * math.pi / 5
            rr = r if i % 2 == 0 else r * 0.42
            pts.append((x + rr * math.cos(a), y + rr * math.sin(a)))
        stroke(d, closed(pts), w=1.4, amp=0.4, passes=1, rnd=rnd)
    return finish(im, w, h, "title", blur=0.35)


def emit_c(images):
    lines = []
    lines.append("/*\n * doodle_assets.c —— 涂鸦风精灵（由 tools/gen_doodle_assets.py 自动生成，勿手改）\n"
                 " *\n * 美术为本工程原创（铅笔/墨水手绘风），不复制任何第三方游戏素材。\n"
                 " * 像素格式：LV_IMG_CF_TRUE_COLOR_ALPHA（RGB565 高字节在前 + 8bit alpha），\n"
                 " * 由 LV_COLOR_16_SWAP=1 的工程直接使用。\n */\n")
    lines.append('#include "doodle_assets.h"\n')
    for name, im in images:
        w, h = im.size
        px = im.load()
        data = bytearray()
        for y in range(h):
            for x in range(w):
                r, g, b, a = px[x, y]
                if a == 0:
                    data += b"\x00\x00\x00"
                    continue
                v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
                data += bytes(((v >> 8) & 0xFF, v & 0xFF, a))
        lines.append(f"/* {name}: {w}x{h} */")
        lines.append(f"static const uint8_t {name}_map[] = {{")
        for i in range(0, len(data), 16):
            lines.append("    " + ", ".join(f"0x{b:02X}" for b in data[i:i + 16]) + ",")
        lines.append("};")
        lines.append(f"const lv_img_dsc_t {name} = {{")
        lines.append("    .header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA,")
        lines.append("    .header.always_zero = 0,")
        lines.append(f"    .header.w = {w},")
        lines.append(f"    .header.h = {h},")
        lines.append(f"    .data_size = {len(data)},")
        lines.append(f"    .data = {name}_map,")
        lines.append("};\n")
    with open(OUT_C, "w") as f:
        f.write("\n".join(lines))

    hdr = ['/* doodle_assets.h —— 自动生成，勿手改 */', '#pragma once', '',
           '#include "lvgl.h"', '',
           '#ifdef __cplusplus', 'extern "C" {', '#endif', '']
    for name, _ in images:
        hdr.append(f"extern const lv_img_dsc_t {name};")
    hdr += ['', '#ifdef __cplusplus', '}', '#endif', '']
    with open(OUT_H, "w") as f:
        f.write("\n".join(hdr))


def main():
    random.seed(7)
    images = [
        ("doodle_title", make_title()),
        ("doodle_player", make_player()),
        ("doodle_enemy", make_enemy()),
        ("doodle_freighter", make_freighter()),
        ("doodle_bullet", make_bullet()),
        ("doodle_exp0", make_explosion(0)),
        ("doodle_exp1", make_explosion(1)),
        ("doodle_exp2", make_explosion(2)),
        ("doodle_pw_bullet", make_powerup("bullet")),
        ("doodle_pw_bomb", make_powerup("bomb")),
        ("doodle_pw_heart", make_powerup("heart")),
        ("doodle_cloud", make_doodle("cloud")),
        ("doodle_star", make_doodle("star")),
        ("doodle_spiral", make_doodle("spiral")),
        ("doodle_paperplane", make_doodle("paperplane")),
    ]

    # 预览图（便于肉眼检查），生成到 tools/out/doodle_preview.png
    outdir = os.path.join(os.path.dirname(__file__), "out")
    os.makedirs(outdir, exist_ok=True)
    W = 760
    H = 560
    sheet = Image.new("RGBA", (W, H), (246, 241, 228, 255))
    x = y = 16
    rowh = 0
    for name, im in images:
        if x + im.width + 16 > W:
            x = 16
            y += rowh + 18
            rowh = 0
        sheet.alpha_composite(im, (x, y))
        x += im.width + 24
        rowh = max(rowh, im.height)
    sheet.convert("RGB").save(os.path.join(outdir, "doodle_preview.png"))
    emit_c(images)
    print(f"OK: {len(images)} sprites -> {OUT_C}")
    print(f"preview -> {os.path.join(outdir, 'doodle_preview.png')}")


if __name__ == "__main__":
    main()
