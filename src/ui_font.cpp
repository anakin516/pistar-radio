#include "ui_font.h"

#include <LovyanGFX.hpp>

#include "fonts/font16.h"
#include "fonts/font20.h"
#include "fonts/font28.h"
#include "fonts/font40.h"

/* ------------------------------------------------------------------
 * UTF-8 解码: 返回码点, 并把后续字节指针前移
 * ---------------------------------------------------------------- */
static uint32_t utf8_next(const char*& p) {
  const uint8_t* u = reinterpret_cast<const uint8_t*>(p);
  uint32_t cp = 0;
  int extra = 0;

  if (u[0] < 0x80) { cp = u[0]; extra = 0; }
  else if ((u[0] & 0xE0) == 0xC0) { cp = u[0] & 0x1F; extra = 1; }
  else if ((u[0] & 0xF0) == 0xE0) { cp = u[0] & 0x0F; extra = 2; }
  else if ((u[0] & 0xF8) == 0xF0) { cp = u[0] & 0x07; extra = 3; }
  else { p++; return 0xFFFD; }

  for (int i = 1; i <= extra; ++i) {
    if ((u[i] & 0xC0) != 0x80) { p++; return 0xFFFD; }
    cp = (cp << 6) | (u[i] & 0x3F);
  }
  p += extra + 1;
  return cp;
}

/* ------------------------------------------------------------------
 * 字形查找 (字表按码点升序, 二分查找)
 * ---------------------------------------------------------------- */
