#pragma once

#include <Arduino.h>
#include "LovyanGFX.hpp"

/*
 * 中文点阵字体渲染 (V0.4: 4bpp 抗锯齿)
 * --------------------------------------------------------------
 * 字库由 tools/gen_font.py 依据源码中实际用到的汉字自动生成,
 * 4bpp 灰度 (alpha 0..15), 绘制时按 alpha 与背景色混合后整块贴图,
 * 字体边缘平滑无锯齿。
 */
namespace uifont {

// 与 include/project_config.h 中的 UI_FONT_* 对应
constexpr uint8_t FONT_SMALL = 16;
constexpr uint8_t FONT_BODY  = 20;
constexpr uint8_t FONT_TITLE = 28;
constexpr uint8_t FONT_CLOCK = 40;   // 仅 ASCII (数字时钟)

/* 绘制一行 UTF-8 文本; bg 为文字区域的底色 (调用方已知, 用于抗锯齿混合) */
void draw(LovyanGFX& gfx, int x, int y, const char* utf8, uint16_t fg, uint16_t bg, uint8_t size);

/* 文本像素宽度 */
int width(const char* utf8, uint8_t size);

/*
 * V1.0.24: 取指定字号下某字形的**墨迹盒** (相对绘制原点的 y 偏移 与 墨迹高)。
 *
 * 为什么要这个: uifont::height() 返回的是**标称字号** (16/20/28/40),
 * 不是字形的实际墨迹高度, 而且墨迹会往下溢出绘制原点 (yoff > 0)。
 * 之前按标称字号垂直居中, 结果字压在框底线上 (用户反馈"HLS 压住底框线")。
 * 用本接口按真实墨迹盒居中, 换字号/换字库都不用再手调常数。
 * 找不到字形返回 false (调用方应保留兜底值)。
 */
bool ink_metrics(uint8_t size, uint32_t cp, int* yoff, int* h);

/* 文本像素高度 */
int height(uint8_t size);

} // namespace uifont
