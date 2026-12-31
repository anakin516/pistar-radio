#pragma once

#include <Arduino.h>
#include <math.h>

#include "radio_config.h"

/*
 * V1.0.29 频谱标定 (ui.cpp 与 ui_visual.cpp 共用同一套换算)
 * ---------------------------------------------------------------
 * dBFS -> "显示级别" 0..1:
 *   1) 按 SPEC_DB_MIN ~ SPEC_DB_MAX 线性归一;
 *   2) 乘 SPEC_GAIN (0.45~0.65) 压缩常态段  -> 说话/播音落在框体 30%~55%;
 *   3) 超过软膝 SPEC_KNEE 后按 SPEC_KNEE_GAIN 倍继续上冲 -> 强峰冲到 70%~85%;
 *   4) 底噪压缩: 低段按 SPEC_NOISE_CMP 做二次压缩 -> 静音/轻语明显回落;
 *   5) 低于 SPEC_DB_MIN 的频点归零, 在渲染时压回 SPEC_NOISE_Y 的底噪线。
 *
 * 高度与颜色同源 (spec_level), 所以折线越高的地方, 瀑布里也越亮。
 *
 * 频率轴 (SPEC_SYMMETRIC=1 时为**中心镜像**):
 *   屏幕中点 = 100Hz (低频主峰), 向左右两侧展开到 20kHz (高频边缘),
 *   同一个频带在左右各出现一次, 折线/网格/瀑布三者严格对称。
 */
namespace scopemap {

/* dBFS -> 显示级别 0..1 (压缩 + 软膝 + 底噪压缩) */
inline float spec_level(float db) {
  const float lo = (float)SPEC_DB_MIN;
  const float hi = (float)SPEC_DB_MAX;
  if (db <= lo) return 0.0f;
  float n = (db - lo) / (hi - lo);
  if (n > 1.0f) n = 1.0f;
  float m = n * (float)SPEC_GAIN;

  /* 软膝: 峰值段继续上冲 */
  if (m > (float)SPEC_KNEE) {
    m = (float)SPEC_KNEE + (m - (float)SPEC_KNEE) * (float)SPEC_KNEE_GAIN;
    if (m > 1.0f) m = 1.0f;
  }

  /* 底噪压缩: 低段二次压回, 静音/轻语时明显回落 */
  const float nc = (float)SPEC_NOISE_CMP;
  if (nc > 0.0f && m < nc) m = m * m / nc;

  return m;
}

/* dBFS -> 框体高度占比 0..1 (1 = 顶) */
inline float height_level(float db) {
  float y = (float)SPEC_NOISE_Y +
            ((float)SPEC_PEAK_Y - (float)SPEC_NOISE_Y) * spec_level(db);
  if (y < 0.0f) y = 0.0f;
  if (y > 1.0f) y = 1.0f;
  return y;
}

/* dBFS -> 颜色因子 0..1 (与高度同源, 再做一次 Gamma 收口暖色) */
inline float color_level(float db) {
  return powf(spec_level(db), (float)SPEC_COLOR_GAMMA);
}

/* ---- 频率轴 (分段对数) ---- */
constexpr float kAxisMinHz = 100.0f;
constexpr float kAxisMaxHz = 20000.0f;
constexpr float kWarpHz    = (float)SCOPE_WARP_HZ;    /* 低频区上界 (默认 3kHz) */
constexpr float kWarpPos   = (float)SCOPE_WARP_POS;   /* 低频区占宽比例 (默认 60%) */
constexpr float kLog200    = 2.30103f;                /* log10(200) */

/* 频率 -> 归一化横轴位置 0..1 (0=100Hz, 1=20kHz) */
inline float freq_pos(float hz) {
  if (hz <= kWarpHz) {
    const float d = log10f(kWarpHz / kAxisMinHz);
    float p = (d > 0.0f) ? (log10f(hz / kAxisMinHz) / d) : 0.0f;
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    return p * kWarpPos;
  }
  const float d = log10f(kAxisMaxHz / kWarpHz);
  float p = (d > 0.0f) ? (log10f(hz / kWarpHz) / d) : 0.0f;
  if (p < 0.0f) p = 0.0f;
  if (p > 1.0f) p = 1.0f;
  return kWarpPos + p * (1.0f - kWarpPos);
}

/* 归一化横轴位置 0..1 -> 频率 (freq_pos 的逆) */
inline float pos_freq(float p) {
  if (p < 0.0f) p = 0.0f;
  if (p > 1.0f) p = 1.0f;
  if (p <= kWarpPos) {
    const float d = log10f(kWarpHz / kAxisMinHz);
    return kAxisMinHz * powf(10.0f, (d * p) / kWarpPos);
  }
  const float d = log10f(kAxisMaxHz / kWarpHz);
  return kWarpHz * powf(10.0f, (d * (p - kWarpPos)) / (1.0f - kWarpPos));
}

/* 第 i 个对数频带的中心频率 (与 audio_scope 的频带划分完全一致) */
inline float band_center_hz(int i, int bins) {
  return kAxisMinHz * powf(200.0f, ((float)i + 0.5f) / (float)bins);
}

/* 频率 -> 频带浮点下标 (中心在 i+0.5) */
inline float band_index(float hz, int bins) {
  if (hz < kAxisMinHz) hz = kAxisMinHz;
  if (hz > kAxisMaxHz) hz = kAxisMaxHz;
  return (log10f(hz / kAxisMinHz) / kLog200) * (float)bins - 0.5f;
}

/* ---- 对称映射 (SPEC_SYMMETRIC=1) ----
 * 屏幕列 -> 归一化频率位置 u (0=中点, 1=两端):
 *   u = |x - 中点| / 半宽 -> 频率位置 = freq_pos 同样的分段对数换算。
 * 于是: 中点 = 100Hz (低频主峰), 左右两端 = 20kHz (高频边缘)。
 */
inline float sym_u(int x, int w) {
  const float c = (float)(w - 1) * 0.5f;
  if (c <= 0.0f) return 0.0f;
  float u = ((float)x - c) / c;
  if (u < 0.0f) u = -u;
  if (u > 1.0f) u = 1.0f;
  return u;
}

} // namespace scopemap
