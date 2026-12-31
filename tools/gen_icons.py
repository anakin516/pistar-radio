# -*- coding: utf-8 -*-
"""
CityRadio 收音机 —— 抗锯齿图标生成器
---------------------------------------------------------------
输出 src/icons/icon_set.{h,c}: 32x32 的 8-bit alpha (灰度) 位图数组。

为什么用生成器而不是手写像素:
  - 圆角/比例可以按设计坐标精确画, 再 8 倍超采样降采样得到**平滑抗锯齿边缘**;
  - 图标形状与尺寸集中在一处, 改一次重新生成即可, 不用手工抠像素;
  - 上屏时按 alpha 与屏幕真实底色混合 (和 src/ui_font.cpp 的文字抗锯齿同一套路),
    所以图标压在渐变按钮上也不会出现"底色补丁"。

用法:
    python tools/gen_icons.py

依赖: pillow
"""
import math
import os
import sys

try:
    from PIL import Image, ImageDraw, ImageChops
except ImportError:
    print("[错误] 需要 Pillow: python -m pip install pillow")
    sys.exit(1)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "src", "icons")

N = 32      # 输出图标尺寸 (32x32)
SS = 8      # 超采样倍数 (256x256 -> 32x32, BOX 降采样 = 面积平均 = 干净抗锯齿)
W = N * SS


# ---------------------------------------------------------------- 画布helper
def blank():
    return Image.new("L", (W, W), 0)


def p(v):
    """设计坐标 (32x32 空间) -> 超采样坐标"""
    return v * SS


def draw_poly_round(d, pts, r, fill=255):
    """实心圆角多边形: 画多边形 + 顶点补圆 (把尖角磨圆)"""
    sp = [(p(x), p(y)) for x, y in pts]
    d.polygon(sp, fill=fill)
    rr = p(r)
    for x, y in sp:
        d.ellipse([x - rr, y - rr, x + rr, y + rr], fill=fill)


def draw_rrect(d, x0, y0, x1, y1, r, fill=255):
    d.rounded_rectangle([p(x0), p(y0), p(x1), p(y1)], radius=p(r), fill=fill)


def draw_ring(img, cx, cy, ro, ri):
    """圆环 (外圆实心, 内圆挖空)"""
    tmp = Image.new("L", (W, W), 0)
    dt = ImageDraw.Draw(tmp)
    dt.ellipse([p(cx - ro), p(cy - ro), p(cx + ro), p(cy + ro)], fill=255)
    dt.ellipse([p(cx - ri), p(cy - ri), p(cx + ri), p(cy + ri)], fill=0)
    return ImageChops.lighter(img, tmp)


def down(m):
    """超采样图 -> 32x32 灰度 (面积平均, 边缘平滑)"""
    return m.resize((N, N), Image.BOX)


# ---------------------------------------------------------------- 图标定义
def ic_prev():
    m = blank(); d = ImageDraw.Draw(m)
    draw_rrect(d, 4.5, 5, 8.5, 27, 1.8)                    # 竖条
    draw_poly_round(d, [(11, 16), (26, 4.5), (26, 27.5)], 1.5)   # 左指三角
    return m


def ic_next():
    m = blank(); d = ImageDraw.Draw(m)
    draw_poly_round(d, [(21, 16), (6, 4.5), (6, 27.5)], 1.5)     # 右指三角
    draw_rrect(d, 23.5, 5, 27.5, 27, 1.8)                   # 竖条
    return m


def ic_play():
    m = blank(); d = ImageDraw.Draw(m)
    draw_poly_round(d, [(26, 16), (8, 4.5), (8, 27.5)], 1.2)
    return m


def ic_pause():
    m = blank(); d = ImageDraw.Draw(m)
    draw_rrect(d, 9, 5, 14, 27, 2.5)
    draw_rrect(d, 18, 5, 23, 27, 2.5)
    return m


def ic_list():
    m = blank(); d = ImageDraw.Draw(m)
    for y in (9, 16, 23):
        d.ellipse([p(4.6), p(y - 2.4), p(9.4), p(y + 2.4)], fill=255)
        draw_rrect(d, 13, y - 1.7, 27, y + 1.7, 1.7)
    return m


def ic_gear():
    m = blank()
    m = draw_ring(m, 16, 16, 10.4, 6.2)
    d = ImageDraw.Draw(m)
    for i in range(8):
        a = math.radians(i * 45.0 - 90.0)
        ca, sa = math.cos(a), math.sin(a)
        px, py = -sa, ca
        r0, r1 = 8.6, 13.8
        w0, w1 = 3.0, 1.9
        pts = [
            (16 + ca * r0 + px * w0, 16 + sa * r0 + py * w0),
            (16 + ca * r1 + px * w1, 16 + sa * r1 + py * w1),
            (16 + ca * r1 - px * w1, 16 + sa * r1 - py * w1),
            (16 + ca * r0 - px * w0, 16 + sa * r0 - py * w0),
        ]
        draw_poly_round(d, pts, 1.0)
    return m


def ic_speaker():
    m = blank(); d = ImageDraw.Draw(m)
    # 喇叭体 (竖条)
    draw_rrect(d, 2.0, 12.0, 6.2, 20.0, 1.2)
    # 喇叭罩 (向右张开的角)
    draw_poly_round(d, [(5.2, 12.0), (5.2, 20.0), (13.0, 24.0), (13.0, 8.0)], 1.0)
    # 声波 (两段粗弧)
    for r in (5.0, 8.6):
        d.arc([p(13.0 - r), p(16 - r), p(13.0 + r), p(16 + r)], -50, 50,
              fill=255, width=max(1, int(p(2.3))))
    return m


