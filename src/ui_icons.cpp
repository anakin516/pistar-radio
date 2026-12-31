#include "ui_icons.h"

#include <esp_heap_caps.h>
#include <stdlib.h>
#include <string.h>

#include "icons/icon_set.h"
#include "log.h"

namespace {

LGFX* g_gfx = nullptr;

/*
 * 复用的上屏缓冲 (最大 32x32 = 2,048 B)。
 * V1.0.24: 从内部静态数组改成 PSRAM 动态申请 ——
 * 启动瞬时最低堆只剩 3,232 B, 内部静态每加 1 B 最低堆就等量下降,
 * 这 2 KB 拿回来很实在 (ui_visual 的两块纹理缓冲也是同样做法)。
 * 申请失败时兜底走内部 malloc, 保证图标功能不挂。
 */
uint16_t* g_buf = nullptr;

/*
 * 本项目既有约定 (src/ui_font.cpp V0.5.2 实机验证):
 *   readRect(uint16_t*) 读出的缓冲与 pushImage(uint16_t*) 接受的缓冲都是
 *   **swap565 线序**, 而颜色常量是原生 RGB565。
 *   所以: 读出来先换回原生值做混合, 混完再换回线序写回。
 */
inline uint16_t swap565v(uint16_t v) {
  return (uint16_t)((v >> 8) | (v << 8));
}

/* alpha 混合 (a=255 全前景, a=0 全背景) */
inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
  const int inv = 255 - a;
  const int r = (int)((fg >> 11) & 0x1F) * a + (int)((bg >> 11) & 0x1F) * inv;
  const int g = (int)((fg >> 5) & 0x3F) * a + (int)((bg >> 5) & 0x3F) * inv;
  const int b = (int)(fg & 0x1F) * a + (int)(bg & 0x1F) * inv;
  return (uint16_t)(((r / 255) << 11) | ((g / 255) << 5) | (b / 255));
}

/* 源 alpha 双线性采样 (32x32 -> 任意显示尺寸) */
uint8_t sample_alpha(const uint8_t* src, float sx, float sy) {
  if (sx < 0.0f) sx = 0.0f;
  if (sy < 0.0f) sy = 0.0f;
  if (sx > (float)(ICON_SIZE - 1)) sx = (float)(ICON_SIZE - 1);
  if (sy > (float)(ICON_SIZE - 1)) sy = (float)(ICON_SIZE - 1);
  const int x0 = (int)sx, y0 = (int)sy;
  const int x1 = (x0 < ICON_SIZE - 1) ? x0 + 1 : x0;
  const int y1 = (y0 < ICON_SIZE - 1) ? y0 + 1 : y0;
  const float fx = sx - (float)x0, fy = sy - (float)y0;
  const float a00 = src[y0 * ICON_SIZE + x0];
  const float a10 = src[y0 * ICON_SIZE + x1];
  const float a01 = src[y1 * ICON_SIZE + x0];
  const float a11 = src[y1 * ICON_SIZE + x1];
  const float v = (a00 * (1.0f - fx) + a10 * fx) * (1.0f - fy)
                + (a01 * (1.0f - fx) + a11 * fx) * fy;
  return (uint8_t)(v + 0.5f);
}

} // namespace

