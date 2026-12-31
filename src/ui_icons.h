#pragma once

#include <Arduino.h>

#include "board_lgfx.hpp"
#include "icons/icon_set.h"

/*
 * V1.0.23 抗锯齿图标上屏
 * --------------------------------------------------------------
 *  - 图标是 32x32 的 8-bit alpha (灰度) 位图, 由 tools/gen_icons.py 生成,
 *    存在 src/icons/icon_set.c (13 个图标, 共 13,312 字节);
 *  - 上屏方式与 src/ui_font.cpp 的文字抗锯齿完全一致:
 *    先 readRect 读出图标区域下方的**真实像素**, 再按 alpha 把前景色混上去,
 *    最后 pushImage 写回 —— 所以图标压在渐变按钮上也不会出现"底色补丁";
 *  - 支持任意显示尺寸 (内部双线性缩放源图), 边缘保持平滑;
 *  - 颜色是原生 RGB565 (面板直写, RGB565 没有 alpha 通道, 所以"透明度"
 *    靠 alpha 位图自身实现, 不做背景色填充)。
 */
namespace uicon {

void begin(LGFX* gfx);

/* 画一个图标: 中心 (cx,cy), 显示边长 size (像素), 颜色 color (原生 RGB565) */
void draw(int cx, int cy, int size, int id, uint16_t color);

/* 电池图标内部的电量条 (几何与 icon_set 里的电池一致) */
void battery_fill(int x, int y, int size, int pct, uint16_t color);

} // namespace uicon
