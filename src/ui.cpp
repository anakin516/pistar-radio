#include "ui.h"

#include <math.h>
#include <time.h>

#include "log.h"
#include "radio_config.h"
#include "scope_map.h"
#include "store.h"
#include "ui_font.h"
#include "ui_icons.h"
#include "ui_visual.h"
#include "wifi_radio.h"

namespace {

/* 城市选中项 / Wi-Fi 扫描结果的桥接 (在文件末尾实现) */
int current_city_index = 0;
int  wifi_scan_count();
String wifi_scan_ssid(int i);
int  wifi_scan_rssi(int i);
bool wifi_scan_open(int i);

enum class Page { Main, List, Settings, City, Wifi, Keyboard };

LGFX*   g_gfx = nullptr;
ui::Callbacks g_cb;

Page    g_page = Page::Main;
bool    g_dirty = true;
bool    g_mainPainted = false;   /* 主界面是否已整屏画过 (V1.0.7: 从别的页面切回才整屏清一次) */
bool    g_wifiPainted = false;   /* 网络页是否已整屏画过 (V1.0.9: 局部刷新状态区) */
bool    g_settingsPainted = false; /* 设置页是否已整屏画过 (V1.0.10: 局部刷新行, 不整页闪) */

/* V1.0.65: UI 侧**不再复制**一份电台表, 只存 main.cpp 那张的指针。
 *   原因: 列表从 12 个放宽到 30 个后, 两份拷贝会直接把内部堆峰值顶穿
 *   (判据 8 要求启动最低堆 > 30 KB, 24 KB 以下次数 = 0)。 */
const std::vector<RadioStation>* g_stationsP = nullptr;
static const std::vector<RadioStation>& g_stations() {
  static const std::vector<RadioStation> kEmpty;
  return g_stationsP ? *g_stationsP : kEmpty;
}
int     g_current = 0;
String  g_cityLabel = "自动定位";
bool    g_wifiOk = false;
String  g_ssid, g_ip;
int     g_wifiRssi = 0;          /* V1.0.9: WiFi 信号强度 (dBm) */
int     g_wifiLevel = 0;         /* V1.0.9: 4 格信号图标档位 0..4 */
bool    g_batValid = false;      /* V1.0.9: 电池状态缓存 */
int     g_batPct = -1;
bool    g_batCharging = false;
bool    g_batFull = false;
int     g_brightness = 100;      /* V1.0.9: 屏幕亮度百分比 */
uint8_t g_level = 0;

/* 时钟 (V1.0.19: NTP 对时后顶栏显示 HH:MM) */
bool     g_timeRequested = false;
bool     g_timeValid = false;
char     g_clock[8] = "--:--";
uint32_t g_clockMs = 0;
int     g_volume = AUDIO_DEFAULT_VOLUME;
int     g_sleepMin = 0;
bool    g_gpsFollow = false;
String  g_gpsStatus = "GPS 无数据";
bool    g_hlsOn = true;          /* V1.0.15: 设置页「HLS 播放」开关状态 */
audio::PlayerState g_playState = audio::PlayerState::Idle;
bool    g_paused = false;         /* V1.0.21: 用户主动暂停 (与"还没播"区分) */
String  g_message;
uint32_t g_messageUntil = 0;
String  g_loadingText;           /* 非空时状态行显示它 (V1.0.8: 城市切换联网加载反馈) */
int     g_pendingCity = -1;      /* 触摸选中的城市, 交给主循环联网加载 (V1.0.8) */

/* 列表滚动 */
int  g_listPage = 0;        /* 列表页: 当前页 (V1.0.65 翻页显示, 每页 9 行) */
int  g_cityScroll = 0;
int  g_wifiScroll = 0;

/* 城市/地区层级选择状态 (V1.0.10) */
int  g_cityPressIdx = -1;
int  g_cityDownX = 0;
int  g_cityDownY = 0;
int  g_cityScroll0 = 0;
bool g_cityDragging = false;
int  g_browseLevel = 1;          /* V1.0.12: 1=省份, 2=城市 (旧国家页已去掉) */
int  g_browseProv = -1;          /* 当前浏览的省份索引 */
int  g_cityPagerPressed = 0;     /* 翻页按钮按下: -1 上一页 / +1 下一页 */
bool g_cityBackPressed = false;  /* 城市页返回按钮按下 */
int  g_cityLastX = 0, g_cityLastY = 0;

/* 设置页点选状态 (V1.0.10: 按下高亮, 松手仍在同一行且位移<16px 才执行)
 * V1.0.64 设置页触摸修复:
 *   - 按下去抖: 连续 2 帧位移<=4px 或按下满 40ms 才锁定目标(修"首帧抖动落进下一行");
 *   - 行命中带上下各外扩 2px, 相邻带恰好相接, 行间 4px 空隙不再是死区;
 *   - 位移容差 20px 改为相对"稳定点(锚点)", 不再相对按下首帧;
 *   - 松手只要求相对锚点位移<20px, 不再要求松手坐标仍落在同一格;
 *   - 破坏性项(清除自建电台/重启到引导程序)二次确认;
 *   - 触摸坐标串口日志([TP] SET ...), 供标定取证。
 */
int  g_setPressIdx = -1;
bool g_setBackPressed = false;
int  g_setDownX = 0, g_setDownY = 0;
int  g_setLastX = 0, g_setLastY = 0;
int  g_setStableX = 0, g_setStableY = 0;    /* 去抖后的稳定坐标 */
int  g_setStableCnt = 0;                    /* 连续稳定帧计数 */
uint32_t g_setPressMs = 0;                  /* 按下时刻 */
int  g_setAnchorX = 0, g_setAnchorY = 0;    /* 位移容差基准(稳定点) */
bool g_setLocked = false;                   /* 目标是否已锁定 */
int  g_setConfirmIdx = -1;                  /* 待二次确认的行 (-1=无) */
uint32_t g_setConfirmMs = 0;                /* 二次确认窗口起点 */

/* 键盘 */
String g_pwd;
int    g_kbShift = 0;
String g_kbTargetSsid;
bool   g_kbLower = true;

/* 屏幕区域 (V1.0.18 主界面布局) */
/*
 * V1.0.21 主界面布局 (480x320, 深色 + 青蓝科技风):
 *   顶栏      y   0.. 31   主页图标 / 网络收音机 / 播放状态 / 时间 / WiFi / 电池
 *   主视觉    y  30..102   超大台号(40px) + 单位 + 状态图标 + 台名 + 协议徽标 + 上下台键
 *   频谱面板  y 104..158   面板 + 左 dBFS 刻度 + 下对数频率轴 (纹理 40,106,430x34)
 *   下半区    y 160..216   竖向动态音频条 (纹理 40,161,430x54) —— 整体音乐律动 (V1.0.54)
 *   信息行    y 220..256   WiFi 真实 RSSI(dBm) / 音量滑条 + -/+
 *   功能键    y 260..314   上一台 / 下一台 / 电台列表 / 播放暂停 / 设置
 */
const int kHeroPrevX = 16, kHeroPrevY = 34, kHeroBtnW = 64, kHeroBtnH = 32;
const int kHeroNextX = 400, kHeroNextY = 34;
const int kNameY = 40;
const int kTracePanelX = 8, kTracePanelY = 70, kTracePanelW = 464, kTracePanelH = 88;
/*
 * V1.0.25: 面板左边留一条 32px 的 dB 刻度槽 (8..40);
 * 折线与瀑布的纹理都从 x=40 起、同样 430 宽 -> 同一个频率落在同一列,
 * 两张图的频率轴严格对齐 (V1.0.24 折线 40..470 / 瀑布 9..471 是错开的)。
 */
const int kTraceX = 40, kTraceY = 72, kTraceW = 430, kTraceH = 68;
const int kDbRight = 37;                 /* dB 刻度右对齐到这一列 */
const int kAxisY = 140;
const int kFallX = 8, kFallY = 160, kFallW = 464, kFallH = 56;
const int kFallTexX = 40, kFallTexY = 161, kFallTexW = 430, kFallTexH = 54;
const int kInfoX = 8, kInfoY = 220, kInfoW = 464, kInfoH = 36;
const int kVolMinusX = 268, kVolPlusX = 430, kVolBtnY = 225, kVolBtnW = 26, kVolBtnH = 26;
const int kSliderX = 298, kSliderY = 234, kSliderW = 128, kSliderH = 8;
const int kBtnY = 260, kBtnH = 54, kBtnW = 89, kBtnGap = 4, kBtnX0 = 8;

void invalidate() { g_dirty = true; }

/* V1.0.13: 页面切换日志, 便于串口确认每次进入某页的来源 */
const char* page_name(Page p) {
  switch (p) {
    case Page::Main: return "Main";
    case Page::List: return "List";
    case Page::Settings: return "Settings";
    case Page::City: return "City";
    case Page::Wifi: return "Wifi";
    case Page::Keyboard: return "Keyboard";
  }
  return "?";
}
void goto_page(Page p) {
  if (g_page == p) return;
  LOG_PRINTF("[UI] -> page %d (%s)\n", (int)p, page_name(p));
  /* V1.0.64: 离开设置页时清掉触摸/二次确认状态, 避免下次进页残留提示 */
  if (g_page == Page::Settings) {
    g_setConfirmIdx = -1;
    g_setPressIdx = -1;
    g_setBackPressed = false;
  }
  g_page = p;
}

static bool touch_in(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* ---------------- 电池 / WiFi 状态图标 (V1.0.9, 借鉴 Pi-Star 终端 ui_render) ---------------- */
/* RSSI -> 4 格信号档位 */
int rssi_level(int rssi) {
  if (rssi >= -55) return 4;
  if (rssi >= -65) return 3;
  if (rssi >= -75) return 2;
  return 1;
}

/* 电池颜色: 绿 >50% / 橙 20..50% / 红 <=20% / 灰无数据 (与终端一致) */
uint16_t bat_color(bool valid, int pct) {
  if (!valid || pct < 0) return COLOR_TEXT_DIM;
  if (pct > 50) return COLOR_OK;
  if (pct > 20) return COLOR_WARN;
  return COLOR_ERR;
}

/* 24x24 电池图标: 抗锯齿外壳(圆角描边+正极凸起) + 实时电量条 */
void draw_bat_icon(int x, int y, int pct, uint16_t color) {
  uicon::draw(x + 12, y + 12, 24, IC_BATTERY, color);
  uicon::battery_fill(x, y, 24, pct, color);
}

/* 8x11 闪电标识: 充电/外接电源时画在电池图标与百分比之间 */
void draw_charge_bolt(int x, int y, uint16_t color) {
  g_gfx->fillTriangle(x + 7, y,     x + 0, y + 6, x + 4, y + 6, color);
  g_gfx->fillTriangle(x + 4, y + 5, x + 2, y + 11, x + 8, y + 4, color);
  g_gfx->fillTriangle(x + 4, y + 5, x + 8, y + 4, x + 5, y + 4, color);
}

/* 粗圆头斜线 (断网叉号用): 沿线段铺小圆, 两端自然是圆头 */
void stroke_round_line(int x0, int y0, int x1, int y1, int w, uint16_t c) {
  const int r = (w > 1) ? (w / 2) : 0;
  const int dx = abs(x1 - x0), dy = abs(y1 - y0);
  const int sx = (x0 < x1) ? 1 : -1, sy = (y0 < y1) ? 1 : -1;
  int err = dx - dy, x = x0, y = y0;
  for (;;) {
    if (r > 0) g_gfx->fillCircle(x, y, r, c);
    else g_gfx->fillRect(x, y, 1, 1, c);
    if (x == x1 && y == y1) break;
    const int e2 = err << 1;
    if (e2 > -dy) { err -= dy; x += sx; }
    if (e2 < dx)  { err += dx; y += sy; }
  }
}

/*
 * V1.0.34: WiFi 信号图标 —— 扇形 (同心弧) 样式, 取代原来的 4 格方柱
 *   扇心在 (cx, bottom), 弧从 45° 张到 135° 向上张开 (经典 WiFi 扇形);
 *   档位 1..4 -> 扇心圆点 + 前 N 条弧; 未点亮的弧用暗色描出轮廓;
 *   断网时叠红色粗叉。
 *   弧线用 12 段折线 + 圆头粗线逼近, 边缘平滑无锯齿感。
 */
void draw_wifi_icon(int cx, int bottom, int size, int level, bool connected) {
  /* V1.0.62: 线宽改 size/7 —— 图标放大后弧线不再互相粘连 (size/5 在 size>=15 时会到 3px)
     size=11/14 (旧) 与 size=18 (新) 的线宽都是 2px -> 既有实例的观感不变 */
  int th = size / 7;
  if (th < 2) th = 2;
  const int segs = 12;
  static const float kRad[3] = { 0.40f, 0.66f, 0.92f };
  const float kPi = 3.14159265f;

  /* 扇心圆点 */
  const int dotR = th / 2 + 1;
  g_gfx->fillCircle(cx, bottom, dotR, connected ? COLOR_ACCENT : COLOR_LINE);

  for (int k = 0; k < 3; ++k) {
    const bool on = connected && (k < level - 1);
    const uint16_t c = on ? COLOR_ACCENT : COLOR_LINE;
    const float rad = kRad[k] * (float)size;
    float px = 0.0f, py = 0.0f;
    for (int s = 0; s <= segs; ++s) {
      const float ang = (45.0f + 90.0f * (float)s / (float)segs) * kPi / 180.0f;
      const float nx = (float)cx + rad * cosf(ang);
      const float ny = (float)bottom - rad * sinf(ang);
      if (s > 0) stroke_round_line((int)px, (int)py, (int)nx, (int)ny, th, c);
      px = nx;
      py = ny;
    }
  }

  if (!connected) {
    const int w = size / 2;
    stroke_round_line(cx - w, bottom - size, cx + w, bottom, 2, COLOR_ERR);
    stroke_round_line(cx - w, bottom, cx + w, bottom - size, 2, COLOR_ERR);
  }
}

/* ---------------- 基础绘制 ---------------- */
void draw_header(const char* title, const char* right) {
  g_gfx->fillRect(0, 0, SCREEN_WIDTH, UI_HEADER_H, COLOR_PANEL2);
  /* V1.0.49: 分隔线 = 1px 青蓝主线 + 下方 1px 暗描边 (有厚度, 不刺眼) */
  g_gfx->fillRect(0, UI_HEADER_H - 2, SCREEN_WIDTH, 1, COLOR_SEP_HI);
  g_gfx->fillRect(0, UI_HEADER_H - 1, SCREEN_WIDTH, 1, COLOR_SEP_LO);
  uifont::draw(*g_gfx, 8, 5, title, COLOR_TEXT, COLOR_PANEL2, 16);
  if (right && *right) {
    int w = uifont::width(right, 16);
    uifont::draw(*g_gfx, SCREEN_WIDTH - w - 8, 5, right, COLOR_TEXT_DIM, COLOR_PANEL2, 16);
  }
}

/* ---------------- V1.0.23 图标与按钮质感 ---------------- */
/*
 * 图标不再是手拼的细线框, 而是 tools/gen_icons.py 生成的 32x32 抗锯齿位图
 * (8-bit alpha), 由 uicon::draw() 读回真实底色后按 alpha 混合上屏:
 *   - 边缘平滑, 形状敦实, 不再有 1px 细线的廉价感;
 *   - 压在渐变按钮上也不会出现"底色补丁" (和文字抗锯齿同一套路)。
 */
void icon_prev(int cx, int cy, int s, uint16_t c)    { uicon::draw(cx, cy, s, IC_PREV, c); }
void icon_next(int cx, int cy, int s, uint16_t c)    { uicon::draw(cx, cy, s, IC_NEXT, c); }
void icon_list(int cx, int cy, int s, uint16_t c)    { uicon::draw(cx, cy, s, IC_LIST, c); }
void icon_play(int cx, int cy, int s, uint16_t c)    { uicon::draw(cx, cy, s, IC_PLAY, c); }
void icon_pause(int cx, int cy, int s, uint16_t c)   { uicon::draw(cx, cy, s, IC_PAUSE, c); }
void icon_speaker(int cx, int cy, int s, uint16_t c) { uicon::draw(cx, cy, s, IC_SPEAKER, c); }
void icon_gear(int cx, int cy, int s, uint16_t c)    { uicon::draw(cx, cy, s, IC_GEAR, c); }

/* RGB565 线性插值 (按钮渐变用) */
uint16_t lerp565(uint16_t a, uint16_t b, uint8_t t) {
  const int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
  const int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
  const int r  = ar + ((br - ar) * t) / 255;
  const int g  = ag + ((bg - ag) * t) / 255;
  const int bl = ab + ((bb - ab) * t) / 255;
  return (uint16_t)(((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (bl & 0x1F));
}

/*
 * 圆角矩形垂直渐变 (逐行画, 上下两行按圆角内缩)。
 * 面板是 RGB565 直写、没有 alpha 通道, 所以"半透明/微光"这类效果
 * 只能靠调暗常量实现, 这里用真实的逐行渐变 + 1px 暗描边来表达质感。
 */
void fill_round_grad(int x, int y, int w, int h, int r, uint16_t cTop, uint16_t cBot) {
  if (r < 0) r = 0;
  if (r * 2 > h) r = h / 2;
  if (r * 2 > w) r = w / 2;
  for (int i = 0; i < h; ++i) {
    int inset = 0;
    const int d = (i < r) ? (r - i - 1) : ((i >= h - r) ? (i - (h - r)) : -1);
    if (d >= 0) {
      int dd = r * r - d * d;
      if (dd < 0) dd = 0;
      inset = r - (int)sqrtf((float)dd);
    }
    const int seg = w - inset * 2;
    if (seg <= 0) continue;
    const int t = (h > 1) ? (i * 255 / (h - 1)) : 0;
    g_gfx->fillRect(x + inset, y + i, seg, 1, lerp565(cTop, cBot, (uint8_t)t));
  }
}

/* 2px 加粗圆角边框 (双线描边): 用户反馈原来的框线太细 */
void draw_frame(int x, int y, int w, int h, int r, uint16_t c) {
  g_gfx->drawRoundRect(x, y, w, h, r, c);
  g_gfx->drawRoundRect(x + 1, y + 1, w - 2, h - 2, (r > 2) ? r - 1 : 1, c);
}

/*
 * V1.0.21 底部功能键: 图标缩小、文字保持 16px 清晰; 播放键用实心青色块突出。
 */
void draw_action_bar() {
  /* V1.0.49: 功能键区与上方信息区之间的 1px 细青蓝分隔线 (只有这一处) */
  g_gfx->fillRect(0, kBtnY - 2, SCREEN_WIDTH, 1, COLOR_SEP_HI);
  bool playing = (g_playState == audio::PlayerState::Playing) && !g_paused;
  const char* labels[5] = { "上一台", "下一台", "电台列表", playing ? "暂停播放" : "开始播放", "设置" };
  for (int i = 0; i < 5; ++i) {
    const int x = kBtnX0 + i * (kBtnW + kBtnGap);
    const bool primary = (i == 3);
    /*
     * 常规按钮: #101B2D -> #0A111E 微渐变底 + 1px #1E3A5F 暗描边 (不再有刺眼亮边);
     * 播放键:   #00C6FF -> #0072FF 青蓝渐变, 不加外框, 内部图标/文字用深色 #06101F。
     */
    fill_round_grad(x, kBtnY, kBtnW, kBtnH, 11,
                    primary ? COLOR_BTN_PRI_TOP : COLOR_BTN_TOP,
                    primary ? COLOR_BTN_PRI_BOT : COLOR_BTN_BOT);
    if (!primary) {
      g_gfx->drawRoundRect(x, kBtnY, kBtnW - 1, kBtnH - 1, 11, COLOR_BTN_EDGE);
    }
    const uint16_t ic = primary ? COLOR_BTN_PRI_FG : COLOR_TEXT;
    const int cx = x + kBtnW / 2;
    const int iy = kBtnY + 18;          /* 图标中心: 24px 图标 = 按钮高的 44% */
    switch (i) {
      case 0: icon_prev(cx, iy, 24, ic); break;
      case 1: icon_next(cx, iy, 24, ic); break;
      case 2: icon_list(cx, iy, 24, ic); break;
      case 3: if (playing) icon_pause(cx, iy, 24, ic); else icon_play(cx, iy, 24, ic); break;
      case 4: icon_gear(cx, iy, 24, ic); break;
    }
    int tw = uifont::width(labels[i], 16);
    /* 文字抗锯齿会读取真实底色, 所以压在渐变上也是无缝的 */
    uifont::draw(*g_gfx, x + (kBtnW - tw) / 2, kBtnY + 32, labels[i], ic, COLOR_BG, 16);
  }
}

/*
 * 按 **UTF-8 字符边界** 把文本截短 (V1.0.26 修)。
 *
 * 原来直接按字节切 (String::remove(length()-1)): 中文是 3 字节, 切到最后会把
 * 一个汉字劈成半个 —— ui_font 的 utf8_next 遇到非法续字节会返回 U+FFFD 替换字符,
 * 台名/列表尾部就会多一个乱码占位 (U+FFFD 的字宽还不一样, 排版跟着歪)。
 * 现在退到下一个字符起始字节 (0b10xxxxxx 之前) 再切, 保证不劈字。
 */
String cut_utf8(const String& s, int maxw, uint8_t size) {
  String out = s;
  while (out.length() > 0 && uifont::width(out.c_str(), size) > maxw) {
    int cut = out.length() - 1;
    while (cut > 0 && ((uint8_t)out[cut] & 0xC0) == 0x80) cut--;   /* 退到字符起始字节 */
    out.remove(cut);
  }
  return out;
}

/* 截断文本到最大宽度 */
String clip(const String& s, int maxw, uint8_t size) {
  if (uifont::width(s.c_str(), size) <= maxw) return s;
  return cut_utf8(s, maxw, size);
}

/*
 * 主界面顶栏 (V1.0.9):
 *   左: 标题; 右 (从右到左): 电池百分比 + 电池图标 + 充电闪电, WiFi 4 格信号图标,
 *   中间右对齐显示当前城市标签 (按剩余宽度裁剪, 不与标题/图标重叠)。
 */
/*
 * 顶栏 (V1.0.18): 品牌图标 / 标题 / 城市 / HLS 徽标 / WiFi 状态 / 电池
 */
/*
 * V1.0.21 播放状态分类 (顶栏文案 + 主视觉状态图标共用)。
 * 用户要求区分: 正常播放 / 缓冲中 / 网络断开 / 暂停播放,
 * 这里额外区分 重连中 / 无法播放 / 待播放, 共用同一套配色。
 */
enum class PlayKind { Ready, Playing, Buffering, Reconnect, Paused, Broken, Fail };

PlayKind play_kind() {
  if (!g_wifiOk) return PlayKind::Broken;          /* 没连上 Wi-Fi -> 网络断开 */
  if (g_loadingText.length()) return PlayKind::Buffering;
  switch (g_playState) {
    case audio::PlayerState::Playing:      return PlayKind::Playing;
    case audio::PlayerState::Connecting:   return PlayKind::Buffering;
    case audio::PlayerState::Reconnecting: return PlayKind::Reconnect;
    case audio::PlayerState::Error:        return PlayKind::Fail;
    default:                                return g_paused ? PlayKind::Paused : PlayKind::Ready;
  }
}

/* 播放状态短文案 (顶栏用) */
const char* play_status_text() {
  switch (play_kind()) {
    case PlayKind::Playing:   return "播放中";
    case PlayKind::Buffering: return "缓冲中";
    case PlayKind::Reconnect: return "重连中";
    case PlayKind::Paused:    return "已暂停";
    case PlayKind::Broken:    return "网络断开";
    case PlayKind::Fail:      return "无法播放";
    default:                  return "待播放";
  }
}

uint16_t play_status_color() {
  switch (play_kind()) {
    case PlayKind::Playing:   return COLOR_ACCENT;    /* 青 = 正常播放 */
    case PlayKind::Buffering: return COLOR_AMBER;     /* 琥珀 = 缓冲中 */
    case PlayKind::Reconnect: return COLOR_AMBER;
    case PlayKind::Broken:    return COLOR_ERR;       /* 红 = 网络断开 */
    case PlayKind::Fail:      return COLOR_ERR;
    case PlayKind::Paused:    return COLOR_TEXT_DIM;  /* 灰 = 已暂停 */
    default:                  return COLOR_TEXT_DIM;
  }
}

/*
 * V1.0.21 主视觉里的播放状态图标: 颜色 + 形状双重区分
 *   播放中 = 实心三角(青) / 缓冲中 = 圆环(琥珀) / 网络断开 = 感叹号(红)
 *   已暂停 = 双竖条(灰) / 待播放 = 暗三角(灰)
 */
void draw_status_chip(int x, int y, int size) {
  const uint16_t c = play_status_color();
  g_gfx->fillRoundRect(x, y, size, size, 6, COLOR_PANEL2);
  /* V1.0.49: 小控件统一 1px 描边 (与大容器的 2px 描边区分开) */
  g_gfx->drawRoundRect(x, y, size - 1, size - 1, 6, c);
  const int cx = x + size / 2, cy = y + size / 2;
  switch (play_kind()) {
    case PlayKind::Playing:   uicon::draw(cx, cy, 14, IC_PLAY, c); break;
    case PlayKind::Buffering:
    case PlayKind::Reconnect: uicon::draw(cx, cy, 14, IC_BUFFER, c); break;
    case PlayKind::Broken:
    case PlayKind::Fail:      uicon::draw(cx, cy, 14, IC_ALERT, c); break;
    case PlayKind::Paused:    uicon::draw(cx, cy, 14, IC_PAUSE, c); break;
    default:                  uicon::draw(cx, cy, 14, IC_PLAY, COLOR_TEXT_DIM); break;
  }
}

/* 顶栏时间 (NTP 对时后显示 HH:MM, 未对时显示 --:--) */
void draw_clock() {
  int cw = uifont::width(g_clock, 20);
  int x = 248 - cw / 2;
  g_gfx->fillRect(x - 6, 3, cw + 12, 26, COLOR_PANEL2);
  uifont::draw(*g_gfx, x, 5, g_clock, g_timeValid ? COLOR_TEXT : COLOR_TEXT_DIM,
               COLOR_PANEL2, 20);
}

/*
 * 顶栏 (V1.0.19): 主页图标 / 网络收音机 / 播放状态 / 时间 / WiFi / 电池
 */
void draw_main_header() {
  g_gfx->fillRect(0, 0, SCREEN_WIDTH, UI_HEADER_H, COLOR_PANEL2);
  /* V1.0.49: 与其他页顶栏同一条分隔线 (1px 青蓝主线 + 1px 暗描边) */
  g_gfx->fillRect(0, UI_HEADER_H - 2, SCREEN_WIDTH, 1, COLOR_SEP_HI);
  g_gfx->fillRect(0, UI_HEADER_H - 1, SCREEN_WIDTH, 1, COLOR_SEP_LO);

  /* 主页图标: 圆角方块 + 抗锯齿房子 (底色做负形, 无拼接缝) */
  g_gfx->fillRoundRect(8, 4, 30, 24, 7, COLOR_ACCENT2);
  uicon::draw(23, 16, 16, IC_HOME, COLOR_BG);

  /* 标题 */
  uifont::draw(*g_gfx, 46, 8, "网络收音机", COLOR_TEXT, COLOR_PANEL2, 16);

  /* 播放状态点 + 短文案 */
  const char* stt = play_status_text();
  int stw = uifont::width(stt, 16);
  (void)stw;
  g_gfx->fillCircle(140, 16, 4, play_status_color());
  uifont::draw(*g_gfx, 148, 8, stt, play_status_color(), COLOR_PANEL2, 16);

  /* 时间 */
  draw_clock();

  /* WiFi 信号图标 (只保留图标, 去掉「已连接」文字) */
  /* V1.0.62: size 11 -> 18。旧值下三条弧的半径只有 4.4 / 7.3 / 10.1 px, 弧间距 2.9px
     而线宽已是 2px -> 弧线几乎连在一起 (用户 2026-12-23 实机反馈)。
     新值: 半径 7.2 / 11.9 / 16.6 px, 弧间距 4.7px, 线宽仍 2px -> 弧线清晰分开。
     位置不变 (扇心仍在 351,25), 扇形上沿 y=25-16.6=8.4 (顶栏高 32px),
     横向 351±16.6 = 334..368 (时钟右沿 ~276, 分隔线 ~408) -> 不与任何元素重叠。 */
  draw_wifi_icon(351, 25, 18, g_wifiLevel, g_wifiOk);

  /* 电池 (百分比右对齐, 图标位置随位数变化) */
  int rx = SCREEN_WIDTH - 6;
  char bt[12];
  if (g_batValid && g_batPct >= 0) snprintf(bt, sizeof(bt), "%d%%", g_batPct);
  else strcpy(bt, "--");
  int tw = uifont::width(bt, 16);
  int tx = rx - tw;
  uint16_t bc = bat_color(g_batValid, g_batPct);
  bool chg = g_batValid && g_batCharging;
  int iconX = tx - (chg ? 16 : 6) - 26;

  /*
   * 顶栏分隔线: **跟着电池图标走**, 恒定留 10px 间距。
   * (V1.0.25 实机: 这根线原来写死在 x=404。顶栏右端是"图标+闪电+百分比"
   *  右对齐, 电池图标位置会随电量位数移动 —— 97% 充电时图标占 397..420,
   *  写死的 404 正好插进电池空腔, 而且线比电池高 3px 低 2px, 于是从电池
   *  上下各冒出一截 —— 这就是实机看到的"电量图标上竖着一根线"。
   *  位图本身是干净的, 不用重跑 gen_icons.py。)
   */
  const int sepX = iconX - 10;
  if (sepX > 372) g_gfx->fillRect(sepX, 7, 1, 18, COLOR_LINE);

  uifont::draw(*g_gfx, tx, 8, bt, bc, COLOR_PANEL2, 16);
  draw_bat_icon(iconX, 4, (g_batValid && g_batPct >= 0) ? g_batPct : -1, bc);
  if (chg) draw_charge_bolt(iconX + 26, 9, COLOR_WARN);
}

/* ---------------- V1.0.18 主界面局部绘制 ---------------- */
/*
 * 主界面不再整屏清屏: 每个会变化的小块各自清自己的背景区域后再画,
 * 肉眼不会看到整屏闪一下。
 */

/*
 * 主视觉 (V1.0.19): 超大频率 (40px) + 单位 + 台名 + 协议徽标 + 上下台浮动键。
 * 频谱折线在 (kTraceX, kTraceY) 由 ui_visual 模块单独绘制, 这里不碰。
 */
void draw_main_hero() {
  const RadioStation* st = (g_current >= 0 && g_current < (int)g_stations().size())
      ? &g_stations()[g_current] : nullptr;

  /*
   * V1.0.26 修 (实机: 切换台后台名与 HLS/MP3 徽标框重叠):
   * 主视觉带整条清一次。
   *   - uifont::draw 只按 alpha 混字形像素, **不铺背景矩形** -> 上一台的台名残影留在屏上;
   *   - 徽标框 (fillRoundRect) 与状态 chip 只盖**新位置**, 旧位置的框和框里的
   *     "HLS/MP3" 字都留着;
   *   - 台名宽度一变, 整行 (台名+徽标+chip) 跟着平移, 新旧徽标框错开不到 62px
   *     就正好叠在一起 -> 用户看到"HLS 和 MP3 的框重叠"。
   * 顶栏底边在 y=30..31, 频谱面板从 y=70 开始, 这里清 32..67 不越界;
   * "上一台/下一台"是实心渐变按钮, 后面照旧重画, 会自己盖回来。
   */
  g_gfx->fillRect(0, 32, SCREEN_WIDTH, 36, COLOR_BG);

  /* 上一台 / 下一台 浮动按钮 */
  fill_round_grad(kHeroPrevX, kHeroPrevY, kHeroBtnW, kHeroBtnH, 10, COLOR_BTN_TOP, COLOR_BTN_BOT);
  g_gfx->drawRoundRect(kHeroPrevX, kHeroPrevY, kHeroBtnW - 1, kHeroBtnH - 1, 10, COLOR_BTN_EDGE);
  icon_prev(kHeroPrevX + kHeroBtnW / 2, kHeroPrevY + kHeroBtnH / 2, 20, COLOR_ACCENT);
  fill_round_grad(kHeroNextX, kHeroNextY, kHeroBtnW, kHeroBtnH, 10, COLOR_BTN_TOP, COLOR_BTN_BOT);
  g_gfx->drawRoundRect(kHeroNextX, kHeroNextY, kHeroBtnW - 1, kHeroBtnH - 1, 10, COLOR_BTN_EDGE);
  icon_next(kHeroNextX + kHeroBtnW / 2, kHeroNextY + kHeroBtnH / 2, 20, COLOR_ACCENT);

  /*
   * V1.0.24: **只保留一行** —— 台名 (+ 真实频率小字) + 协议徽标 + 状态图标。
   * 用户原话「只显示一行电台名称, 01 频道这种不要显示了」:
   *   原来占一整行的大号台号/频道整个删掉, 省下的高度全给下方频谱
   *   (波形区 34px -> 68px, 底边固定 140), 曲线不再常年顶格。
   */
  String name = st ? st->name : String("正在载入电台目录");
  const bool hasFreq = (st && st->freq >= 870 && st->freq <= 1080);
  const char* badge = "NET";
  if (hasFreq) badge = "FM";
  else if (st && st->hlsUrl.length()) badge = "HLS";
  else if (st && st->url.length()) badge = "MP3";

  /* 真实 FM 频率: 16px 小字紧跟台名 (同一行), 不再单独占一行 */
  char freqBuf[16];
  const char* freqTxt = nullptr;
  if (hasFreq) {
    snprintf(freqBuf, sizeof(freqBuf), " %d.%dMHz", st->freq / 10, st->freq % 10);
    freqTxt = freqBuf;
  }

  const int bw = 62, bgap = 12, chipW = 22, chipGap = 12;
  /*
   * 台名可用宽度: 名义上限 354 (480 - 20 边距 - 62 徽标 - 12 - 22 chip - 12),
   * 但左右两侧"上一台/下一台"浮动按钮占 16..80 / 400..464, 中间只剩 320px,
   * 徽标+状态图标又占 108px -> 实际收窄到 212, 否则长台名会被画到按钮下面。
   */
  const int kNameMax = 212;
  const int freqW = freqTxt ? uifont::width(freqTxt, 16) : 0;
  const int nameBudget = kNameMax - freqW;
  uint8_t nsz = 20;
  if (uifont::width(name.c_str(), 20) > nameBudget) nsz = 16;
  String nm = name;
  if (uifont::width(nm.c_str(), nsz) > nameBudget) {
    const char* tail = "...";
    const int tw = uifont::width(tail, nsz);
    /* 按 UTF-8 字符边界截, 不劈开汉字 (否则尾部会出现替换字符乱码) */
    String cut = cut_utf8(name, nameBudget - tw, nsz);
    nm = cut + tail;
  }
  const int nw = uifont::width(nm.c_str(), nsz);
  const int total = nw + freqW + bgap + bw + chipGap + chipW;
  const int nx = (SCREEN_WIDTH - total) / 2;

  /*
   * V1.0.24: 垂直对齐一律按**墨迹盒**算, 不能拿标称字号当行高。
   *   uifont::height() 返回的是标称字号 (16/20/28), 而墨迹还会往下溢出
   *   (yoff > 0), 之前"HLS"就是这样压在徽标框底线上 (用户实机反馈)。
   *   徽标框 kNameY-2 .. kNameY+23, 中心 bcy:
   *     台名 20px 汉字 -> 画 y = kNameY-4;  16px 汉字 -> kNameY-1
   *     徽标 16px 大写 -> 画 y = kNameY
   *     频率小字 -> 与台名共用基线
   */
  const int bfY = kNameY - 2, bfH = 26;
  const int bcy = bfY + bfH / 2;
  int nyo = (nsz >= 20) ? 5 : 3;
  int nih = (nsz >= 20) ? 20 : 17;
  uifont::ink_metrics(nsz, 0x5C71 /* '山' */, &nyo, &nih);      /* 汉字做参照 */
  const int nameTextY = bcy - nyo - (nih + 1) / 2;
  int fyo = 5, fih = 12;
  uifont::ink_metrics(16, '0', &fyo, &fih);
  const int freqTextY = nameTextY + nyo + nih - fyo - fih;       /* 与台名同基线 */
  int byo = 5, bih = 12;
  uifont::ink_metrics(16, 'H', &byo, &bih);
  const int badgeTextY = bcy - byo - (bih + 1) / 2;

  uifont::draw(*g_gfx, nx, nameTextY, nm.c_str(), COLOR_TEXT, COLOR_BG, nsz);
  if (freqTxt) {
    uifont::draw(*g_gfx, nx + nw, freqTextY, freqTxt, COLOR_TEXT_DIM, COLOR_BG, 16);
  }
  const int bx = nx + nw + freqW + bgap;
  g_gfx->fillRoundRect(bx, bfY, bw, bfH, 8, COLOR_PANEL);
  draw_frame(bx, bfY, bw, bfH, 8, COLOR_ACCENT);
  const int bw2 = uifont::width(badge, 16);
  uifont::draw(*g_gfx, bx + (bw - bw2) / 2, badgeTextY, badge, COLOR_ACCENT, COLOR_PANEL, 16);
  draw_status_chip(bx + bw + chipGap, kNameY - 1, chipW);
}

/*
 * 频谱面板 (V1.0.21): 外框 + 左侧音频幅度刻度 (dBFS) + 底部真实频率对数轴。
 * 曲线由 ui_visual 用真实音频 FFT 软件画进 PSRAM 缓冲后整块推上来。
 */
void draw_trace_panel() {
  g_gfx->fillRoundRect(kTracePanelX, kTracePanelY, kTracePanelW, kTracePanelH, 10, COLOR_PANEL);
  draw_frame(kTracePanelX, kTracePanelY, kTracePanelW, kTracePanelH, 10, COLOR_LINE);

  /*
   * 纵轴: 音频幅度 (dBFS)。四级刻度 0 / -20 / -40 / -60,
   * 位置与 ui_visual 里的横网格线共用 scopemap::height_level, 标签与网格永远对齐。
   *
   * V1.0.29b: 换成真实 dBFS 刻度 (SPEC_DB_MIN -80 / DB_MAX 0), 刻度间隔回到
   * 标准的 20 dB。标签与网格线一一对应; 但 68px 高的框里塞 4 个 16px 字会挤,
   * 所以最后一条 (-60) 会被"挨太近就跳过"规则吃掉 —— 屏幕上留下的是
   * **0 / -20 / -40** 三个标签 + 四条网格线, 正好是用户要的那三个刻度。
   */
  const int dbLevels[4] = { 0, -20, -40, -60 };
  int lastLabelY = -100;
  for (int i = 0; i < 4; ++i) {
    const float lvl = scopemap::height_level((float)dbLevels[i]);
    const int tickY = kTraceY + (int)((1.0f - lvl) * (float)(kTraceH - 1) + 0.5f);
    int ty = tickY - 10;                         /* 16px 字, 视觉对齐刻度线 */
    if (ty < kTraceY) ty = kTraceY;             /* 不越过绘图区上沿 */
    if (ty > kTraceY + kTraceH - 16) ty = kTraceY + kTraceH - 16;
    if (ty - lastLabelY < 15) continue;         /* 与上一个标签挨太近 -> 不画 */
    lastLabelY = ty;
    char b[8];
    snprintf(b, sizeof(b), "%d", dbLevels[i]);
    const int tw = uifont::width(b, 16);
    uifont::draw(*g_gfx, kDbRight - tw, ty, b, COLOR_TEXT_DIM, COLOR_PANEL, 16);
  }

  /*
   * 横轴: 分段对数刻度 100Hz / 1k / 3k / 10k / 20k
   * (3kHz 是低频区 60% 的分界拐点, 与 ui_visual 里的竖网格线一一对应)。
   *
   * V1.0.29 对称模式 (SPEC_SYMMETRIC=1): 中点 = 100Hz, 左右两侧镜像展开,
   * 标签成对出现 —— 位置严格用同一套 freq_pos, 所以左右不会错位,
   * 也不会压到竖网格线上 (标签在绘图区下面的轴行里)。
   */
  const char* axis[5] = { "100Hz", "1k", "3k", "10k", "20k" };
  const float hz[5] = { 100.0f, 1000.0f, 3000.0f, 10000.0f, 20000.0f };
  const float cxf = (float)(kTraceW - 1) * 0.5f;

  /*
   * V1.0.29b: 频率标签**去碰撞**。
   *
   * 对称模式下最外缘的 "20k" 与 "10k" 只隔 31px, 而 16px 字宽就有 27px
   * -> 两者必然压字 (用户实机反馈: 底部频率标注左右错位/压线)。
   *
   * 做法: **从外往里挑** (i = 4,3,2,1,0), 先把最外侧的 "20k" 摆好,
   * 后面凡是横向范围和已摆好的标签相交的, 整条跳过 —— 于是 "10k" 让位。
   * 最终轴上留下: 20k / 3k / 1k / 100Hz / 1k / 3k / 20k (严格左右对称,
   * 最外缘有标签, 中间不压字)。
   * 普通对数模式下五个标签本来就不打架, 结果与原来完全一致。
   */
  const int kMaxAxisLbl = 10;
  int         lx[kMaxAxisLbl], lw[kMaxAxisLbl];
  const char* ls[kMaxAxisLbl];
  int         nl = 0;
  for (int ri = 0; ri < 5; ++ri) {
    const int i = 4 - ri;                            /* 外 -> 内 */
    const float pos = scopemap::freq_pos(hz[i]);
    const int tw = uifont::width(axis[i], 16);
    int px[2];
    int np = 1;
    if (SPEC_SYMMETRIC) {
      px[0] = kTraceX + (int)(cxf * (1.0f - pos) + 0.5f);
      px[1] = kTraceX + (int)(cxf * (1.0f + pos) + 0.5f);
      np = (pos < 0.01f) ? 1 : 2;               /* 中点那条只画一次 */
    } else {
      px[0] = kTraceX + (int)(pos * (float)(kTraceW - 1) + 0.5f);
    }
    for (int s = 0; s < np; ++s) {
      int tx = px[s] - tw / 2;
      if (SPEC_SYMMETRIC) {
        if (s == 0 && px[s] <= kTraceX + 2) tx = kTraceX;                       /* 左端左对齐 */
        if (s == 1 && px[s] >= kTraceX + kTraceW - 3) tx = kTraceX + kTraceW - tw; /* 右端右对齐 */
      } else {
        if (i == 0) tx = px[s];                        /* 左端左对齐 */
        if (i == 4) tx = px[s] - tw;                   /* 右端右对齐 */
      }
      if (tx < kTracePanelX + 4) tx = kTracePanelX + 4;
      if (tx + tw > kTracePanelX + kTracePanelW - 4) tx = kTracePanelX + kTracePanelW - 4 - tw;
      bool hit = false;
      for (int k = 0; k < nl; ++k) {
        if (tx < lx[k] + lw[k] && lx[k] < tx + tw) { hit = true; break; }
      }
      if (hit) continue;                              /* 压住别的标签 -> 让位 */
      lx[nl] = tx; lw[nl] = tw; ls[nl] = axis[i]; ++nl;
    }
  }
  for (int k = 0; k < nl; ++k) {
    uifont::draw(*g_gfx, lx[k], kAxisY, ls[k], COLOR_SDR_AXIS, COLOR_PANEL, 16);
  }
}

/* 信息行 (V1.0.21): Wi-Fi 真实 RSSI(dBm) / 音量滑条 + -/+ */
void draw_main_info() {
  g_gfx->fillRoundRect(kInfoX, kInfoY, kInfoW, kInfoH, 10, COLOR_PANEL);
  draw_frame(kInfoX, kInfoY, kInfoW, kInfoH, 10, COLOR_LINE);

  /* Wi-Fi 信号: 4 格图标 + 真实 RSSI 数值 (dBm), 不用推算出来的假百分比 */
  draw_wifi_icon(kInfoX + 27, kInfoY + 26, 14, g_wifiLevel, g_wifiOk);
  char s1[24];
  if (g_wifiOk) snprintf(s1, sizeof(s1), "信号 %d dBm", g_wifiRssi);
  else          snprintf(s1, sizeof(s1), "信号 -- dBm");
  uifont::draw(*g_gfx, kInfoX + 48, kInfoY + 10, s1,
               g_wifiOk ? COLOR_TEXT : COLOR_TEXT_DIM, COLOR_PANEL, 16);

  g_gfx->fillRect(172, kInfoY + 6, 1, kInfoH - 12, COLOR_LINE);

  /* 音量: 图标 + 文案数值 (同一行), 加减按钮在滑条横线的两端 */
  icon_speaker(kInfoX + 182, kInfoY + 18, 16, COLOR_ACCENT);
  char s3[16];
  snprintf(s3, sizeof(s3), "音量 %d", g_volume);
  uifont::draw(*g_gfx, kInfoX + 200, kInfoY + 10, s3, COLOR_TEXT, COLOR_PANEL, 16);

  g_gfx->fillRoundRect(kSliderX, kSliderY, kSliderW, kSliderH, 4, COLOR_PANEL2);
  int fw = kSliderW * g_volume / 100;
  if (fw > 0) g_gfx->fillRoundRect(kSliderX, kSliderY, fw, kSliderH, 4, COLOR_ACCENT);

  /* 音量 - / + : 深色圆角按钮 + 抗锯齿图标 (加粗圆润, 触控引导更清楚) */
  g_gfx->fillRoundRect(kVolMinusX, kVolBtnY, kVolBtnW, kVolBtnH, 9, COLOR_PANEL2);
  g_gfx->drawRoundRect(kVolMinusX, kVolBtnY, kVolBtnW - 1, kVolBtnH - 1, 9, COLOR_BTN_EDGE);
  uicon::draw(kVolMinusX + kVolBtnW / 2, kVolBtnY + kVolBtnH / 2, 14, IC_MINUS, COLOR_TEXT);
  g_gfx->fillRoundRect(kVolPlusX, kVolBtnY, kVolBtnW, kVolBtnH, 9, COLOR_PANEL2);
  g_gfx->drawRoundRect(kVolPlusX, kVolBtnY, kVolBtnW - 1, kVolBtnH - 1, 9, COLOR_BTN_EDGE);
  uicon::draw(kVolPlusX + kVolBtnW / 2, kVolBtnY + kVolBtnH / 2, 14, IC_PLUS, COLOR_TEXT);
}

/* 提示条 (V1.0.18): 浮在信息行上方, 过期后只重画信息行 */
void draw_toast() {
  if (g_message.length() && millis() < g_messageUntil) {
    String shown = clip(g_message, 380, 16);
    int w = uifont::width(shown.c_str(), 16);
    int x = (SCREEN_WIDTH - w - 20) / 2;
    g_gfx->fillRoundRect(x, kInfoY + 6, w + 20, 30, 8, COLOR_PANEL2);
    g_gfx->drawRoundRect(x, kInfoY + 6, w + 20, 30, 8, COLOR_AMBER);
    uifont::draw(*g_gfx, x + 10, kInfoY + 13, shown.c_str(), COLOR_AMBER, COLOR_PANEL2, 16);
  }
}

/* 提示条压住了信息行: 清掉后把信息行补回来 */
void redraw_toast_area() {
  draw_main_info();
  draw_toast();
}

/* ---------------- 主界面 ---------------- */
/*
 * full = true  : 首次进入/从别的页面切回主界面, 整屏清一次再全画;
 * full = false : 主界面内部刷新, 全部按区域局部清 + 局部画 (V1.0.7, 不再闪屏)。
 */
void draw_main(bool full) {
  if (full) g_gfx->fillScreen(COLOR_BG);

  draw_main_header();     /* 主页图标 / 标题 / 状态 / 时间 / WiFi / 电池 */
  draw_main_hero();       /* 超大频率 / 单位 / 台名 / 协议徽标 / 上下台浮动键 */
  draw_trace_panel();     /* 频谱面板 + dB 刻度 + 频率轴刻度 */
  draw_main_info();       /* 信号强度% / 音量 */
  draw_action_bar();      /* 上一台 / 下一台 / 列表 / 播放暂停 / 设置 */

  /* 下半区边框 (纹理比框小 1px, 边框不会被纹理盖住) */
  g_gfx->fillRect(kFallX, kFallY, kFallW, kFallH, COLOR_BG);
  g_gfx->drawRect(kFallX, kFallY, kFallW - 1, kFallH - 1, COLOR_LINE);

  /*
   * 刻度槽与绘图区的分隔线: 左边 32px 是 dB 刻度, 右边是折线/动态条。
   * 折线与动态条纹理都从 x=40 起, 两张图的频率轴因此严格对齐。
   */
  g_gfx->fillRect(kTraceX - 2, kTracePanelY + 2, 1,
                  kFallY + kFallH - 1 - kTracePanelY - 2, COLOR_LINE);

  /* 动态可视化: 频谱折线 + 竖向柱状频谱 (真实音频 FFT) + 下半区竖向动态条 */
  uivis::set_layout(kTraceX, kTraceY, kTraceW, kTraceH,
                    kFallTexX, kFallTexY, kFallTexW, kFallTexH);
  uivis::set_playing(g_playState == audio::PlayerState::Playing);
  uivis::invalidate();    /* 整块重画一次折线图与下半区弧形 */

  draw_toast();
}

/* ---------------- 电台列表 (V1.0.65: 翻页显示) ---------------- */
/* V1.0.12 起行高 24、从 y=66 起。V1.0.65: 每页 9 行 (9x24=216 -> y=66..282),
 * 底部 y=288 放翻页条 —— 与城市页同一套样式 (上一页 / 页码 / 下一页)。
 * 列表不再锁死 12 个: 搜出来多少就列多少 (上限 RADIO_LIST_MAX_STATIONS = 30),
 * 超出一页的台用翻页看。 */
const int kListRowH = 24;
const int kListTop = 66;
const int kListRows = 9;
const int kListPagerY = 288, kListPagerH = 30;
const int kListPrevX = 8, kListPrevW = 176;
const int kListInfoX = 190, kListInfoW = 100;
const int kListNextX = 296, kListNextW = 176;
const int kListHitTop = kListPagerY - 2;

int list_page_count() {
  int n = (int)g_stations().size();
  int pages = (n + kListRows - 1) / kListRows;
  return pages < 1 ? 1 : pages;
}

/* 翻页条 (与城市页 draw_city_pager 同一套样式) */
void draw_list_pager() {
  int n = (int)g_stations().size();
  int pages = list_page_count();
  bool hasPrev = (g_listPage > 0);
  bool hasNext = (g_listPage < pages - 1);

  uint16_t bgPrev = hasPrev ? COLOR_PANEL : COLOR_PANEL2;
  uint16_t txPrev = hasPrev ? COLOR_TEXT : COLOR_TEXT_DIM;
  g_gfx->fillRoundRect(kListPrevX, kListPagerY, kListPrevW, kListPagerH, 7, bgPrev);
  if (hasPrev) g_gfx->drawRoundRect(kListPrevX, kListPagerY, kListPrevW, kListPagerH, 7, COLOR_LINE);
  int tw = uifont::width("上一页", 20);
  uifont::draw(*g_gfx, kListPrevX + (kListPrevW - tw) / 2, kListPagerY + (kListPagerH - 20) / 2,
               "上一页", txPrev, bgPrev, 20);

  uint16_t bgNext = hasNext ? COLOR_PANEL : COLOR_PANEL2;
  uint16_t txNext = hasNext ? COLOR_TEXT : COLOR_TEXT_DIM;
  g_gfx->fillRoundRect(kListNextX, kListPagerY, kListNextW, kListPagerH, 7, bgNext);
  if (hasNext) g_gfx->drawRoundRect(kListNextX, kListPagerY, kListNextW, kListPagerH, 7, COLOR_LINE);
  tw = uifont::width("下一页", 20);
  uifont::draw(*g_gfx, kListNextX + (kListNextW - tw) / 2, kListPagerY + (kListPagerH - 20) / 2,
               "下一页", txNext, bgNext, 20);

  int base = g_listPage * kListRows;
  int first = n > 0 ? base + 1 : 0;
  int last = base + kListRows; if (last > n) last = n;
  char pg[32];
  snprintf(pg, sizeof(pg), "%d-%d / %d", first, last, n);
  tw = uifont::width(pg, 16);
  uifont::draw(*g_gfx, kListInfoX + (kListInfoW - tw) / 2, kListPagerY + (kListPagerH - 16) / 2,
               pg, COLOR_TEXT_DIM, COLOR_BG, 16);
}

void draw_list() {
  g_gfx->fillScreen(COLOR_BG);
  int n = (int)g_stations().size();
  char right[24];
  snprintf(right, sizeof(right), "%d 个", n);
  draw_header("电台列表", right);

  g_gfx->fillRoundRect(4, 34, 64, 26, 6, COLOR_PANEL);
  uifont::draw(*g_gfx, 14, 39, "返回", COLOR_TEXT, COLOR_PANEL, 16);

  int pages = list_page_count();
  if (g_listPage > pages - 1) g_listPage = pages - 1;
  if (g_listPage < 0) g_listPage = 0;
  int base = g_listPage * kListRows;

  for (int i = 0; i < kListRows; ++i) {
    int idx = base + i;
    if (idx >= n) break;
    const RadioStation& st = g_stations()[idx];
    int y = kListTop + i * kListRowH;
    uint16_t bg = (idx == g_current) ? COLOR_PANEL : COLOR_BG;
    g_gfx->fillRect(8, y, SCREEN_WIDTH - 16, kListRowH - 2, bg);
    if (idx == g_current) g_gfx->fillRect(8, y, 3, kListRowH - 2, COLOR_ACCENT);

    String nm = clip(st.name, 300, 16);
    uifont::draw(*g_gfx, 16, y + 3, nm.c_str(), COLOR_TEXT, bg, 16);

    String right2;
    if (st.freq >= 870 && st.freq <= 1080) {
      char f[16];
      snprintf(f, sizeof(f), "%d.%d", st.freq / 10, st.freq % 10);
      right2 = String(f) + " MHz";
    }
    if (right2.length()) {
      int w = uifont::width(right2.c_str(), 16);
      uifont::draw(*g_gfx, SCREEN_WIDTH - w - 16, y + 3, right2.c_str(), COLOR_ACCENT, bg, 16);
    }
  }
  draw_list_pager();
}

/* ---------------- 设置 ---------------- */
/* V1.0.12: 去掉与左上角返回按钮重复的「返回主界面」, 6 行放大行距, 降低误触
 * V1.0.15: 新增「HLS 播放」开关与「清除自建电台」, 共 8 行 (行距 30, 绘制高 26, y=62..298) */
const char* kMenuItems[] = {
  "城市电台", "音量（左-5 右+5）", "定时播放", "屏幕亮度",
  "HLS 播放", "清除自建电台", "网络设置", "重启到引导程序"
};
const int kMenuNum = (int)(sizeof(kMenuItems) / sizeof(kMenuItems[0]));

/* 设置页行布局 (V1.0.15: 8 行, 行距 30, 绘制高 26, 行间 4px 空隙; y=62..298) */
const int kSetTop = 62, kSetRowH = 30, kSetRowHgt = 26;

/* V1.0.64: 行命中带上下各外扩 2px。
 * 相邻带恰好相接 (行 i 带尾 == 行 i+1 带首), 原 4px 行间空隙一分为二,
 * 不重叠、不偏置 —— 原来落在空隙里是"按不到"(死区), 现在两半都能命中。 */
const int kSetHitPad = 2;

// 利用返回键右侧空位，保持原有八行及危险操作的触摸区域不变。
constexpr int kGpsRow = kMenuNum;
void draw_gps_switch(bool pressed) {
  uint16_t bg = pressed ? COLOR_PANEL2 : COLOR_PANEL;
  g_gfx->fillRoundRect(82, 34, 390, 26, 6, bg);
  uifont::draw(*g_gfx, 96, 39, "按 GPS 自动选台", pressed ? COLOR_AMBER : COLOR_TEXT, bg, 16);
  uifont::draw(*g_gfx, 444, 39, g_gpsFollow ? "开" : "关", g_gpsFollow ? COLOR_OK : COLOR_ERR, bg, 16);
}
void draw_gps_status() {
  g_gfx->fillRect(60, 0, 340, UI_HEADER_H - 2, COLOR_PANEL2);
  /* V1.0.68: 「按 GPS 自动选台」关着时不画搜星状态 (gps_service 也不再更新它) */
  if (!g_gpsFollow) return;
  uifont::draw(*g_gfx, 70, 5, clip(g_gpsStatus, 325, 16).c_str(), COLOR_ACCENT, COLOR_PANEL2, 16);
}

/* 只重画设置页某一行 (V1.0.9: 音量/亮度点击后局部更新, 不整页闪) */
void draw_settings_row(int i, bool pressed = false) {
  if (i == kGpsRow) { draw_gps_switch(pressed); return; }
  if (i < 0 || i >= kMenuNum) return;
  int y = kSetTop + i * kSetRowH;
  uint16_t bg = pressed ? COLOR_PANEL2 : COLOR_PANEL;
  g_gfx->fillRoundRect(8, y, SCREEN_WIDTH - 16, kSetRowHgt, 6, bg);
  uifont::draw(*g_gfx, 20, y + 4, kMenuItems[i], pressed ? COLOR_AMBER : COLOR_TEXT, bg, 20);

  char s[24];
  bool has = false;
  if (i == 1) {
    snprintf(s, sizeof(s), "%d", g_volume);
    has = true;
  } else if (i == 2 && g_sleepMin > 0) {
    snprintf(s, sizeof(s), "%d 分钟", g_sleepMin);
    has = true;
  } else if (i == 3) {
    snprintf(s, sizeof(s), "%d%%", g_brightness);
    has = true;
  } else if (i == 4) {
    /* V1.0.15: HLS 播放开关 */
    snprintf(s, sizeof(s), "%s", g_hlsOn ? "开" : "关");
    has = true;
  }
  if (has) {
    int w = uifont::width(s, 16);
    uifont::draw(*g_gfx, SCREEN_WIDTH - w - 20, y + 6, s, i == 4 ? (g_hlsOn ? COLOR_OK : COLOR_ERR) : COLOR_AMBER, bg, 16);
  }
  /* V1.0.64: 破坏性项等待二次确认时, 行右侧画提示 (设置页没有 toast 通道) */
  if (i == g_setConfirmIdx) {
    const char* tip = "再点一次确认";
    int tw = uifont::width(tip, 16);
    uifont::draw(*g_gfx, SCREEN_WIDTH - tw - 20, y + 6, tip, COLOR_WARN, bg, 16);
  }
}

void draw_back_button_hl(bool pressed) {
  uint16_t bg = pressed ? COLOR_PANEL2 : COLOR_PANEL;
  g_gfx->fillRoundRect(4, 34, 64, 26, 6, bg);
  uifont::draw(*g_gfx, 14, 39, "返回", pressed ? COLOR_AMBER : COLOR_TEXT, bg, 16);
}

void draw_settings() {
  g_gfx->fillScreen(COLOR_BG);
  draw_header("设置", RADIO_VERSION);
  draw_gps_status();
  draw_gps_switch(false);
  draw_back_button_hl(false);
  for (int i = 0; i < kMenuNum; ++i) {
    draw_settings_row(i, false);
  }
}

/* ---------------- 选台: 省 → 市 两层 (V1.0.12) ---------------- */
/*
 * V1.0.12 改版 (实机反馈: 原「国家→省→市」第一级只有两行点不中, 许多省份没有收录城市,
 * 行距密 + 松手容差小导致触摸发钝):
 *   - 去掉只有两行的国家页: 进入城市页直接就是省份页;
 *   - 省份页: 自动定位 / 国家级广播 / 34 个省级行政区, 共 36 行;
 *   - 城市页: 省级广播 + 本省收录城市 (V1.0.12 已补齐 34 省省会/主要城市);
 *   - 行布局: 每页 6 行, 行距 37 (绘制高 31, 间隙 6), 从 y=64 到 y=286;
 *     翻页条 y=288 高 30, 命中区从 y=286 到底部, 左右各外扩 6px;
 *   - 手势: 按下只记录+高亮, 松手仍在原目标且位移 <24px 才执行, 上下滑动 >=24px 变滚动。
 * 只局部重画相关区域, 不整页闪。
 */
const int kCityTop = 64, kCityRowH = 37, kCityRowHgt = 33, kCityRows = 6;
const int kCityPagerY = 288, kCityPagerH = 30;
const int kCityPrevX = 8, kCityPrevW = 176;
const int kCityInfoX = 190, kCityInfoW = 100;
const int kCityNextX = 296, kCityNextW = 176;
const int kCityHitTop = kCityPagerY - 2;
const int kCitySlop = 30;          /* V1.0.13: 松手位移容差/滑动起始阈值 24 -> 30px (轻点不被当滑动) */

int city_row_count() {
  if (g_browseLevel <= 1) return 2 + catalog::province_count();
  if (g_browseProv < 0) return 1;
  /* V1.0.14: 省级广播 + 本省市台 + 各城市 */
  return 2 + catalog::cities_in_province(g_browseProv);
}

String city_row_label(int idx) {
  if (idx < 0 || idx >= city_row_count()) return String("");
  if (g_browseLevel <= 1) {
    if (idx == 0) return String("自动定位");
    if (idx == 1) return String("国家级广播");
    return String(catalog::province_name(idx - 2));
  }
  /* V1.0.14: 行 0 省级广播 (无真省级台时灰字提示), 行 1 本省市台, 行 2.. 各城市 */
  if (idx == 0) {
    if (!catalog::province_has_broadcast(g_browseProv))
      return String(catalog::province_short(g_browseProv)) + String(" 暂无可播省级广播");
    return String("省级广播");
  }
  if (idx == 1) {
    if (!catalog::province_has_local(g_browseProv))
      return String(catalog::province_short(g_browseProv)) + String(" 暂无可播本地市台");
    return String("本省市台");
  }
  int ci = catalog::city_in_province(g_browseProv, idx - 2);
  return ci >= 0 ? String(catalog::city_cn(ci)) : String("");
}

/* 行对应的选台编码; -1 表示该行只进入下一级 (省份) 或暂无可播台不可选 */
int city_row_selection(int idx) {
  if (g_browseLevel <= 1) {
    if (idx == 0) return catalog::kSelectAuto;
    if (idx == 1) return catalog::kSelectNational;
    return catalog::kSelectProvBase + (idx - 2);
  }
  if (idx == 0) {
    if (!catalog::province_has_broadcast(g_browseProv)) return -1;
    return catalog::kSelectProvBase + g_browseProv;
  }
  if (idx == 1) {
    if (!catalog::province_has_local(g_browseProv)) return -1;
    return catalog::kSelectLocalBase + g_browseProv;
  }
  return catalog::city_in_province(g_browseProv, idx - 2);
}

bool city_row_is_current(int idx) {
  if (g_browseLevel <= 1) {
    if (idx == 0) return current_city_index == catalog::kSelectAuto;
    if (idx == 1) return current_city_index == catalog::kSelectNational;
    return current_city_index == catalog::kSelectProvBase + (idx - 2);
  }
  int sel = city_row_selection(idx);
  return sel >= 0 && sel == current_city_index;
}

int city_max_scroll() {
  int n = city_row_count();
  int m = n - kCityRows;
  return m > 0 ? m : 0;
}

void draw_city_row(int idx, bool pressed) {
  int slot = idx - g_cityScroll;
  if (slot < 0 || slot >= kCityRows) return;
  int y = kCityTop + slot * kCityRowH;
  bool disabled = (city_row_selection(idx) < 0);   /* V1.0.14: 无台行灰显, 点击仅提示 */
  uint16_t bg = disabled ? COLOR_BG
                         : (pressed ? COLOR_PANEL2 : (city_row_is_current(idx) ? COLOR_PANEL : COLOR_BG));
  /* V1.0.13: 绘制矩形 (y+2 高 33) 与 20px 文字 (y+8) 都在 37px 触摸带内垂直居中 */
  g_gfx->fillRoundRect(8, y + 2, SCREEN_WIDTH - 16, kCityRowHgt, 6, bg);
  String label = city_row_label(idx);
  uint16_t fg = disabled ? COLOR_TEXT_DIM : (pressed ? COLOR_AMBER : COLOR_TEXT);
  uifont::draw(*g_gfx, 20, y + 8, label.c_str(), fg, bg, 20);
}

void draw_city_pager() {
  int n = city_row_count();
  int maxScroll = city_max_scroll();
  bool hasPrev = g_cityScroll > 0;
  bool hasNext = g_cityScroll < maxScroll;

  bool pp = (g_cityPagerPressed == -1);
  uint16_t bgPrev = pp ? COLOR_AMBER : (hasPrev ? COLOR_PANEL : COLOR_PANEL2);
  uint16_t txPrev = pp ? COLOR_BG : (hasPrev ? COLOR_TEXT : COLOR_TEXT_DIM);
  g_gfx->fillRoundRect(kCityPrevX, kCityPagerY, kCityPrevW, kCityPagerH, 7, bgPrev);
  if (!pp) g_gfx->drawRoundRect(kCityPrevX, kCityPagerY, kCityPrevW, kCityPagerH, 7, COLOR_LINE);
  int tw = uifont::width("上一页", 20);
  uifont::draw(*g_gfx, kCityPrevX + (kCityPrevW - tw) / 2, kCityPagerY + (kCityPagerH - 20) / 2,
               "上一页", txPrev, bgPrev, 20);

  bool np = (g_cityPagerPressed == 1);
  uint16_t bgNext = np ? COLOR_AMBER : (hasNext ? COLOR_PANEL : COLOR_PANEL2);
  uint16_t txNext = np ? COLOR_BG : (hasNext ? COLOR_TEXT : COLOR_TEXT_DIM);
  g_gfx->fillRoundRect(kCityNextX, kCityPagerY, kCityNextW, kCityPagerH, 7, bgNext);
  if (!np) g_gfx->drawRoundRect(kCityNextX, kCityPagerY, kCityNextW, kCityPagerH, 7, COLOR_LINE);
  tw = uifont::width("下一页", 20);
  uifont::draw(*g_gfx, kCityNextX + (kCityNextW - tw) / 2, kCityPagerY + (kCityPagerH - 20) / 2,
               "下一页", txNext, bgNext, 20);

  int first = n > 0 ? g_cityScroll + 1 : 0;
  int last = g_cityScroll + kCityRows;
  if (last > n) last = n;
  char pg[32];
  snprintf(pg, sizeof(pg), "%d-%d / %d", first, last, n);
  tw = uifont::width(pg, 16);
  uifont::draw(*g_gfx, kCityInfoX + (kCityInfoW - tw) / 2, kCityPagerY + (kCityPagerH - 16) / 2,
               pg, COLOR_TEXT_DIM, COLOR_BG, 16);
}

void draw_city_list() {
  g_gfx->fillRect(0, kCityTop, SCREEN_WIDTH, SCREEN_HEIGHT - kCityTop, COLOR_BG);
  int n = city_row_count();
  int maxScroll = city_max_scroll();
  if (g_cityScroll > maxScroll) g_cityScroll = maxScroll;
  if (g_cityScroll < 0) g_cityScroll = 0;

  for (int i = 0; i < kCityRows; ++i) {
    int idx = g_cityScroll + i;
    if (idx >= n) break;
    draw_city_row(idx, false);
  }
  draw_city_pager();
}

void draw_city() {
  g_gfx->fillScreen(COLOR_BG);
  const char* title = "选择省份";
  String right = "中国";
  if (g_browseLevel >= 2) {
    title = "选择城市";
    right = String("中国 > ") + String(catalog::province_short(g_browseProv));
  }
  draw_header(title, right.c_str());
  draw_back_button_hl(false);
  draw_city_list();
}

/* 命中城市行 (V1.0.13): 整行 pitch(37px) 全覆盖, 无死区; 按 (y-kCityTop)/37 就近归属 */
void city_row_at(int y, int* outIdx) {
  if (y < kCityTop || y >= kCityTop + kCityRows * kCityRowH) return;
  int slot = (y - kCityTop) / kCityRowH;
  int idx = g_cityScroll + slot;
  if (idx < 0 || idx >= city_row_count()) return;
  if (outIdx) *outIdx = idx;
}

void draw_city_row_hl(int idx, bool pressed) { draw_city_row(idx, pressed); }

/* 翻页命中: 上移 2px (kCityHitTop), 左右各扩 6px, 底部到屏底; 返回 -1/+1/0 */
int city_pager_hit(int x, int y, bool* isPrev) {
  if (y < kCityHitTop || y >= SCREEN_HEIGHT) return 0;
  if (x >= kCityPrevX - 6 && x < kCityPrevX + kCityPrevW + 6) {
    if (isPrev) *isPrev = true;
    return -1;
  }
  if (x >= kCityNextX - 6 && x < kCityNextX + kCityNextW + 6) {
    if (isPrev) *isPrev = false;
    return 1;
  }
  return 0;
}

int city_abs(int v) { return v < 0 ? -v : v; }

void city_go_back() {
  if (g_browseLevel >= 2) {
    g_browseLevel = 1;
    g_cityScroll = 0;
    draw_city();
  } else {
    goto_page(Page::Settings);
    invalidate();
  }
}

void city_activate_row(int idx) {
  if (g_browseLevel <= 1 && idx >= 2) {          /* 省份 -> 城市页 */
    g_browseProv = idx - 2;
    g_browseLevel = 2;
    g_cityScroll = 0;
    draw_city();
    return;
  }
  /* V1.0.14: 无台行 (该省无真省级台 / 无本地市台) 不可选, 点了给出提示 */
  if (g_browseLevel >= 2 && idx == 0 && !catalog::province_has_broadcast(g_browseProv)) {
    ui::toast("该省暂无省级广播，请选下面的本省市台或具体城市");
    draw_city_row(idx, false);
    return;
  }
  if (g_browseLevel >= 2 && idx == 1 && !catalog::province_has_local(g_browseProv)) {
    ui::toast("该省暂无本地市台，请选择具体城市");
    draw_city_row(idx, false);
    return;
  }
  int sel = city_row_selection(idx);
  if (sel < 0) return;
  current_city_index = sel;
  g_cityLabel = catalog::selection_label(sel);
  g_pendingCity = sel;
  goto_page(Page::Main);
  invalidate();
}

void city_handle_press(int x, int y) {
  g_cityPressIdx = -1;
  g_cityDragging = false;
  g_cityPagerPressed = 0;
  g_cityBackPressed = false;
  g_cityDownX = x;
  g_cityDownY = y;
  g_cityLastX = x;
  g_cityLastY = y;

  if (touch_in(x, y, 4, 34, 64, 26)) {        /* 返回: 按下只高亮, 松手确认 */
    g_cityBackPressed = true;
    draw_back_button_hl(true);
    return;
  }
  bool isPrev = false;
  int dir = city_pager_hit(x, y, &isPrev);
  if (dir != 0) {
    int m = city_max_scroll();
    bool usable = (dir < 0) ? (g_cityScroll > 0) : (g_cityScroll < m);
    if (usable) {
      g_cityPagerPressed = dir;
      draw_city_pager();                      /* 按下立即高亮 */
    }
    return;
  }
  int idx = -1;
  city_row_at(y, &idx);
  if (idx >= 0) {
    g_cityPressIdx = idx;
    g_cityScroll0 = g_cityScroll;
    draw_city_row(idx, true);                 /* 按下立即高亮, 操作更跟手 */
    int slot = idx - g_cityScroll;
    int ry = kCityTop + slot * kCityRowH;
    LOG_PRINTF("[UI] 城市按下 (%d,%d) -> 行 %d [y=%d..%d] level=%d scroll=%d\n",
               x, y, idx, ry, ry + kCityRowH, g_browseLevel, g_cityScroll);
  } else if (y >= kCityTop && y < kCityTop + kCityRows * kCityRowH) {
    LOG_PRINTF("[UI] 城市按下 (%d,%d) 未命中行 level=%d scroll=%d\n", x, y, g_browseLevel, g_cityScroll);
  }
}

void city_handle_move(int x, int y) {
  g_cityLastX = x;
  g_cityLastY = y;
  if (g_cityBackPressed || g_cityPagerPressed != 0) {
    if (city_abs(x - g_cityDownX) >= kCitySlop || city_abs(y - g_cityDownY) >= kCitySlop) {
      if (g_cityBackPressed) { g_cityBackPressed = false; draw_back_button_hl(false); }
      if (g_cityPagerPressed != 0) { g_cityPagerPressed = 0; draw_city_pager(); }
    }
    return;
  }
  if (g_cityPressIdx < 0 && !g_cityDragging) return;
  if (!g_cityDragging) {
    if (city_abs(y - g_cityDownY) < kCitySlop && city_abs(x - g_cityDownX) < kCitySlop) return;
    g_cityDragging = true;
    g_cityPressIdx = -1;
    draw_city_list();                          /* 清掉按下高亮, 进入滑动滚动 */
  }
  int ns = g_cityScroll0 + (g_cityDownY - y) / kCityRowH;
  int m = city_max_scroll();
  if (ns < 0) ns = 0;
  if (ns > m) ns = m;
  if (ns != g_cityScroll) {
    g_cityScroll = ns;
    draw_city_list();
  }
}

void city_handle_release(int x, int y) {
  if (g_cityBackPressed) {
    g_cityBackPressed = false;
    bool ok = touch_in(x, y, 4, 34, 64, 26) &&
              city_abs(x - g_cityDownX) < kCitySlop && city_abs(y - g_cityDownY) < kCitySlop;
    if (ok) city_go_back();
    else draw_back_button_hl(false);
    return;
  }
  if (g_cityPagerPressed != 0) {
    int dir = g_cityPagerPressed;
    g_cityPagerPressed = 0;
    bool isPrev = false;
    int hit = city_pager_hit(x, y, &isPrev);
    bool ok = (hit == dir) &&
              city_abs(x - g_cityDownX) < kCitySlop && city_abs(y - g_cityDownY) < kCitySlop;
    if (ok) {
      g_cityScroll += dir * kCityRows;
      int m = city_max_scroll();
      if (g_cityScroll < 0) g_cityScroll = 0;
      if (g_cityScroll > m) g_cityScroll = m;
      draw_city_list();
    } else {
      draw_city_pager();
    }
    return;
  }
  if (g_cityPressIdx >= 0 && !g_cityDragging) {
    int idx = g_cityPressIdx;
    g_cityPressIdx = -1;
    int relIdx = -1;
    city_row_at(y, &relIdx);
    bool ok = (relIdx == idx) &&
              city_abs(x - g_cityDownX) < kCitySlop && city_abs(y - g_cityDownY) < kCitySlop;
    LOG_PRINTF("[UI] 城市松手 (%d,%d) 按下行=%d 松手行=%d d=(%d,%d) ok=%d\n",
               x, y, idx, relIdx, x - g_cityDownX, y - g_cityDownY, ok ? 1 : 0);
    if (ok) {
      city_activate_row(idx);
    } else {
      draw_city_row(idx, false);
    }
    return;
  }
  g_cityPressIdx = -1;
  g_cityDragging = false;
}

/* ---------------- 网络页 (V1.0.9: 状态区显示图标/SSID/IP/RSSI, 可局部刷新) ---------------- */
const int kWifiTop = 132, kWifiRowH = 26;

void draw_wifi_status_block() {
  g_gfx->fillRect(0, 58, SCREEN_WIDTH, 70, COLOR_BG);
  draw_wifi_icon(25, 84, 14, g_wifiLevel, g_wifiOk);
  if (g_wifiOk) {
    uifont::draw(*g_gfx, 48, 62, "已连接", COLOR_OK, COLOR_BG, 20);
    char rs[32];
    snprintf(rs, sizeof(rs), "信号 %d dBm", g_wifiRssi);
    int w = uifont::width(rs, 16);
    uifont::draw(*g_gfx, SCREEN_WIDTH - w - 12, 66, rs, COLOR_TEXT_DIM, COLOR_BG, 16);
    String ss = clip(String("网络 ") + g_ssid, 456, 16);
    uifont::draw(*g_gfx, 12, 90, ss.c_str(), COLOR_TEXT, COLOR_BG, 16);
    String ipp = clip(String("IP ") + g_ip, 456, 16);
    uifont::draw(*g_gfx, 12, 110, ipp.c_str(), COLOR_TEXT_DIM, COLOR_BG, 16);
  } else {
    uifont::draw(*g_gfx, 48, 62, "未连接", COLOR_ERR, COLOR_BG, 20);
    uifont::draw(*g_gfx, 12, 94, "请选择要连接的网络", COLOR_TEXT_DIM, COLOR_BG, 16);
  }
}

/* 网络页状态变化时局部重画: 顶栏状态文字 + 状态区 (扫描列表保持不变) */
void redraw_wifi_page_status() {
  draw_header("网络设置", g_wifiOk ? "已连接" : "未连接");
  draw_wifi_status_block();
}

void draw_wifi() {
  g_gfx->fillScreen(COLOR_BG);
  draw_header("网络设置", g_wifiOk ? "已连接" : "未连接");

  g_gfx->fillRoundRect(4, 34, 64, 26, 6, COLOR_PANEL);
  uifont::draw(*g_gfx, 14, 39, "返回", COLOR_TEXT, COLOR_PANEL, 16);

  draw_wifi_status_block();

  const int rowH = kWifiRowH;
  const int top = kWifiTop;
  const int maxRows = (SCREEN_HEIGHT - top - 4) / rowH;
  int n = wifi_scan_count();
  if (g_wifiScroll > n - maxRows) g_wifiScroll = n - maxRows;
  if (g_wifiScroll < 0) g_wifiScroll = 0;

  for (int i = 0; i < maxRows; ++i) {
    int idx = g_wifiScroll + i;
    if (idx >= n) break;
    int y = top + i * rowH;
    g_gfx->fillRoundRect(8, y, SCREEN_WIDTH - 16, rowH - 4, 6, COLOR_PANEL);
    String nm = clip(wifi_scan_ssid(idx), 300, 16);
    uifont::draw(*g_gfx, 18, y + 3, nm.c_str(), COLOR_TEXT, COLOR_PANEL, 16);
    char r[16];
    snprintf(r, sizeof(r), "%d dBm", wifi_scan_rssi(idx));
    int w = uifont::width(r, 16);
    uifont::draw(*g_gfx, SCREEN_WIDTH - w - 18, y + 3, r, COLOR_TEXT_DIM, COLOR_PANEL, 16);
  }

  if (n == 0) {
    uifont::draw(*g_gfx, 12, top + 4, "正在扫描...", COLOR_TEXT_DIM, COLOR_BG, 16);
  }
}

/* ---------------- 软键盘 ---------------- */
const char* kKbRows[4] = {
  "1234567890",
  "qwertyuiop",
  "asdfghjkl",
  "zxcvbnm"
};

/* 只重画密码显示区: 键盘每输入一个字符不再整页重画 (V1.0.7) */
void draw_kb_pwd() {
  g_gfx->fillRoundRect(8, 36, SCREEN_WIDTH - 16, 34, 6, COLOR_PANEL);
  String shown;
  for (size_t i = 0; i < g_pwd.length(); ++i) shown += "*";
  uifont::draw(*g_gfx, 18, 42, shown.c_str(), COLOR_TEXT, COLOR_PANEL, 20);
}

void draw_keyboard() {
  g_gfx->fillScreen(COLOR_BG);
  draw_header("输入 Wi-Fi 密码", g_kbTargetSsid.c_str());

  /* 密码显示 */
  draw_kb_pwd();

  const int keyW = 44, keyH = 36, gap = 2;
  const int startX = 8, startY = 84;
  for (int r = 0; r < 4; ++r) {
    int n = (int)strlen(kKbRows[r]);
    int rowW = n * keyW + (n - 1) * gap;
    int x0 = (SCREEN_WIDTH - rowW) / 2;
    int y = startY + r * (keyH + 4);
    for (int i = 0; i < n; ++i) {
      char ch = kKbRows[r][i];
      if (g_kbShift) ch = (ch >= 'a' && ch <= 'z') ? (char)(ch - 32) : ch;
      char label[2] = { ch, 0 };
      g_gfx->fillRoundRect(x0 + i * (keyW + gap), y, keyW, keyH, 5, COLOR_PANEL);
      int tw = uifont::width(label, 20);
      uifont::draw(*g_gfx, x0 + i * (keyW + gap) + (keyW - tw) / 2, y + 8, label,
                   COLOR_TEXT, COLOR_PANEL, 20);
    }
  }

  /* 动作键 */
  const int y = startY + 4 * (keyH + 4);
  g_gfx->fillRoundRect(8, y, 140, keyH, 5, COLOR_PANEL);
  uifont::draw(*g_gfx, 24, y + 8, g_kbShift ? "小写" : "大写", COLOR_TEXT, COLOR_PANEL, 20);
  g_gfx->fillRoundRect(156, y, 140, keyH, 5, COLOR_PANEL);
  uifont::draw(*g_gfx, 176, y + 8, "退格", COLOR_TEXT, COLOR_PANEL, 20);
  g_gfx->fillRoundRect(304, y, 168, keyH, 5, COLOR_AMBER);
  uifont::draw(*g_gfx, 350, y + 8, "连接", COLOR_BG, COLOR_AMBER, 20);
}

/* ---------------- 重绘调度 ---------------- */
void paint_dirty() {
  if (!g_gfx || !g_dirty) return;
  g_dirty = false;
  switch (g_page) {
    case Page::Main:
      /* 首次进入或从别的页面切回来才整屏清一次, 主界面内部刷新只做局部绘制 */
      draw_main(!g_mainPainted);
      g_mainPainted = true;
      g_wifiPainted = false;
      g_settingsPainted = false;
      break;
    case Page::List:     draw_list(); g_mainPainted = false; g_wifiPainted = false; g_settingsPainted = false; break;
    case Page::Settings: draw_settings(); g_mainPainted = false; g_wifiPainted = false; g_settingsPainted = true; break;
    case Page::City:     draw_city(); g_mainPainted = false; g_wifiPainted = false; g_settingsPainted = false; break;
    case Page::Wifi:     draw_wifi(); g_mainPainted = false; g_wifiPainted = true; g_settingsPainted = false; break;
    case Page::Keyboard: draw_keyboard(); g_mainPainted = false; g_wifiPainted = false; g_settingsPainted = false; break;
  }
}

} // namespace

/* wifi / store 的桥接实现 */
namespace {

int  wifi_scan_count() { return wifi::scan_count(); }
String wifi_scan_ssid(int i) { return wifi::scan_ssid(i); }
int  wifi_scan_rssi(int i) { return wifi::scan_rssi(i); }
bool wifi_scan_open(int i) { return wifi::scan_open(i); }

} // namespace

namespace ui {

void begin(LGFX* gfx, Callbacks cb) {
  g_gfx = gfx;
  g_cb = cb;
  uivis::begin(gfx);          /* V1.0.18: 动态可视化 (频谱 + 弧形动态条) */
  uicon::begin(gfx);          /* V1.0.23: 抗锯齿图标上屏 */
  g_gpsFollow = store::gps_follow();
  g_brightness = store::brightness();
  current_city_index = store::city_index();   /* V1.0.13: 0/城市1..199/省200..233/国家级234 */
  goto_page(Page::Main);                        /* V1.0.13: 开机默认页必须是主界面 */
  g_mainPainted = false;
  g_dirty = true;
  LOG_PRINTF("[UI] 初始页 = Main (V%s)\n", RADIO_VERSION);
}

void set_stations(const std::vector<RadioStation>* st) {
  g_stationsP = st;         /* V1.0.65: 只存指针, 不复制电台表 */
  g_listPage = 0;           /* 新的台表 -> 列表回到第一页 */
  /* V1.0.10: 只在主界面/列表页置脏, 其它页面只更新缓存, 避免整页闪 */
  if (g_page == Page::Main || g_page == Page::List) g_dirty = true;
}
void set_current(int idx) {
  g_current = idx;
  current_city_index = store::city_index();
  if (g_page == Page::Main || g_page == Page::List) g_dirty = true;
}
void set_city_selection(int sel) {
  current_city_index = sel;
  if (g_page == Page::City) draw_city();
}
void set_city_label(const String& label) {
  if (label == g_cityLabel) return;
  g_cityLabel = label;
  if (g_page == Page::Main) {
    if (g_mainPainted && g_gfx) { draw_main_header(); draw_main_hero(); }
    else g_dirty = true;
  }
}
void set_wifi(bool connected, const String& ssid, const String& ip) {
  set_wifi_status(connected, ssid, ip, connected ? g_wifiRssi : 0);
}
/*
 * V1.0.9 WiFi 状态刷新:
 *   主界面只按信号档位/连接状态变化重画顶栏 (RSSI 数值抖动但不跨档不重绘, 防闪);
 *   网络页局部重画顶栏 + 状态区 (SSID/IP/信号数值);
 *   其它页面只更新缓存。
 */
void set_wifi_status(bool connected, const String& ssid, const String& ip, int rssi) {
  int lvl = connected ? rssi_level(rssi) : 0;
  String ss = connected ? ssid : String("");
  String ipp = connected ? ip : String("");
  int rr = connected ? rssi : 0;
  bool headerChanged = (connected != g_wifiOk) || (lvl != g_wifiLevel) ||
                       (ss != g_ssid) || (ipp != g_ip);
  if (!headerChanged && rr == g_wifiRssi) return;
  g_wifiOk = connected;
  g_ssid = ss;
  g_ip = ipp;
  g_wifiRssi = rr;
  g_wifiLevel = lvl;
  if (g_page == Page::Main) {
    if (g_mainPainted && g_gfx) {
      if (headerChanged) {
        draw_main_header();
        draw_main_hero();   /* V1.0.21: 断网状态图标跟着变 */
      }
      draw_main_info();   /* V1.0.21: 真实 RSSI 数值在信息行 */
    } else {
      g_dirty = true;
    }
  } else if (g_page == Page::Wifi) {
    if (g_wifiPainted && g_gfx) {
      redraw_wifi_page_status();
    } else {
      g_dirty = true;
    }
  }
}

/* V1.0.9 电池状态刷新: 主界面已画过时只重画顶栏 */
void set_battery(bool valid, int pct, bool charging, bool full) {
  int p = (valid && pct >= 0) ? pct : -1;
  bool chg = valid && charging;
  if (valid == g_batValid && p == g_batPct && chg == g_batCharging && full == g_batFull) return;
  g_batValid = valid;
  g_batPct = p;
  g_batCharging = chg;
  g_batFull = full;
  if (g_page == Page::Main && g_mainPainted && g_gfx) draw_main_header();
}

/* V1.0.9 亮度显示缓存 + 设置页局部刷新 */
void set_brightness_percent(int percent) {
  if (percent < 25) percent = 25;
  if (percent > 100) percent = 100;
  if (percent == g_brightness) return;
  g_brightness = percent;
  /* V1.0.10: 设置页已画过时只重画亮度行, 不再置脏整页 */
  if (g_page == Page::Settings && g_settingsPainted && g_gfx) draw_settings_row(3);
}
void set_level(uint8_t lvl) {
  if (lvl == g_level) return;
  g_level = lvl;
  /* V1.0.18: 电平只用来给动态频谱调幅, 不再单独画电平表 */
  uivis::set_level(lvl);
}
void set_volume_percent(int percent) {
  if (percent == g_volume) return;
  g_volume = percent;
  if (g_page == Page::Main && g_mainPainted && g_gfx) {
    /* V1.0.18: 音量滑条在信息行里, 整行局部重画 */
    draw_main_info();
  } else if (g_page == Page::Settings && g_settingsPainted && g_gfx) {
    /* 设置页只重画「音量」那一行, 不整页闪 */
    draw_settings_row(1);
  }
  /* 其它页面只更新缓存, 不置脏 (V1.0.10) */
}
void set_sleep_minutes(int minutes) {
  if (minutes == g_sleepMin) return;
  g_sleepMin = minutes;
  /* V1.0.10: 只在设置页局部刷新「定时播放」行 */
  if (g_page == Page::Settings && g_settingsPainted && g_gfx) draw_settings_row(2);
}
bool gps_follow() { return g_gpsFollow; }
void set_gps_follow(bool on) {
  if (on == g_gpsFollow) return;
  g_gpsFollow = on;
  store::set_gps_follow(on);
  LOG_PRINTF("[GPS] 自动选台=%s\n", on ? "开" : "关");
  if (g_page == Page::Settings && g_settingsPainted) draw_gps_switch(false);
}
void set_gps_status(const String& status) {
  if (status == g_gpsStatus) return;
  g_gpsStatus = status;
  if (g_page == Page::Settings && g_settingsPainted) draw_gps_status();
}
bool can_auto_tune() {
  return (g_page == Page::Main || g_page == Page::Settings) && g_pendingCity < 0 &&
         g_setPressIdx < 0 && !g_setBackPressed && g_setConfirmIdx < 0;
}
void set_hls_enabled(bool on) {
  if (on == g_hlsOn) return;
  g_hlsOn = on;
  if (g_page == Page::Settings && g_settingsPainted && g_gfx) draw_settings_row(4);
}
void set_play_state(audio::PlayerState st) {
  /*
   * 主循环每轮都会调用这里。状态真的变化时 (V1.0.7):
   * 主界面只重画状态文字那一行, 不再置脏整屏重画 (流不稳时状态几秒变一次);
   * V1.0.10: 其它页面 (设置/城市/网络等) 只更新缓存, 绝不置脏 → 停留设置页不频闪。
   */
  if (st == g_playState) return;
  g_playState = st;
  uivis::set_playing(st == audio::PlayerState::Playing);
  if (g_page == Page::Main && g_mainPainted && g_gfx) {
    draw_main_header();   /* 顶栏状态点 + 状态文字 */
    draw_main_hero();     /* 主视觉里的状态图标 */
    draw_action_bar();    /* 播放/暂停图标 */
  }
}
/*
 * V1.0.21: 主动暂停与「还没播」要分开显示 (顶栏文案 + 主视觉状态图标)。
 */
void set_paused(bool paused) {
  if (paused == g_paused) return;
  g_paused = paused;
  if (g_page == Page::Main && g_mainPainted && g_gfx) {
    draw_main_header();
    draw_main_hero();
    draw_action_bar();
  }
}

void set_message(const String& msg) {
  g_message = msg;
  if (g_page == Page::Main) g_dirty = true;
}

void toast(const String& msg) {
  g_message = msg;
  g_messageUntil = millis() + 3000;
  if (g_page == Page::Main && g_mainPainted && g_gfx) {
    /* 主界面只重画提示条区域 (含被压住的 footer 顶边), 不整屏闪 (V1.0.7) */
    redraw_toast_area();
  } else if (g_page == Page::Main) {
    g_dirty = true;     /* 主界面还没整屏画过, 交给首次绘制 */
  }
  /* 其它页面本来不画提示条, 不必重绘 */
}

void set_loading(const String& msg) {
  if (msg == g_loadingText) return;
  g_loadingText = msg;
  /* 主界面已画过时只重画顶栏状态文字, 让"载入中"立刻出现在屏幕上 */
  if (g_page == Page::Main && g_mainPainted && g_gfx) {
    draw_main_header();
  }
}

void flush() {
  /* 把挂起的整页/局部重绘立刻画出来 (长阻塞前调用, 让用户先看到反馈) */
  paint_dirty();
}

int take_pending_city() {
  int v = g_pendingCity;
  g_pendingCity = -1;
  return v;
}

/* ---------------- 触摸处理 ---------------- */
static bool touch_in(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void handle_main_touch(int x, int y) {
  /* 主视觉两侧的上一台 / 下一台 浮动按钮 (V1.0.19) */
  if (y >= kHeroPrevY && y < kHeroPrevY + kHeroBtnH) {
    if (x >= kHeroPrevX && x < kHeroPrevX + kHeroBtnW) {
      if (g_cb.select_station) g_cb.select_station(g_current - 1);
      return;
    }
    if (x >= kHeroNextX && x < kHeroNextX + kHeroBtnW) {
      if (g_cb.select_station) g_cb.select_station(g_current + 1);
      return;
    }
  }
  /* 底部功能键 (5 个按钮, x = 8 + i*(89+4)) */
  if (y >= kBtnY) {
    int i = (x - kBtnX0) / (kBtnW + kBtnGap);
    if (i < 0) i = 0;
    if (i > 4) i = 4;
    switch (i) {
      case 0: if (g_cb.select_station) g_cb.select_station(g_current - 1); break;
      case 1: if (g_cb.select_station) g_cb.select_station(g_current + 1); break;
      case 2: goto_page(Page::List); g_listPage = g_current / kListRows; invalidate(); break;
      case 3: if (g_cb.toggle_play) g_cb.toggle_play(); break;
      case 4: goto_page(Page::Settings); invalidate(); break;
    }
    return;
  }
  /* 信息行: 音量 - / + 与滑条 */
  if (y >= kInfoY && y < kInfoY + kInfoH) {
    if (x >= kVolMinusX && x < kVolMinusX + kVolBtnW) {
      if (g_cb.change_volume) g_cb.change_volume(g_volume - 5);
      return;
    }
    if (x >= kVolPlusX && x < kVolPlusX + kVolBtnW) {
      if (g_cb.change_volume) g_cb.change_volume(g_volume + 5);
      return;
    }
    if (x >= kSliderX && x < kSliderX + kSliderW) {
      int v = (x - kSliderX + 8) * 100 / kSliderW;
      if (v < AUDIO_VOL_MIN) v = AUDIO_VOL_MIN;
      if (v > AUDIO_VOL_MAX) v = AUDIO_VOL_MAX;
      if (v != g_volume && g_cb.change_volume) g_cb.change_volume(v - g_volume);
      return;
    }
  }
  /* 台名区域 -> 电台列表 */
  if (y >= kNameY - 4 && y < kNameY + 32) {
    goto_page(Page::List);
    g_listPage = g_current / kListRows;
    invalidate();
  }
}

static void handle_list_touch(int x, int y) {
  if (touch_in(x, y, 4, 34, 64, 26)) { goto_page(Page::Main); invalidate(); return; }
  /* V1.0.65: 翻页条 (与城市页同一套命中区: 上移 2px, 左右各扩 6px, 底部到屏底) */
  if (y >= kListHitTop && y < SCREEN_HEIGHT) {
    if (x >= kListPrevX - 6 && x < kListPrevX + kListPrevW + 6) {
      if (g_listPage > 0) { --g_listPage; invalidate(); }
      return;
    }
    if (x >= kListNextX - 6 && x < kListNextX + kListNextW + 6) {
      if (g_listPage < list_page_count() - 1) { ++g_listPage; invalidate(); }
      return;
    }
    return;
  }
  if (y < kListTop) return;
  int idx = g_listPage * kListRows + (y - kListTop) / kListRowH;
  if (idx >= 0 && idx < (int)g_stations().size()) {
    if (g_cb.select_station) g_cb.select_station(idx);
    goto_page(Page::Main);
    invalidate();
  }
}

/* ---------------- 设置页手势 (V1.0.10) ---------------- */
/* 按下只记录 + 高亮; 松手仍在原目标且位移 <20px 才执行, 避免滑动/长按误触 (V1.0.12: 16 -> 20)。 */
int settings_row_at(int x, int y) {
  if (touch_in(x, y, 82, 34, 390, 26)) return kGpsRow;
  if (x < 8 || x >= SCREEN_WIDTH - 8) return -1;
  for (int i = 0; i < kMenuNum; ++i) {
    int y0 = kSetTop + i * kSetRowH;
    int y1 = y0 + kSetRowHgt + kSetHitPad;
    /* V1.0.65 (板测方 §44.8 裁定 A): **最后一行**的命中带下沿一直延到屏底。
     * 最后一行下面没有别的行, 延下去不重叠、不偏置、不影响其它行;
     * 实测手指在屏幕下部普遍落在目标文字下沿 8~14px, 第 8 行命中带原本只剩 3px 余量
     * (绘制底 297 -> 带尾 300), 17 次落在 y=300..319 的点击全部落空。
     * 中间 7 行的命中带一字不改 (仍是上下各外扩 2px、相邻带恰好相接)。 */
    if (i == kMenuNum - 1 && y1 < SCREEN_HEIGHT) y1 = SCREEN_HEIGHT;
    if (y >= y0 - kSetHitPad && y < y1) return i;
  }
  return -1;
}

/* 该落点是否在第 idx 行的**绘制区域**内 (不含命中带外扩的余量)。
 * V1.0.65: 破坏性项的二次确认要求第二次点击落在绘制区域内。 */
bool settings_row_drawn_at(int idx, int x, int y) {
  if (idx < 0 || idx >= kMenuNum) return false;
  if (x < 8 || x >= SCREEN_WIDTH - 8) return false;
  int y0 = kSetTop + idx * kSetRowH;
  return (y >= y0 && y < y0 + kSetRowHgt);
}

void settings_execute(int i, int x) {
  switch (i) {
    case kGpsRow:
      ui::set_gps_follow(!g_gpsFollow);
      break;
    case 0:
      goto_page(Page::City);
      g_browseLevel = 1;          /* V1.0.12: 直接进省份页 */
      g_browseProv = -1;
      g_cityScroll = 0;
      g_cityPressIdx = -1;
      g_cityDragging = false;
      g_cityScroll0 = 0;
      g_cityPagerPressed = 0;
      g_cityBackPressed = false;
      invalidate();
      break;
    case 1:
      /* V1.0.13: 步进 5; 行左半点击 -5, 右半点击 +5 */
      if (g_cb.change_volume) g_cb.change_volume(g_volume + (x < SCREEN_WIDTH / 2 ? -5 : 5));
      break;
    case 2: {
      static const int choices[SLEEP_CHOICE_COUNT] = SLEEP_CHOICES;
      static int idx = 0;
      idx = (idx + 1) % SLEEP_CHOICE_COUNT;
      if (g_cb.select_sleep) g_cb.select_sleep(choices[idx]);
      break;
    }
    case 3: {
      /* 亮度 25/50/75/100 循环: 只局部刷新该行, 不再弹 toast (V1.0.10) */
      int b = g_brightness;
      int next = (b >= 100) ? 25 : b + 25;
      store::set_brightness((uint8_t)next);
      g_gfx->setBrightness((uint8_t)(next * 255 / 100));
      ui::set_brightness_percent(next);
      break;
    }
    case 4:
      /* V1.0.15: HLS 播放开关 (NVS 持久化, 只刷新该行不整页闪) */
      g_hlsOn = !g_hlsOn;
      store::set_hls_enabled(g_hlsOn);
      LOG_PRINTF("[UI] HLS 播放开关 -> %s\n", g_hlsOn ? "开" : "关");
      if (g_settingsPainted && g_gfx) draw_settings_row(4);
      break;
    case 5:
      /* V1.0.15: 清除自建电台 (由 main.cpp 清 NVS 并更新当前电台列表)
       * V1.0.64: 破坏性项, 进到这里前已完成二次确认 */
      LOG_PRINTF("[TP] SET exec row5 clear_custom\n");
      if (g_cb.clear_custom) g_cb.clear_custom();
      break;
    case 6:
      goto_page(Page::Wifi);
      invalidate();
      break;
    case 7:
      /* V1.0.64: 破坏性项, 进到这里前已完成二次确认 */
      LOG_PRINTF("[TP] SET exec row7 reboot_bootloader\n");
      if (g_cb.reboot_bootloader) g_cb.reboot_bootloader();
      break;
  }
}

/* ---------------- 设置页手势 (V1.0.10 / V1.0.64) ---------------- */
/* V1.0.10: 按下只记录 + 高亮; 松手仍在原目标且位移 <20px 才执行。
 * V1.0.64:
 *   - 按下不立刻定行: 坐标连续 2 帧稳定(位移<=4px)或按下满 40ms 才锁定稳定点;
 *   - 锁定时若稳定点落在别的行 -> 改锁到那行并重画高亮 (修"首帧抖动落进下一行");
 *   - 位移容差 20px 改为相对稳定点(锚点), 不再相对按下首帧;
 *   - 松手只要求相对锚点位移<20px, 不再要求松手坐标仍落在同一格
 *     (修"手指滑一点就点不动 / 点到下一行");
 *   - 命中带上下外扩 2px, 行间 4px 空隙不再是死区;
 *   - 破坏性项二次确认: 第一次点只提示, 2.5s 内再点同一行才执行。
 */

/* 破坏性项: 清除自建电台(行5) / 重启到引导程序(行7) */
static bool settings_is_danger(int i) { return i == 5 || i == 7; }

/* 命中目标: 0=无 1=返回键 2=某一行 */
static int settings_hit_target(int x, int y) {
  if (touch_in(x, y, 4, 34, 64, 26)) return 1;
  if (settings_row_at(x, y) >= 0) return 2;
  return 0;
}

/* 锁定/改锁目标并重画高亮 */
static void settings_lock_target(int x, int y) {
  int tgt = settings_hit_target(x, y);
  if (g_setBackPressed) { g_setBackPressed = false; draw_back_button_hl(false); }
  if (g_setPressIdx >= 0) { int i = g_setPressIdx; g_setPressIdx = -1; draw_settings_row(i, false); }
  if (tgt == 1) {
    g_setBackPressed = true;
    draw_back_button_hl(true);
  } else if (tgt == 2) {
    int idx = settings_row_at(x, y);
    g_setPressIdx = idx;
    draw_settings_row(idx, true);
  }
}

void settings_handle_press(int x, int y) {
  g_setPressIdx = -1;
  g_setBackPressed = false;
  g_setDownX = x;
  g_setDownY = y;
  g_setLastX = x;
  g_setLastY = y;
  g_setStableX = x;
  g_setStableY = y;
  g_setStableCnt = 0;
  g_setPressMs = millis();
  g_setAnchorX = x;
  g_setAnchorY = y;
  g_setLocked = false;
  LOG_PRINTF("[TP] SET down x=%d y=%d\n", x, y);
  /* 先按原始点临时锁定, 保证"点一下就走"的快速点按也有效; 之后去抖稳定会再改锁一次 */
  settings_lock_target(x, y);
}

void settings_handle_move(int x, int y) {
  g_setLastX = x;
  g_setLastY = y;
  /* 去抖: 连续 2 帧坐标稳定(<=4px) */
  int sx = x - g_setStableX; if (sx < 0) sx = -sx;
  int sy = y - g_setStableY; if (sy < 0) sy = -sy;
  if (sx <= 4 && sy <= 4) {
    g_setStableCnt++;
  } else {
    g_setStableX = x;
    g_setStableY = y;
    g_setStableCnt = 1;
  }
  if (!g_setLocked) {
    bool stable = (g_setStableCnt >= 2);
    bool timeout = ((int32_t)(millis() - g_setPressMs) >= 40);
    /* 还没稳定: 先不做滑动判定, 等稳定点出来再定 */
    if (!stable && !timeout) return;
    g_setLocked = true;
    g_setAnchorX = g_setStableX;
    g_setAnchorY = g_setStableY;
    LOG_PRINTF("[TP] SET lock x=%d y=%d row=%d\n",
               g_setStableX, g_setStableY, settings_row_at(g_setStableX, g_setStableY));
    settings_lock_target(g_setStableX, g_setStableY);
  }
  if (g_setPressIdx < 0 && !g_setBackPressed) return;
  /* 位移容差: 相对锚点(稳定点), 超过 20px 视为滑动 -> 取消 */
  int ax = x - g_setAnchorX; if (ax < 0) ax = -ax;
  int ay = y - g_setAnchorY; if (ay < 0) ay = -ay;
  if (ax < 20 && ay < 20) return;
  if (g_setBackPressed) { g_setBackPressed = false; draw_back_button_hl(false); }
  if (g_setPressIdx >= 0) {
    int idx = g_setPressIdx;
    g_setPressIdx = -1;
    draw_settings_row(idx, false);
  }
}

void settings_handle_release(int x, int y) {
  g_setLastX = x;
  g_setLastY = y;
  int ax = x - g_setAnchorX; if (ax < 0) ax = -ax;
  int ay = y - g_setAnchorY; if (ay < 0) ay = -ay;
  bool small = (ax < 20 && ay < 20);
  LOG_PRINTF("[TP] SET up x=%d y=%d row=%d back=%d\n",
             x, y, g_setPressIdx, (int)g_setBackPressed);
  if (g_setBackPressed) {
    g_setBackPressed = false;
    bool ok = touch_in(x, y, 4, 34, 64, 26) && small;
    if (ok) {
      goto_page(Page::Main);
      invalidate();
    } else {
      draw_back_button_hl(false);
    }
    return;
  }
  if (g_setPressIdx >= 0) {
    int idx = g_setPressIdx;
    g_setPressIdx = -1;
    if (!small) { draw_settings_row(idx, false); return; }   /* 滑走了: 不执行 */
    if (settings_is_danger(idx)) {
      /* V1.0.65 (板测方 §44.12 意见): 二次确认**只按行号判定**不够 ——
       * 最后一行的命中带下沿延到屏底后, 「在下方空白带里连点两下」也会被当成确认,
       * 而第 7 行是「重启到引导程序」。因此:
       *   第一次点(上膛)落在命中带内即可;
       *   **第二次点必须落在该行的绘制区域内** (不含外扩余量) 才算确认;
       *   否则只重新进入待确认, 绝不执行。 */
      bool onRow = settings_row_drawn_at(idx, x, y);
      if (g_setConfirmIdx == idx && onRow && (int32_t)(millis() - g_setConfirmMs) <= 2500) {
        g_setConfirmIdx = -1;
        draw_settings_row(idx, false);
        LOG_PRINTF("[TP] SET confirm row=%d x=%d y=%d onRow=1\n", idx, x, y);
        settings_execute(idx, x);
        return;
      }
      if (g_setConfirmIdx >= 0 && g_setConfirmIdx != idx) {
        int ci = g_setConfirmIdx; g_setConfirmIdx = -1; draw_settings_row(ci, false);
      }
      /* 第一次点击: 只提示, 不执行 */
      g_setConfirmIdx = idx;
      g_setConfirmMs = millis();
      LOG_PRINTF("[TP] SET danger row=%d need_confirm onRow=%d\n", idx, (int)onRow);
      draw_settings_row(idx, false);
      return;
    }
    if (g_setConfirmIdx >= 0) {
      int ci = g_setConfirmIdx; g_setConfirmIdx = -1; draw_settings_row(ci, false);
    }
    draw_settings_row(idx, false);
    settings_execute(idx, x);
  }
}

static void handle_wifi_touch(int x, int y) {
  if (touch_in(x, y, 4, 34, 64, 26)) { goto_page(Page::Settings); invalidate(); return; }
  if (y < kWifiTop) return;
  int slot = (y - kWifiTop) / kWifiRowH;
  if ((y - kWifiTop) % kWifiRowH >= kWifiRowH - 4) return;   /* 行间空隙不算命中 */
  int idx = g_wifiScroll + slot;
  if (idx >= 0 && idx < wifi::scan_count()) {
    String ssid = wifi::scan_ssid(idx);
    if (wifi::scan_open(idx)) {
      if (g_cb.connect_wifi) g_cb.connect_wifi(ssid, "");
    } else {
      g_kbTargetSsid = ssid;
      g_pwd = "";
      g_kbShift = 0;
      goto_page(Page::Keyboard);
      invalidate();
    }
  }
}

static void handle_keyboard_touch(int x, int y) {
  const int keyW = 44, keyH = 36, gap = 2;
  const int startX = 8, startY = 84;

  if (y >= startY && y < startY + 4 * (keyH + 4)) {
    int r = (y - startY) / (keyH + 4);
    int n = (int)strlen(kKbRows[r]);
    int rowW = n * keyW + (n - 1) * gap;
    int x0 = (SCREEN_WIDTH - rowW) / 2;
    for (int i = 0; i < n; ++i) {
      int kx = x0 + i * (keyW + gap);
      if (x >= kx && x < kx + keyW) {
        char ch = kKbRows[r][i];
        if (g_kbShift && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        g_pwd += ch;
        draw_kb_pwd();
        return;
      }
    }
  }

  int yb = startY + 4 * (keyH + 4);
  if (y >= yb) {
    if (x < 148)      { g_kbShift = !g_kbShift; invalidate(); }
    else if (x < 296) { if (g_pwd.length()) { g_pwd.remove(g_pwd.length() - 1); draw_kb_pwd(); } }
    else {
      if (g_cb.connect_wifi) g_cb.connect_wifi(g_kbTargetSsid, g_pwd);
      goto_page(Page::Wifi);
      invalidate();
    }
  }
}

/* ---------------- 主循环 ---------------- */
void loop() {
  if (!g_gfx) return;

  /*
   * 提示条 3 秒过期 (V1.0.7): 主界面只擦提示条区域并补画 footer, 不再整屏重绘;
   * 其它页面本来就不显示提示条, 也不必重绘。
   */
  if (g_message.length() && g_messageUntil && (int32_t)(millis() - g_messageUntil) >= 0) {
    g_message = "";
    g_messageUntil = 0;
    if (g_page == Page::Main && g_mainPainted && g_gfx) {
      redraw_toast_area();
    }
  }

  /*
   * V1.0.64: 二次确认提示 2.5 秒过期 -> 清掉提示, 只重画那一行 (不整页闪)。
   */
  if (g_setConfirmIdx >= 0 && (int32_t)(millis() - g_setConfirmMs) > 2500) {
    int ci = g_setConfirmIdx;
    g_setConfirmIdx = -1;
    if (g_page == Page::Settings && g_settingsPainted && g_gfx) draw_settings_row(ci, false);
  }

  /*
   * 触摸 (V1.0.8):
   * 城市页单独一套手势 —— 按下立即高亮/翻页按钮立即响应, 移动 >=30px 变成滑动滚动,
   * 松手且没滑动才算选中; 其它页面仍然是"按下沿"处理一次, 避免长按重复触发。
   */
  int tx = 0, ty = 0;
  bool pressed = g_gfx->getTouch(&tx, &ty);
  /*
   * V1.0.11 关键修复: LovyanGFX 的 getTouch() 在无触摸时直接 return 0,
   * 不会回写 tx/ty (每轮初始化为 0,0)。手指抬起那一轮若把 (0,0) 交给
   * settings/city 的 release 处理, 位移判定必然失败 -> 按下只高亮、松手全取消,
   * 表现为设置页/城市层级页触摸全部失灵。这里保留最后一次有效按压坐标用于松手判定。
   */
  static int lastTx = 0, lastTy = 0;
  if (pressed) { lastTx = tx; lastTy = ty; }
  static bool wasPressed = false;
  /*
   * V1.0.13 开机触摸武装: FT5x06 上电可能报残留/ghost 触摸 (或开机时手按在屏上),
   * 若直接处理会被主界面按钮接住。开机后若检测到按下, 先忽略并等它抬起;
   * 抬起之前不处理任何触摸事件, 抬起之后才启用正常触摸。
   */
  static bool s_touchArmed = false;
  static bool s_ghostLogged = false;
  if (!s_touchArmed) {
    if (pressed) {
      if (!s_ghostLogged) {
        s_ghostLogged = true;
        LOG_PRINTF("[UI] 忽略开机残留触摸 (%d,%d), 等待抬起后启用触摸\n", tx, ty);
      }
      wasPressed = true;          /* 抬起那一轮不会被当成新的按下/松手事件 */
    } else {
      s_touchArmed = true;        /* 没有残留触摸, 或残留触摸已抬起 */
      wasPressed = false;
    }
  }
  if (!s_touchArmed) {
    /* 武装前不处理任何触摸事件 */
  } else if (g_page == Page::City || g_page == Page::Settings) {
    /* V1.0.10 起: 城市/设置页按下只记录+高亮, 松手仍在原目标且位移在容差内才执行 */
    if (pressed && !wasPressed) {
      if (g_page == Page::City) city_handle_press(tx, ty);
      else settings_handle_press(tx, ty);
    } else if (pressed && wasPressed) {
      if (g_page == Page::City) city_handle_move(tx, ty);
      else settings_handle_move(tx, ty);
    } else if (!pressed && wasPressed) {
      if (g_page == Page::City) city_handle_release(lastTx, lastTy);
      else settings_handle_release(lastTx, lastTy);
    }
    wasPressed = pressed;
  } else {
    bool edge = pressed && !wasPressed;
    wasPressed = pressed;
    if (edge) {
      switch (g_page) {
        case Page::Main:     handle_main_touch(tx, ty); break;
        case Page::List:     handle_list_touch(tx, ty); break;
        case Page::Wifi:     handle_wifi_touch(tx, ty); break;
        case Page::Keyboard: handle_keyboard_touch(tx, ty); break;
        default: break;
      }
    }
  }

  /*
   * 时钟 (V1.0.19): 联网后请求一次 NTP 对时, 之后每秒只重画顶栏时间那一小块。
   * NTP 走 lwIP 后台, 不碰 HLS/HTTPS 播放链路。
   */
  uint32_t nowMs = millis();
  if (!g_timeRequested && g_wifiOk) {
    g_timeRequested = true;
    LOG_PRINTF("[UI] NTP 请求前 堆=%u 最小堆=%u\n",
               (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
    configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "time.windows.com");
    LOG_PRINTF("[UI] NTP 请求后 堆=%u 最小堆=%u\n",
               (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
  }
  if (nowMs - g_clockMs >= 1000) {
    g_clockMs = nowMs;
    struct tm t;
    if (getLocalTime(&t, 0) && t.tm_year > 120) {
      snprintf(g_clock, sizeof(g_clock), "%02d:%02d", t.tm_hour, t.tm_min);
      if (!g_timeValid) {
        LOG_PRINTF("[UI] NTP 对时成功 %02d:%02d:%02d (UTC+8)\n",
                   t.tm_hour, t.tm_min, t.tm_sec);
      }
      g_timeValid = true;
    } else if (!g_timeValid) {
      strcpy(g_clock, "--:--");
    }
    if (g_page == Page::Main && g_mainPainted && g_gfx) draw_clock();
  }

  /*
   * 动态可视化 (V1.0.19): 频谱折线 ~15fps / 伪瀑布 ~6fps, 内部限帧;
   * 曲线与纹理都在 PSRAM 缓冲里软件画好后整块 pushImage, 不整屏刷新。
   */
  if (g_page == Page::Main && g_mainPainted) {
    uivis::tick(nowMs);
  }

  /* 重绘 */
  paint_dirty();

}

} // namespace ui