static const ui_glyph_t* find_glyph(uint16_t cp, uint8_t size) {
  const ui_glyph_t* tbl = nullptr;
  uint16_t cnt = 0;

  switch (size) {
    case 16: tbl = ui_font16_glyphs; cnt = ui_font16_glyph_count; break;
    case 20: tbl = ui_font20_glyphs; cnt = ui_font20_glyph_count; break;
    case 28: tbl = ui_font28_glyphs; cnt = ui_font28_glyph_count; break;
    case 40: tbl = ui_font40_glyphs; cnt = ui_font40_glyph_count; break;
    default: return nullptr;
  }

  int lo = 0, hi = (int)cnt - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (tbl[mid].cp == cp) return &tbl[mid];
    if (tbl[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
  }
  return nullptr;
}

static const uint8_t* bits_for(uint8_t size) {
  switch (size) {
    case 16: return ui_font16_bits;
    case 20: return ui_font20_bits;
    case 28: return ui_font28_bits;
    case 40: return ui_font40_bits;
    default: return nullptr;
  }
}

/* ------------------------------------------------------------------
 * V1.0.10 动态文本回退字体 (LovyanGFX 内置 efontCN, GB2312 常用字):
 * 自带 8bpp 字库覆盖界面固定文案与常见字; 电台名/定位城市等动态中文
 * 不在字库时, 用 efontCN_16 (16/20px 档) / efontCN_24 (28px 档, 按比例放大到 28px)
 * 兜底绘制, 并同步参与 width() 宽度计算, 避免缺字空白与居中/截断错位。
 * 垂直方向以自带字库的同字号基线为基准偏移, 28px 放大后与自带字形等高对齐。
 * ---------------------------------------------------------------- */
static uint32_t rgb565_to_888(uint16_t c) {
  uint32_t r = (c >> 11) & 0x1F;
  uint32_t g = (c >> 5) & 0x3F;
  uint32_t b = c & 0x1F;
  r = (r << 3) | (r >> 2);
  g = (g << 2) | (g >> 4);
  b = (b << 3) | (b >> 2);
  return (r << 16) | (g << 8) | b;
}

static bool fallback_font(uint8_t size, const lgfx::IFont** font, float* scale, int* yoff) {
  /*
   * V1.0.11: 回退字体改用 efontCN 粗体 (_b)。自带字库是 msyhbd 粗体 8bpp,
   * 之前回退常规体笔画偏细、观感差异明显; 粗体字形尺寸/基线完全一致,
   * 仅增加约 15KB Flash, 与自带字的粗细更接近。
   */
  if (size <= 16) {
    *font = &lgfx::v1::fonts::efontCN_16_b; *scale = 1.0f; *yoff = 17; return true;
  }
  if (size <= 20) {
    *font = &lgfx::v1::fonts::efontCN_16_b; *scale = 20.0f / 16.0f; *yoff = 23; return true;
  }
  if (size <= 28) {
    *font = &lgfx::v1::fonts::efontCN_24_b; *scale = 28.0f / 24.0f; *yoff = 33; return true;
  }
  *font = &lgfx::v1::fonts::efontCN_16_b; *scale = 1.0f; *yoff = size; return true;
}

static int fallback_width(uint32_t cp, uint8_t size) {
  const lgfx::IFont* fb = nullptr;
  float sc = 1.0f;
  int yo = 0;
  if (!fallback_font(size, &fb, &sc, &yo)) return -1;
  lgfx::FontMetrics m;
  fb->getDefaultMetric(&m);
  if (!fb->updateFontMetric(&m, (uint16_t)cp)) return -1;
  int32_t sx = (int32_t)(65536.0f * sc);
  int w = (m.x_advance * sx) >> 16;
  return w > 0 ? w : 0;
}

static void draw_fallback_glyph(LovyanGFX& gfx, int x, int y, uint32_t cp, uint16_t fg, uint8_t size) {
  const lgfx::IFont* fb = nullptr;
  float sc = 1.0f;
  int yo = 0;
  if (!fallback_font(size, &fb, &sc, &yo)) return;
  lgfx::FontMetrics m;
  fb->getDefaultMetric(&m);
  if (!fb->updateFontMetric(&m, (uint16_t)cp)) return;
  lgfx::TextStyle style;
  style.fore_rgb888 = rgb565_to_888(fg);
  style.back_rgb888 = style.fore_rgb888;   /* 同色=不填充背景, 透明叠加到已有底色 */
  style.size_x = sc;
  style.size_y = sc;
  style.utf8 = true;
  int32_t filled = 0;
  fb->drawChar(&gfx, x, y + yo, (uint16_t)cp, &style, &m, filled);
}

/* ------------------------------------------------------------------
 * RGB565 颜色按 alpha (0..255) 在 fg / bg 之间混合 (V0.6.0: 8bpp 字库)
 * ---------------------------------------------------------------- */
static inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
  if (a == 0) return bg;
  if (a >= 255) return fg;
  uint32_t fr = (fg >> 11) & 0x1F, fg6 = (fg >> 5) & 0x3F, fb = fg & 0x1F;
  uint32_t br = (bg >> 11) & 0x1F, bg6 = (bg >> 5) & 0x3F, bb = bg & 0x1F;
  uint32_t ia = 255 - a;
  uint32_t r = (fr * a + br * ia + 127) / 255;
  uint32_t g = (fg6 * a + bg6 * ia + 127) / 255;
  uint32_t b = (fb * a + bb * ia + 127) / 255;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 单字形贴图缓冲 (最大 40x40, 仅 UI 线程使用) */
static uint16_t g_glyphBuf[48 * 48];

namespace uifont {

int height(uint8_t size) {
  switch (size) {
    case 16: return 16;
    case 20: return 20;
    case 28: return 28;
    case 40: return 40;
    default: return size;
  }
}

int width(const char* utf8, uint8_t size) {
  if (!utf8) return 0;
  int w = 0;
  const char* p = utf8;
  while (*p) {
    uint32_t cp = utf8_next(p);
    const ui_glyph_t* g = find_glyph((uint16_t)cp, size);
    if (g) {
      w += g->adv;
    } else {
      int fw = fallback_width(cp, size);
      w += (fw >= 0) ? fw : (size / 2);
    }
  }
  return w;
}

/*
 * V1.0.24: 暴露字形墨迹盒, 供界面把文字在按钮/徽标框里垂直居中。
 */
bool ink_metrics(uint8_t size, uint32_t cp, int* yoff, int* h) {
  const ui_glyph_t* g = find_glyph((uint16_t)cp, size);
  if (!g) return false;
  if (yoff) *yoff = g->yoff;
  if (h) *h = g->h;
  return true;
}

void draw(LovyanGFX& gfx, int x, int y, const char* utf8, uint16_t fg, uint16_t bg, uint8_t size) {
  if (!utf8) return;
  const uint8_t* bits = bits_for(size);
  if (!bits) return;

  const char* p = utf8;
  int cx = x;
  while (*p) {
    uint32_t cp = utf8_next(p);
    const ui_glyph_t* g = find_glyph((uint16_t)cp, size);
    if (!g) {
      /* 自带字库没有的字: 回退 LovyanGFX 内置 efontCN (V1.0.10) */
      int fw = fallback_width(cp, size);
      if (fw >= 0) {
        draw_fallback_glyph(gfx, cx, y, cp, fg, size);
        cx += fw;
      } else {
        cx += size / 2;
      }
      continue;
    }

    if (g->w && g->h && g->w <= 48 && g->h <= 48) {
      const uint8_t* src = bits + g->off;
      const int rowBytes = g->w;   // 8bpp: 每像素 1 字节, 行内无填充
      int px = cx + g->xoff, py = y + g->yoff;

      /*
       * 抗锯齿关键 1: 先读取字形区域下方的真实像素, 再按 alpha 把前景色混合上去。
       * (V0.4 用调用方传入的 bg 直接合成, 一旦 bg 与实际底色不一致, 字形四周
       *  就会出现一块异色底纹; 读取真实像素后与任何底色都能无缝融合。)
       *
       * 抗锯齿关键 2 (V0.5.2): LovyanGFX 的 readRect(uint16_t*) 读出的缓冲与
       * pushImage(uint16_t*) 接受的缓冲都是 swap565 线序 (高/低字节互换),
       * 而 fg 是原生 RGB565。之前直接在 swap565 底色上混原生 fg 再按线序写回,
       * 导致绿色(0x07E0)被当成 0xE007 显示成洋红、边缘出现彩色噪点。
       * 这里先换回原生值混合, 再换回线序写回。
       */
      gfx.readRect(px, py, g->w, g->h, g_glyphBuf);   // 读取真实底色 (void 返回)
      (void)bg;
      for (int ry = 0; ry < g->h; ++ry) {
        const uint8_t* row = src + ry * rowBytes;
        uint16_t* dst = g_glyphBuf + ry * g->w;
        for (int rx = 0; rx < g->w; ++rx) {
          uint8_t a = row[rx];
          if (a == 0) continue;                    // 透明像素保持原样 (仍为线序)
          uint16_t raw = dst[rx];
          uint16_t bgNative = (uint16_t)((raw >> 8) | (raw << 8));
          uint16_t outNative = (a >= 255) ? fg : blend565(fg, bgNative, a);
          dst[rx] = (uint16_t)((outNative >> 8) | (outNative << 8));
        }
      }
      gfx.pushImage(px, py, g->w, g->h, g_glyphBuf);
    }
    cx += g->adv;
  }
}

} // namespace uifont