def ic_battery():
    """电池外形 (外壳描边, 无正极凸起); 电量条由代码按实际百分比实时画

    V1.0.24: 原来这里还画了一条"正极凸起"(x 27.4~30.6), 它和主体之间
    隔着 1.4 的缝, 降采样后就是一根**脱开的竖线** (实机反馈的"电量图标上
    有一竖线")。现在直接删掉, 并把主体加宽到 30.6 填满图标框。
    """
    tmp = Image.new("L", (W, W), 0)
    dt = ImageDraw.Draw(tmp)
    dt.rounded_rectangle([p(2), p(8), p(30.6), p(24)], radius=p(4.2), fill=255)
    dt.rounded_rectangle([p(5.2), p(11.2), p(27.4), p(20.8)], radius=p(2.2), fill=0)
    return tmp


def ic_home():
    m = blank(); d = ImageDraw.Draw(m)
    draw_poly_round(d, [(3.5, 16.0), (16, 9.0), (28.5, 16.0)], 1.5)
    draw_rrect(d, 7.5, 14.5, 24.5, 27.5, 1.8)
    return m


def ic_buffer():
    """缓冲中: 缺口圆环 (转圈意象)"""
    m = blank(); d = ImageDraw.Draw(m)
    d.arc([p(5), p(5), p(27), p(27)], 30, 335, fill=255, width=max(1, int(p(4.6))))
    return m


def ic_alert():
    """网络断开/失败: 感叹号"""
    m = blank(); d = ImageDraw.Draw(m)
    draw_rrect(d, 13.2, 4, 18.8, 20.5, 2.8)
    d.ellipse([p(12.6), p(23), p(19.4), p(29.8)], fill=255)
    return m


def ic_minus():
    m = blank(); d = ImageDraw.Draw(m)
    draw_rrect(d, 7, 13.6, 25, 18.4, 2.4)
    return m


def ic_plus():
    m = blank(); d = ImageDraw.Draw(m)
    draw_rrect(d, 7, 13.6, 25, 18.4, 2.4)
    draw_rrect(d, 13.6, 7, 18.4, 25, 2.4)
    return m


ICONS = [
    ("prev", ic_prev), ("next", ic_next), ("play", ic_play), ("pause", ic_pause),
    ("list", ic_list), ("gear", ic_gear), ("speaker", ic_speaker),
    ("battery", ic_battery), ("home", ic_home), ("buffer", ic_buffer),
    ("alert", ic_alert), ("minus", ic_minus), ("plus", ic_plus),
]


# ---------------------------------------------------------------- 输出
def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    blobs = []
    for _name, fn in ICONS:
        img = down(fn())
        px = list(img.getdata())
        assert len(px) == N * N
        blobs.append(px)

    hdr = [
        "/* 自动生成, 请勿手工修改 —— 由 tools/gen_icons.py 生成 */",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "/* 32x32 抗锯齿图标 (8-bit alpha 灰度, 0=透明 255=不透明) */",
        "enum {",
    ]
    for i, (name, _fn) in enumerate(ICONS):
        hdr.append("    IC_%s = %d," % (name.upper(), i))
    hdr.append("    IC_COUNT = %d" % len(ICONS))
    hdr += [
        "};",
        "",
        "#define ICON_SIZE %d" % N,
        "",
        "extern const uint8_t  ui_icon32_bits[];",
        "extern const uint16_t ui_icon32_offset[IC_COUNT + 1];",
        "",
    ]
    with open(os.path.join(OUT_DIR, "icon_set.h"), "w", encoding="utf-8") as fp:
        fp.write("\n".join(hdr))

    total = sum(len(b) for b in blobs)
    lines = [
        "/* 自动生成, 请勿手工修改 —— 由 tools/gen_icons.py 生成 */",
        '#include "icon_set.h"',
        "",
        "const uint8_t ui_icon32_bits[] = {",
    ]
    flat = []
    for b in blobs:
        flat.extend(b)
    for i in range(0, len(flat), 20):
        chunk = flat[i:i + 20]
        lines.append("    " + ", ".join("0x%02X" % v for v in chunk) + ",")
    lines.append("};")
    lines.append("")
    lines.append("const uint16_t ui_icon32_offset[IC_COUNT + 1] = {")
    off = 0
    offs = [0]
    for b in blobs:
        off += len(b)
        offs.append(off)
    for i in range(0, len(offs), 12):
        lines.append("    " + ", ".join(str(v) for v in offs[i:i + 12]) + ",")
    lines.append("};")
    lines.append("")
    with open(os.path.join(OUT_DIR, "icon_set.c"), "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines))

    print("[输出] %d 个图标, 每个 %dx%d 8bit alpha, 共 %d 字节 -> %s"
          % (len(ICONS), N, N, total, OUT_DIR))
    for i, (name, _fn) in enumerate(ICONS):
        m = down(dict(ICONS)[name]())
        px = list(m.getdata())
        print("    IC_%-8s %4d 字节  非零像素 %d" % (name.upper(), N * N, sum(1 for v in px if v > 0)))


if __name__ == "__main__":
    main()