namespace uicon {

void begin(LGFX* gfx) {
  g_gfx = gfx;
  if (!g_buf) {
    const size_t bytes = sizeof(uint16_t) * ICON_SIZE * ICON_SIZE;
    g_buf = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (g_buf) {
      LOG_PRINTF("[UI] 图标上屏缓冲 %u 字节 (PSRAM)\n", (unsigned)bytes);
    } else {
      g_buf = (uint16_t*)malloc(bytes);      /* 兜底: 内部 RAM (正常走不到) */
      LOG_PRINTF("[UI] 图标缓冲 PSRAM 申请失败, 回落内部 RAM %u 字节\n", (unsigned)bytes);
    }
  }
}

void draw(int cx, int cy, int size, int id, uint16_t color) {
  if (!g_gfx || !g_buf || id < 0 || id >= IC_COUNT || size <= 0) return;
  if (size > ICON_SIZE) size = ICON_SIZE;
  const uint8_t* src = ui_icon32_bits + ui_icon32_offset[id];

  const int x = cx - size / 2;
  const int y = cy - size / 2;

  /* 1) 读回这块区域的真实像素 (渐变底也照原样读回来) */
  g_gfx->readRect(x, y, size, size, g_buf);

  /* 2) 按 alpha 混合前景色 */
  const float scale = (float)ICON_SIZE / (float)size;
  for (int dy = 0; dy < size; ++dy) {
    for (int dx = 0; dx < size; ++dx) {
      const float sx = ((float)dx + 0.5f) * scale - 0.5f;
      const float sy = ((float)dy + 0.5f) * scale - 0.5f;
      const uint8_t a = sample_alpha(src, sx, sy);
      if (a == 0) continue;
      const uint16_t raw = g_buf[dy * size + dx];
      const uint16_t bgNative = swap565v(raw);
      const uint16_t outNative = (a >= 255) ? color : blend565(color, bgNative, a);
      g_buf[dy * size + dx] = swap565v(outNative);
    }
  }

  /* 3) 写回 (缓冲是 swap565 线序, 用普通 uint16_t* 传) */
  g_gfx->pushImage(x, y, size, size, g_buf);
}

void battery_fill(int x, int y, int size, int pct, uint16_t color) {
  if (!g_gfx || pct < 0) return;
  /* V1.0.62 / V1.0.63 几何修正 (顶栏"框线与里面的填充没对齐"):
   *
   * V1.0.61 的旧算法把 tools/gen_icons.py 的内腔设计坐标 (5.2~27.4 x 11.2~20.8)
   * 直接乘 size/32=0.75 再取整 -> ix0=3 / iy0=8 / iw=16 / ih=7:
   *   左边界 3 比真实内腔起点 3.9 靠左 -> 画进了框线;
   *   右边界 3+16=19 比真实内腔终点 20.55 短 1.55px -> 没画到, 露底色;
   *   上边界 8 比真实 8.4 靠上 -> 压住抗锯齿过渡;
   *   下边界 8+7=15 比真实 15.6 短 0.6px -> 没画到, 露底色。
   * 结果填充块整体"偏左上", 右边和下边各漏一条底色缝 —— 就是实机看到的
   * "框线和填充没对好"。
   *
   * V1.0.62 起改按 uicon::draw 双线性降采样后**真正 alpha==0 的纯内腔**取值。
   * V1.0.63 更正右边界: 程序化逐行统计 (不是肉眼数格子) 得到 24px 下纯内腔
   *   = **x 5..19 (15px) / y 9..14 (6px)** —— 连续 6 行 (9~14) 的零段完全一致。
   *   (V1.0.62 误取 x 5..18, 右侧漏掉 x=19 这一列 6 px 纯底色 -> 本版补齐)
   * 填充块正好落在这块纯内腔里, 四边各留 1px 抗锯齿过渡:
   *   既不压框线, 也不漏底色, 填充块居中于框内。
   * (数值是用固件里真实的 src/icons/icon_set.c 位图逐像素复算出来的)
   */
  const float sc = (float)size / 32.0f;
  int ix0, iy0, iw, ih;
  if (size == 24) {
    ix0 = 5; iy0 = 9; iw = 15; ih = 6;      /* 纯内腔 (逐像素复算, x 5..19 / y 9..14) */
  } else {
    /* 与 24px 分支同源: 内腔设计坐标 +/- 抗锯齿余量 (V1.0.63 实测 1.1~1.2px) */
    ix0 = (int)(5.2f * sc + 1.1f);
    iy0 = (int)(11.2f * sc + 0.6f);
    iw  = (int)((27.4f - 5.2f) * sc - 1.1f);
    ih  = (int)((20.8f - 11.2f) * sc - 1.2f);
    if (iw < 1) iw = 1;
    if (ih < 1) ih = 1;
  }
  int w = iw * pct / 100;
  if (w < 2) w = 2;
  if (w > iw) w = iw;
  g_gfx->fillRect(x + ix0, y + iy0, w, ih, color);
}

} // namespace uicon
