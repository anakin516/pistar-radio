#include "ui_visual.h"

#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

#include "audio.h"
#include "audio_scope.h"
#include "log.h"
#include "radio_config.h"
#include "scope_map.h"

namespace {

/*
 * V1.0.25 —— 专业 SDR (软件无线电) 频谱仪渲染
 * ============================================================
 * 频谱折线 + 竖向柱状频谱 (上方, V1.0.49 起):
 *   - 取消 X 轴相邻频点的平滑: 直接按 FFT 原始频点画折线,
 *     人声/音乐的基频与泛音呈一根根针状尖峰, 不再连成扁平平台;
 *   - 时间轴用 "快攻慢放" 包络 (Attack 0.85 / Decay 0.20): 信号突然变强立刻冲上去,
 *     回落时缓慢下降;
 *   - 暗灰青虚线网格;  (V1.0.56 起不再画峰值保持线, V1.0.57 起不再画折线轮廓线 —— 上方只剩竖条)
 *   - V1.0.58 熔岩日落配色: 炽热红 -> 烈焰橙 -> 金橙 -> 亮黄 -> 荧光黄绿 (5 档),
 *     强柱柱顶 2px 荧光黄绿高亮点; 上方柱状谱与下半区弧形共用同一套色阶。
 *   - V1.0.59: 去掉柱顶上方浮动的亮黄峰值小点, 只留柱顶高亮 (用户裁定)。
 *   - V1.0.49 起在同一张折线纹理上叠一层**竖向柱状频谱** (71 根, 4px 柱 + 2px 缝)。
 *
 * 下半区 (V1.0.54): 竖向动态音频条 (整体音乐律动)
 *   - 上方柱状频谱看的是**频域** (频率分布), 下半区看的是**时域** (整体响度起伏);
 *   - 每根竖条 = 最近 100ms 的**宽带整体电平** audio::level() (0..100),
 *     x 轴从左到右是时间 (最旧 -> 最新), 各条天然错落、不会同步;
 *   - 条以**顶部为基准向下延伸**, 长度走仪表刻度 (底噪门限 10 / 满量程 90);
 *   - 数据源是 main.cpp 已经送进来的 audio::level(): **零新增 FFT、零新增数据通路**;
 *   - 每帧只重画 35 根条 + 一次局部 pushImage, 比原瀑布 (整块 memmove 45KB + 430 列查表) 更省;
 *   - 纹理缓冲与状态数组全部放 PSRAM, 内部静态 RAM 本轮净变化 0。
 *
 * 频率轴 (分段对数): 100Hz~3kHz 占横轴前 60% (人声/音乐谐波集中区),
 *   3kHz~20kHz 占后 40%; 折线与下半区严格共用同一套换算。
 */

/* 频带数: 96 个对数频带/* 频带数: 96 个对数频带 (V1.0.24 是 48), 低频谐波才分得开 */
constexpr int kBars = 96;

/* 状态数组的最大长度 (折线/瀑布宽度上限) */
constexpr int kMaxW = 512;

/* 帧率: 折线 ~12fps, 瀑布 ~10fps (每次只下滚 1 像素) */
constexpr uint32_t kTracePeriodMs = (uint32_t)SCOPE_TRACE_MS;
constexpr uint32_t kLowPeriodMs  = (uint32_t)SCOPE_FALL_MS;

/* 瀑布帧间 EMA (轻微平滑, 形成纵向光柱) */

/* 折线填充渐变的级数 */
constexpr int kFillRampN = 24;

/* ---------------- V1.0.49 柱状频谱 ---------------- */
/*
 * 柱状图与折线**共用同一份频谱数据** (s_env 快攻慢放包络), 不新增 FFT、
 * 不新增滤波算法, 只是多画一层柱子:
 *   - 柱子底边贴绘图区下沿, 高度走现成的 scopemap::height_level (与折线同一把尺);
 *   - 每根柱子按**自身高度**分 4 档配色 (深蓝 -> 蓝 -> 亮青 -> 蓝紫),
 *     蓝紫只留给最高的少数几根 (强峰), 整屏大面积仍是青蓝;
 *   - 每根柱子再叠一层帧间 EMA (与瀑布同思路, 0.35), 消掉逐帧跳动/闪烁;
 *   - 排布 4px 柱宽 + 2px 缝 (柱距 6px), 疏密适中, 不糊成一片。
 */
const int   kBarPitch = 6;       /* 柱距: 4px 柱 + 2px 缝 */
const int   kBarW     = 4;       /* 柱宽 */
const int   kMaxBars  = 128;     /* 状态数组上限 (430/6 = 71 根) */
const float kBarEma   = 0.45f;   /* 帧间平滑系数 (V1.0.58: 0.35 -> 0.45, 柱子更跟手) */

/* ---------------- V1.0.54 下半区: 竖向动态音频条 ---------------- */
/*
 * 方案 V1 (顶部锚定 · 时间轴):
 *   - 每根竖条 = 最近 100 ms 的**宽带整体电平** (audio::level(), 0..100);
 *     x 轴 = 时间 (最左最旧, 最右最新), 所以各条长短错落、不会同步;
 *   - 条以**顶部为基准向下延伸**, 长度按仪表刻度映射 (底噪门限 10 / 满量程 90);
 *   - 配色: 中蓝 -> 亮青 连续色阶, 只有最响的 1~2 根点一点蓝紫;
 *   - 沿长度轻微亮度衰减 (顶亮底暗), 不做发光, 边缘干净;
 *   - 5px 条宽 + 7px 缝 (条距 12px), 与上方柱状谱的 4px 柱 + 2px 缝 刻意错开节拍。
 */
/* ---- V1.0.55 下半区: 弧形动态频谱 (上下严格对称 + 柔和弧形轮廓) ---- */
constexpr int   kArcCount    = 43;    /* 根数 (沿对称频率轴排布) */
constexpr int   kArcW        = 4;     /* 条宽 */
constexpr int   kArcPitch    = 10;    /* 条距: 4px 条 + 6px 缝 */
constexpr int   kArcSeam     = 2;     /* 中缝总宽 (上下对称轴处留白) */
constexpr float kArcEnvMin   = 0.42f; /* 弧形包络: 边缘最小占比 */
constexpr float kArcEnvPow   = 0.85f; /* 弧形包络曲线指数 (越大边缘收得越快) */
constexpr float kArcGain     = 0.76f; /* 电平映射增益 (V1.0.58: 0.72 -> 0.76, 弧更饱满) */
constexpr float kArcKnee     = 0.28f; /* 软膝 */
constexpr float kArcKneeGain = 3.0f;  /* 软膝后继续上冲 */
constexpr float kArcNoiseCmp = 0.32f; /* 底噪压缩 (V1.0.58: 0.25 -> 0.32, 弱段更沉) */
constexpr float kSlowAtk     = 0.30f; /* 慢速包络: 攻 (V1.0.58: 0.25 -> 0.30, 更跟手) */
constexpr float kSlowDec     = 0.15f; /* 慢速包络: 放 (V1.0.58: 0.10 -> 0.15, 拖尾缩短) */
constexpr float kSlowIdle    = 0.06f; /* 暂停时慢速包络回落 */
constexpr float kArcFall     = 0.40f; /* 沿条长亮度衰减 (不过曝) */
constexpr int   kArcDash     = 5;     /* 砖块质感: 5px 一循环, 前 3px 实 */

LGFX* g_gfx = nullptr;
int s_traceX = 0, s_traceY = 0, s_traceW = 0, s_traceH = 0;
int s_lowX = 0, s_lowY = 0, s_lowW = 0, s_lowH = 0;

/* PSRAM 状态块: env/tgt/peak/noise/xs/ys/yp 各 kBars 个, ycol/ema 各 kMaxW 个 */
float* s_env = nullptr;    /* kBars: 快攻慢放包络后的 dBFS */
float* s_tgt = nullptr;    /* kBars: 本帧原始 dBFS (只作为包络的输入; 瀑布用的是包络后的 s_env) */
float* s_peak = nullptr;   /* kBars: 峰值保持 dBFS */
float* s_noise = nullptr;  /* kBars: 底噪基准 dBFS (带抖动) */
float* s_xs = nullptr;     /* 2*kBars: 频带 -> 屏幕点列坐标 (对称时左右各一份) */
float* s_ys = nullptr;     /* 2*kBars: 频带 -> 行坐标 (信号) */
float* s_yp = nullptr;     /* 2*kBars: 频带 -> 行坐标 (峰值保持) */
float* s_ycol = nullptr;   /* kMaxW: 每列的曲线行 (填充用) */
float* s_barEma = nullptr; /* kMaxBars: 柱状频谱每根柱子的 EMA */
float* s_slow = nullptr;       /* kBars: 下半区弧形用的慢速包络 (dBFS) */

uint16_t* s_trace = nullptr;         /* PSRAM: 折线纹理 (RGB565) */
uint16_t* s_low   = nullptr;         /* PSRAM: 下半区动态条纹理 (RGB565) */
uint16_t s_fillRamp[kFillRampN];     /* 折线填充渐变 */

bool     s_playing = false;
uint8_t  s_level = 0;
uint32_t s_rng = 0x2545F491u;
uint32_t s_lastTrace = 0;
uint32_t s_lastLow = 0;
bool     s_ready = false;
bool     s_realMode = false;   /* 是否已经拿到过真实音频频谱 */

/*
 * V1.0.28 诊断: 频带 dBFS 分布直方图 (标定映射的唯一依据)。
 *
 * V1.0.29b: 桶边界整体下移到**真实 dBFS 刻度**。之前 audio_scope.cpp 少做一次
 * 满刻度归一, 整条标尺偏高 90.31 dB, 原来的 <-70..>=-10 桶根本罩不住真实分布
 * (真实频带集中在 -90..-20 dBFS), 直方图全挤在头两桶里, 没法标定。
 * 现在按 15 dB 一档覆盖 -100..-10。
 * 分桶边界 (dBFS): <-100, -100..-85, -85..-70, -70..-55, -55..-40, -40..-25, -25..-10, >=-10
 */
constexpr int kDbBuckets = 8;
const float kDbEdge[9] = { -1e9f, -100.0f, -85.0f, -70.0f, -55.0f, -40.0f, -25.0f, -10.0f, 1e9f };
uint32_t s_dbEnv[8];      /* 本窗内环境值(env)的频带计数 */
uint32_t s_dbPeak[8];     /* 本窗内峰值保持(peak)的频带计数 */
uint32_t s_dbAccMs = 0;
uint32_t s_dbFrames = 0;
float    s_dbMin = 1e9f;
float    s_dbMax = -1e9f;

/* xorshift32 -> 0..1 */
inline float rnd01() {
  s_rng ^= s_rng << 13;
  s_rng ^= s_rng >> 17;
  s_rng ^= s_rng << 5;
  return (float)(s_rng & 0xFFFFFF) / 16777215.0f;
}

/*
 * 本项目既有约定 (src/ui_font.cpp V0.5.2, 实机验证):
 *   pushImage(uint16_t*) 接受的缓冲是 **swap565 线序**, 颜色常量是原生 RGB565。
 *   所以这里合成时就写成 swap565 线序, 推送时用普通的 const uint16_t*。
 */
inline uint16_t swap565v(uint16_t v) {
  return (uint16_t)((v >> 8) | (v << 8));
}

/* RGB565 线性插值 */
inline uint16_t lerp565(uint16_t a, uint16_t b, uint8_t t) {
  const int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
  const int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
  const int r  = ar + ((br - ar) * t) / 255;
  const int g  = ag + ((bg - ag) * t) / 255;
  const int bl = ab + ((bb - ab) * t) / 255;
  return (uint16_t)(((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (bl & 0x1F));
}

/* 按 alpha 把 fg 混到 bg 上 (RGB565 直写没有 alpha 通道, 只能预先混好) */
inline uint16_t mix565(uint16_t bg, uint16_t fg, uint8_t a) {
  const int ia = 255 - a;
  const int r  = (int)(((bg >> 11) & 0x1F) * ia + ((fg >> 11) & 0x1F) * a) / 255;
  const int g  = (int)(((bg >>  5) & 0x3F) * ia + ((fg >>  5) & 0x3F) * a) / 255;
  const int b  = (int)(((bg      ) & 0x1F) * ia + ((fg      ) & 0x1F) * a) / 255;
  return (uint16_t)(((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (b & 0x1F));
}

/*
 * V1.0.58 熔岩日落配色 (用户指定 5 色): 炽热红 -> 烈焰橙 -> 金橙 -> 亮黄 -> 荧光黄绿。
 * 按**自身电平占比**分 5 档, 峰值区域最亮 (荧光黄绿); 最强的 1~2 根直接点荧光黄绿。
 * 上方柱状谱与下半区弧形**共用这一套档位**, 上下观感一致。
 * 返回**原生 RGB565** (画的时候再 swap, 与本模块既有约定一致)。
 */
inline uint16_t lava_tier(float u) {
  if (u < 0.26f) return COLOR_LAVA_RED;
  if (u < 0.40f) return COLOR_LAVA_ORANGE;
  if (u < 0.55f) return COLOR_LAVA_GOLD;
  if (u < 0.70f) return COLOR_LAVA_YELLOW;
  return COLOR_LAVA_LIME;
}

/* 热端色: 比本体高一档 (弧条外端 / 柱顶用) */
inline uint16_t lava_tier_hot(float u) {
  if (u < 0.26f) return COLOR_LAVA_ORANGE;
  if (u < 0.40f) return COLOR_LAVA_GOLD;
  if (u < 0.55f) return COLOR_LAVA_YELLOW;
  return COLOR_LAVA_LIME;
}

uint16_t arc_color(float u, bool accent) {
  if (accent) return COLOR_LAVA_LIME;      /* 最强 1~2 根: 荧光黄绿 */
  return lava_tier(u);
}

/* 亮度缩放 (RGB565), f = 0..1 —— 沿条长做轻微衰减, 不发光 */
inline uint16_t scale565(uint16_t c, float f) {
  if (f < 0.0f) f = 0.0f;
  if (f > 1.0f) f = 1.0f;
  int r = (int)(((c >> 11) & 0x1F) * f);
  int g = (int)(((c >>  5) & 0x3F) * f);
  int b = (int)((c      & 0x1F) * f);
  if (r > 31) r = 31;
  if (g > 63) g = 63;
  if (b > 31) b = 31;
  return (uint16_t)(((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (b & 0x1F));
}

/* dBFS -> 弧形电平 0..1 (与上方柱状谱同一把尺, 增益略高让弧更饱满) */
float arc_level(float db) {
  const float lo = (float)SPEC_DB_MIN;
  const float hi = (float)SPEC_DB_MAX;
  if (db <= lo) return 0.0f;
  float n = (db - lo) / (hi - lo);
  if (n > 1.0f) n = 1.0f;
  float m = n * kArcGain;
  if (m > kArcKnee) {
    m = kArcKnee + (m - kArcKnee) * kArcKneeGain;
    if (m > 1.0f) m = 1.0f;
  }
  if (m < kArcNoiseCmp) m = m * m / kArcNoiseCmp;
  return m;
}

/* 弧形包络: 中间饱满, 两侧自然收窄 (cos 型, 中间 1.0 -> 边缘 kArcEnvMin) */
float arc_env(int i, int n) {
  const float c = (float)(n - 1) * 0.5f;
  if (c <= 0.0f) return 1.0f;
  float t = ((float)i - c) / c;
  if (t < 0.0f) t = -t;
  if (t > 1.0f) t = 1.0f;
  const float k = cosf(1.5707963f * t);
  return kArcEnvMin + (1.0f - kArcEnvMin) * powf(k, kArcEnvPow);
}
/*
 * 折线填充渐变: 极低透明度的暗青 (18% -> 12%)。
 * (RGB565 没有 alpha, 这里的"半透明"就是把底色与填充色预先混合好)
 * 填充只做一点体积感, 视觉重心交给跳动的尖峰和瀑布轨迹。
 */
void build_fill_ramp() {
  for (int i = 0; i < kFillRampN; ++i) {
    const float t = (float)i / (float)(kFillRampN - 1);
    const float a = (0.18f - 0.06f * t) * 255.0f;
    s_fillRamp[i] = swap565v(mix565(COLOR_SDR_BG, COLOR_SDR_FILL, (uint8_t)a));
  }
}

/* 软件画线 (只进内存缓冲, 最后整块推屏) */
inline void plot_px(uint16_t* buf, int w, int h, int x, int y, uint16_t c) {
  if (x < 0 || x >= w || y < 0 || y >= h) return;
  buf[(size_t)y * w + x] = c;
}

/* 显示点 -> 频带下标 (对称模式下左半是频带倒序: 高频在左, 低频在中点) */
inline int disp_band(int d) {
#if SPEC_SYMMETRIC
  return (d < kBars) ? (kBars - 1 - d) : (d - kBars);
#else
  return d;
#endif
}

/* Bresenham 直线 */
void plot_line(uint16_t* buf, int w, int h, int x0, int y0, int x1, int y1, uint16_t c) {
  const int dx = abs(x1 - x0), sx = (x0 < x1) ? 1 : -1;
  const int dy = -abs(y1 - y0), sy = (y0 < y1) ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    plot_px(buf, w, h, x0, y0, c);
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

/*
 * V1.0.25 频谱演化 (全部在 dB 域做, 与听感一致):
 *   1) 有真实音频 -> 用 96 个对数频带的 dBFS 值;
 *   2) 还没收到音频 -> "广播状"随机频谱兜底 (屏幕不空白);
 *   3) 曾经有过数据但这轮没有新块 (暂停/卡顿) -> 缓慢回落;
 * 然后统一走: 快攻慢放包络 -> 底噪抖动 -> 峰值保持。
 */
void update_spectrum(uint32_t dtms) {
  uint8_t bins[kBars];
  bool got = false;
  if (scope::hasAudio()) {
    got = scope::spectrum(bins, kBars, audio::sample_rate());
  }

  if (got) {
    s_realMode = true;
    for (int i = 0; i < kBars; ++i) {
      s_tgt[i] = (float)bins[i] - 100.0f;     /* dBFS */
    }
  } else if (!s_realMode) {
    /*
     * 兜底: 低频高、高频低的"广播状"随机频谱 + 随机尖峰,
     * 走同一套快攻慢放包络, 看着像真的频谱而不是空白屏。
     */
    for (int i = 0; i < kBars; ++i) {
      const float p = (float)i / (float)(kBars - 1);
      /*
       * V1.0.29b: 兜底频谱也换到真实 dBFS 刻度 (老代码那几个数字是错刻度下的,
       * 归一化修复之后会整体掉到框底看不见了)。
       * 低频主峰约 -48dBFS (框体 ~29%), 高频落到 -76dBFS (贴底噪线 ~15%),
       * 随机尖峰最高到 -26dBFS (框体 ~54%) —— 和真机常态一个量级。
       */
      float target = -48.0f - 28.0f * p + (rnd01() - 0.5f) * 10.0f;
      if (rnd01() > 0.90f) target += 22.0f * rnd01();
      s_tgt[i] += (target - s_tgt[i]) * 0.30f;
      if (s_tgt[i] < -92.0f) s_tgt[i] = -92.0f;
      if (s_tgt[i] > -12.0f) s_tgt[i] = -12.0f;
    }
  } else {
    /* 有过真实数据但这轮没有新块 (暂停/卡顿): 缓慢回落 */
    const float drop = 6.0f * (float)dtms / 1000.0f;
    for (int i = 0; i < kBars; ++i) {
      s_tgt[i] -= drop;
      if (s_tgt[i] < -92.0f) s_tgt[i] = -92.0f;
    }
  }

  /* 快攻慢放: 冲上去快 (0.85), 落下来慢 (0.20) */
  const float atk = (float)SCOPE_ATTACK;
  const float dec = (float)SCOPE_DECAY;
  for (int i = 0; i < kBars; ++i) {
    const float e = s_env[i];
    const float k = (s_tgt[i] > e) ? atk : dec;
    s_env[i] = e + (s_tgt[i] - e) * k;
  }
  /* V1.0.55: 慢速包络 (给下半区弧形用) —— 攻 0.25 / 放 0.10, 轮廓柔和 */
  if (s_slow) {
    for (int i = 0; i < kBars; ++i) {
      if (!s_playing) {
        s_slow[i] += ((float)SCOPE_NOISE_DB - s_slow[i]) * kSlowIdle;
        continue;
      }
      const float e = s_slow[i];
      const float k = (s_env[i] > e) ? kSlowAtk : kSlowDec;
      s_slow[i] = e + (s_env[i] - e) * k;
    }
  }

  /*
   * 底噪线抖动: **像素级** ±2px (不跟 dB 映射缩放, 所以不管怎么调增益,
   * 噪声底线都只是"毛茸茸"的一点点起伏, 不会突然跳到半空)。
   */
  for (int i = 0; i < kBars; ++i) {
    s_noise[i] += (rnd01() - 0.5f) * 1.2f;
    if (s_noise[i] >  (float)SPEC_NOISE_JIT_PX) s_noise[i] =  (float)SPEC_NOISE_JIT_PX;
    if (s_noise[i] < -(float)SPEC_NOISE_JIT_PX) s_noise[i] = -(float)SPEC_NOISE_JIT_PX;
  }

  /* 峰值保持: 抓住每个频带的历史最高, 每秒下降 4dB */
  const float decay = (float)SCOPE_PEAK_DECAY_DB_S * (float)dtms / 1000.0f;
  const float floorDb = (float)SCOPE_NOISE_DB - 4.0f;
  for (int i = 0; i < kBars; ++i) {
    float p = s_peak[i] - decay;
    if (p < s_env[i]) p = s_env[i];
    if (p < floorDb) p = floorDb;
    s_peak[i] = p;
  }

  /*
   * V1.0.28 诊断: 统计 96 个频带的 dBFS 分布 (环境值 + 峰值保持), 每 5 秒一行。
   * 频谱高度/颜色的标定常数要按**实测分布**定, 这一行就是标定依据。
   */
  for (int i = 0; i < kBars; ++i) {
    const float de = s_env[i];
    if (de < s_dbMin) s_dbMin = de;
    if (de > s_dbMax) s_dbMax = de;
    int be = 0;
    while (be < kDbBuckets - 1 && de >= kDbEdge[be + 1]) ++be;
    s_dbEnv[be]++;
    const float dp = s_peak[i];
    int bp = 0;
    while (bp < kDbBuckets - 1 && dp >= kDbEdge[bp + 1]) ++bp;
    s_dbPeak[bp]++;
  }
  s_dbFrames++;
  s_dbAccMs += dtms;
  if (s_dbAccMs >= 5000) {
    s_dbAccMs = 0;
    LOG_PRINTF("[SPEC] env=%u,%u,%u,%u,%u,%u,%u,%u peak=%u,%u,%u,%u,%u,%u,%u,%u min=%.1f max=%.1f n=%u\n",
               s_dbEnv[0], s_dbEnv[1], s_dbEnv[2], s_dbEnv[3],
               s_dbEnv[4], s_dbEnv[5], s_dbEnv[6], s_dbEnv[7],
               s_dbPeak[0], s_dbPeak[1], s_dbPeak[2], s_dbPeak[3],
               s_dbPeak[4], s_dbPeak[5], s_dbPeak[6], s_dbPeak[7],
               s_dbMin, s_dbMax, s_dbFrames);
    memset(s_dbEnv, 0, sizeof(s_dbEnv));
    memset(s_dbPeak, 0, sizeof(s_dbPeak));
    s_dbFrames = 0;
    s_dbMin = 1e9f;
    s_dbMax = -1e9f;
  }
}

/*
 * V1.0.49 柱状频谱: 画进折线纹理缓冲 (与折线/网格同一张图, 一次推屏)。
 *
 * 高度来源 = 现有 s_env 包络 + 现有 scopemap::height_level 映射,
 * 与折线/瀑布同一把尺; 每根柱子独立 EMA 平滑, 画面稳定不跳动。
 */
void render_bars(uint16_t* buf, int w, int h) {
  if (!s_env || !s_barEma) return;
  const int nbars = w / kBarPitch;
  if (nbars <= 0 || nbars > kMaxBars) return;

  /*
   * V1.0.58 熔岩日落 5 档: 炽热红 -> 烈焰橙 -> 金橙 -> 亮黄 -> 荧光黄绿。
   * 最弱档压暗到 55% (底噪层沉下去), 中等音量就已经是金橙/亮黄,
   * 不用等峰值才亮 —— 黑底上的视觉冲击力主要靠这层颜色层次。
   */
  const uint16_t ramp[5] = {
    swap565v(scale565(COLOR_LAVA_RED, 0.55f)), swap565v(COLOR_LAVA_ORANGE),
    swap565v(COLOR_LAVA_GOLD), swap565v(COLOR_LAVA_YELLOW),
    swap565v(COLOR_LAVA_LIME)
  };
  const float span = (float)(h - 1);

  for (int j = 0; j < nbars; ++j) {
    const int x0 = j * kBarPitch;
    if (x0 + kBarW > w) break;
    const int cx = x0 + kBarW / 2;

    /* 柱子中心列 -> 频带 (与瀑布同源: sym_u -> pos_freq -> band_index) */
    const float p = SPEC_SYMMETRIC ? scopemap::sym_u(cx, w)
                                   : ((float)cx / (float)(w - 1));
    const float hz = scopemap::pos_freq(p);
    const float fb = scopemap::band_index(hz, kBars);
    int i0 = (int)floorf(fb);
    float fr = fb - (float)i0;
    if (i0 < 0) { i0 = 0; fr = 0.0f; }
    if (i0 > kBars - 2) { i0 = kBars - 2; fr = 1.0f; }
    const float db = s_env[i0] * (1.0f - fr) + s_env[i0 + 1] * fr;

    /* 帧间 EMA: 与瀑布同款平滑, 柱子不跳 */
    float e = s_barEma[j] + (db - s_barEma[j]) * kBarEma;
    s_barEma[j] = e;

    /* 高度: 与折线同一把尺 (低于门限回落到底噪线) */
    float y;
    if (e <= (float)SPEC_DB_MIN) {
      y = (1.0f - (float)SPEC_NOISE_Y) * span;
    } else {
      y = (1.0f - scopemap::height_level(e)) * span;
    }
    int yTop = (int)(y + 0.5f);
    if (yTop < 0) yTop = 0;
    if (yTop > h - 1) yTop = h - 1;

    /* 按自身高度分 5 档 (熔岩色阶) */
    const float frac = (float)(h - 1 - yTop) / (float)(h - 1);
    int tier = 0;
    if (frac >= 0.70f)      tier = 4;
    else if (frac >= 0.55f) tier = 3;
    else if (frac >= 0.40f) tier = 2;
    else if (frac >= 0.26f) tier = 1;
    const uint16_t cLow  = ramp[tier];
    const uint16_t cHigh = ramp[(tier < 4) ? (tier + 1) : 4];

    /* 上 1/3 用高一档的颜色 -> 每根柱子自带一层竖向层次 */
    const int ySplit = yTop + (h - 1 - yTop) / 3;
    for (int yy = yTop; yy < h; ++yy) {
      const uint16_t c = (yy < ySplit) ? cHigh : cLow;
      uint16_t* row = buf + (size_t)yy * w;
      for (int dx = 0; dx < kBarW; ++dx) row[x0 + dx] = c;
    }

    /*
     * 强柱柱顶 2px: 荧光黄绿 —— 少量高亮峰值点, 让律动一眼可见。
     * V1.0.59 (用户 2026-12-23 裁定): **去掉柱顶上方浮动的亮黄峰值小点**,
     * 只保留柱顶这 2px 高亮 —— 上方区域不再有多余的"浮"元素, 画面更干净。
     */
    if (frac >= 0.62f) {
      for (int yy = yTop; yy < yTop + 2 && yy < h; ++yy) {
        uint16_t* row = buf + (size_t)yy * w;
        for (int dx = 0; dx < kBarW; ++dx) row[x0 + dx] = ramp[4];
      }
    }

  }
}

/*
 * 频谱折线图 (V1.0.25 SDR 形态):
 *   底色 -> 半透明填充 -> 虚线网格 -> 峰值保持线 -> 亮色轮廓。
 * 全部在 PSRAM 缓冲里用软件画好, 再一次 pushImage 推上屏 ——
 * 屏上不会出现"清屏-画线"中间态, 也不会频繁整屏刷新。
 */
void render_trace() {
  if (!s_trace || !s_env) return;
  const int w = s_traceW, h = s_traceH;
  if (w <= 2 || h <= 2) return;
  uint16_t* buf = s_trace;

  /* 底色 */
  const uint16_t bg = swap565v(COLOR_SDR_BG);
  for (int i = 0, n = w * h; i < n; ++i) buf[i] = bg;

  const float span = (float)(h - 1);
  const float cxf = (float)(w - 1) * 0.5f;      /* 绘图区中点 */
  const int npts = SPEC_SYMMETRIC ? (kBars * 2) : kBars;

  /*
   * 频带 -> 屏幕点。
   *   SPEC_SYMMETRIC=1 (中心镜像): **中点 = 100Hz (低频主峰)**, 向左右两侧
   *     展开到 20kHz (高频边缘), 同一频带左右各出现一次 -> 折线严格左右对称;
   *   SPEC_SYMMETRIC=0 (普通): 100Hz 在左, 20kHz 在右。
   * 两种模式用的都是同一套 freq_pos 分段对数换算, 与网格线、与瀑布严格一致。
   */
  for (int i = 0; i < kBars; ++i) {
    const float hz = scopemap::band_center_hz(i, kBars);
    const float p = scopemap::freq_pos(hz);
    const float db = s_env[i];
    float y;
    if (db <= (float)SPEC_DB_MIN) {
      /* 低于阈值: 压回底噪线, 只留 ±2px 微抖动 */
      y = (1.0f - (float)SPEC_NOISE_Y) * span + s_noise[i];
    } else {
      y = (1.0f - scopemap::height_level(db)) * span;
    }
    const float yp = (1.0f - scopemap::height_level(s_peak[i])) * span;
    if (SPEC_SYMMETRIC) {
      const int li = kBars - 1 - i;            /* 左半: 频带倒序 (高频在左缘) */
      s_xs[li] = cxf * (1.0f - p);
      s_ys[li] = y;
      s_yp[li] = yp;
      s_xs[kBars + i] = cxf * (1.0f + p);
      s_ys[kBars + i] = y;
      s_yp[kBars + i] = yp;
    } else {
      s_xs[i] = p * (float)(w - 1);
      s_ys[i] = y;
      s_yp[i] = yp;
    }
  }

  /*
   * 折线光栅化到每一列: 相邻频带之间**直接线性插值**, 不做任何空间平滑,
   * 所以 FFT 原始的锐利锯齿与针状尖峰会原样保留。
   */
  for (int x = 0; x < w; ++x) s_ycol[x] = -1.0f;
  for (int d = 0; d < npts - 1; ++d) {
    int x0 = (int)(s_xs[d] + 0.5f);
    int x1 = (int)(s_xs[d + 1] + 0.5f);
    if (x0 < 0) x0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (x1 <= x0) {
      if (s_ycol[x0] < 0.0f || s_ys[d] < s_ycol[x0]) s_ycol[x0] = s_ys[d];
      continue;
    }
    const float inv = 1.0f / (float)(x1 - x0);
    for (int x = x0; x <= x1; ++x) {
      const float yy = s_ys[d] + (s_ys[d + 1] - s_ys[d]) * ((float)(x - x0) * inv);
      if (s_ycol[x] < 0.0f || yy < s_ycol[x]) s_ycol[x] = yy;
    }
  }
  /* 补齐没有折线经过的列 (对称模式的中缝与两端各留几个像素) */
  float lastY = -1.0f;
  for (int x = 0; x < w; ++x) {
    if (s_ycol[x] >= 0.0f) lastY = s_ycol[x];
    else if (lastY >= 0.0f) s_ycol[x] = lastY;
  }
  lastY = -1.0f;
  for (int x = w - 1; x >= 0; --x) {
    if (s_ycol[x] >= 0.0f) lastY = s_ycol[x];
    else if (lastY >= 0.0f) s_ycol[x] = lastY;
  }

  /* 折线下方: 极低透明度的暗青渐变 (18% -> 12%) */
  for (int x = 0; x < w; ++x) {
    int yTop = (int)(s_ycol[x] + 0.5f);
    if (yTop < 0) yTop = 0;
    if (yTop > h - 1) yTop = h - 1;
    const int depth = h - 1 - yTop;
    if (depth <= 0) continue;
    const float inv = (float)(kFillRampN - 1) / (float)depth;
    for (int y = yTop; y < h; ++y) {
      int idx = (int)((float)(y - yTop) * inv);
      if (idx < 0) idx = 0;
      if (idx >= kFillRampN) idx = kFillRampN - 1;
      buf[(size_t)y * w + x] = s_fillRamp[idx];
    }
  }

  /*
   * 暗灰青虚线网格: 水平 dB 刻度 (0/-20/-40/-60) + 垂直频率刻度。
   * 网格画在填充之上 (RGB565 没有 alpha), 这样半透明填充也压不住刻度线。
   */
  const uint16_t cGrid = swap565v(COLOR_SDR_GRID);
  /* 四级 dB 网格 (0/-20/-40/-60); ui.cpp 那边同位置的标签会自动跳过挨太近的 */
  const int dbLevels[4] = { 0, -20, -40, -60 };
  for (int k = 0; k < 4; ++k) {
    const float lvl = scopemap::height_level((float)dbLevels[k]);
    const int y = (int)((1.0f - lvl) * span + 0.5f);
    if (y < 0 || y >= h) continue;
    for (int x = 0; x < w; ++x) {
      if (((x + k) / 3) & 1) continue;          /* 3 实 3 虚 */
      buf[(size_t)y * w + x] = cGrid;
    }
  }
  const float gridHz[5] = { 100.0f, 1000.0f, 3000.0f, 10000.0f, 20000.0f };
  for (int k = 0; k < 5; ++k) {
    const float p = scopemap::freq_pos(gridHz[k]);
    float gx[2];
    int ng = 1;
    if (SPEC_SYMMETRIC) {
      gx[0] = cxf * (1.0f - p);
      gx[1] = cxf * (1.0f + p);
      ng = (p < 0.01f) ? 1 : 2;                /* 中点那条只画一次 */
    } else {
      gx[0] = p * (float)(w - 1);
    }
    for (int g = 0; g < ng; ++g) {
      const int x = (int)(gx[g] + 0.5f);
      if (x < 0 || x >= w) continue;
      for (int y = 0; y < h; ++y) {
        if (((y + k) / 3) & 1) continue;
        buf[(size_t)y * w + x] = cGrid;
      }
    }
  }

  /* V1.0.49: 柱状频谱 (叠在网格之上、折线之下) */
  render_bars(buf, w, h);

  /*
   * V1.0.57: **不再画折线轮廓线** (那根压在柱顶上的 2px 亮青浅蓝线)。
   * 用户实机判定: 上方区域要**只有竖条** —— 柱子本身就是频谱形状,
   * 顶上再压一根线反而多余。V1.0.56 已经去掉峰值保持线(1px 浅色台阶线),
   * 本版再去掉这根折线线 -> 上方 = 竖条 + 填充 + 虚线网格, 没有多余的线。
   */

  /*
   * V1.0.56: **不再画峰值保持线** (原来那条 1px 浅色台阶线)。
   * 用户实机判定: 它压在柱状谱顶上, 影响整体观感。
   * 只删「画线」这一步 —— s_peak / s_yp 的峰值状态与 [SPEC] 行的
   * peak= 分桶统计**照旧保留**, 判据与诊断输出口径零改动。
   */

  /* 推送: 缓冲里已经是 swap565 线序, 用普通 uint16_t* 传 (项目既有约定) */
  g_gfx->pushImage(s_traceX, s_traceY, s_traceW, s_traceH, s_trace);
}

/*
 * V1.0.55 下半区: 弧形动态频谱 (Curved Arc Spectrum)
 * ---------------------------------------------------------------
 *  - 结构: 43 根竖向细长条, 沿**对称频率轴**排布 (中点=100Hz, 两端=20kHz),
 *    上下**严格镜像对称** (中缝 2px);
 *  - 轮廓: 每根长度 = 该频带真实电平 x 弧形包络 (cos 型, 中间饱满两侧收窄),
 *    所以整体轮廓是一条柔和弧形;
 *  - 数据: 复用**已有的** 96 个对数频带 (audio::scope::spectrum 的输出),
 *    取慢速包络 -> 零新增 FFT、零新增数据通路;
 *  - 质感: 砖块虚线 (5px 一循环, 前 3px 实) + 沿条长亮度衰减, 不发光;
 *  - 配色: 深蓝 -> 中蓝 -> 冰蓝, 最强 1~2 根点蓝紫;
 *  - 只重画这一小块 (430x54) 再局部 pushImage, 不整屏刷新。
 */
void update_arc(uint32_t dtms) {
  (void)dtms;
  if (!s_low || !g_gfx || !s_slow) return;

  /* 1) 每个弧位对应的频带电平 (慢速包络 -> 0..1), 并找出最强与次强 */
  float u[kArcCount];
  float u1 = -1.0f, u2 = -1.0f;
  int i1 = -1, i2 = -1;
  const int axisW = (kArcCount - 1) * kArcPitch + kArcW;
  for (int i = 0; i < kArcCount; ++i) {
    const int cx = i * kArcPitch + kArcW / 2;
    const float hz = scopemap::pos_freq(scopemap::sym_u(cx, axisW));
    const float fb = scopemap::band_index(hz, kBars);
    int i0 = (int)floorf(fb);
    float fr = fb - (float)i0;
    if (i0 < 0) { i0 = 0; fr = 0.0f; }
    if (i0 > kBars - 2) { i0 = kBars - 2; fr = 1.0f; }
    const float db = s_slow[i0] * (1.0f - fr) + s_slow[i0 + 1] * fr;
    /* 真实音频驱动: 没拿到过真实频谱前不画弧 (上方柱状谱的随机兜底不往弧形里灌) */
    const float v = s_realMode ? arc_level(db) : 0.0f;
    u[i] = v;
    if (v > u1) { u2 = u1; i2 = i1; u1 = v; i1 = i; }
    else if (v > u2) { u2 = v; i2 = i; }
  }

  /* 2) 底色 */
  const uint16_t bg = swap565v(COLOR_BG);
  for (int i = 0, n = s_lowW * s_lowH; i < n; ++i) s_low[i] = bg;

  /* 3) 逐根画 (上下严格镜像) */
  const int seam = kArcSeam / 2;
  const int maxHalf = (s_lowH / 2) - seam - 1;
  if (maxHalf < 3) return;
  const int total = (kArcCount - 1) * kArcPitch + kArcW;
  int x0 = (s_lowW - total) / 2;
  if (x0 < 0) x0 = 0;
  const int mid = s_lowH / 2;
  for (int i = 0; i < kArcCount; ++i) {
    const float env = arc_env(i, kArcCount);
    int half = (int)(u[i] * env * (float)maxHalf + 0.5f);
    if (half < 2) half = 2;
    if (half > maxHalf) half = maxHalf;
    const bool accent = (i == i1 || i == i2);
    const uint16_t base = arc_color(u[i], accent);
    /* V1.0.58: 弧条外端 2px 用热端色 (高一档) -> 每根条自带一层层次 */
    const uint16_t hot = accent ? COLOR_LAVA_LIME : lava_tier_hot(u[i]);
    const int x = x0 + i * kArcPitch;
    for (int k = 0; k < half; ++k) {
      if ((k % kArcDash) >= 3) continue;         /* 砖块虚线 */
      const float f = 1.0f - kArcFall * ((float)k / (float)(half > 1 ? (half - 1) : 1));
      const uint16_t cc = swap565v(scale565((k < 2) ? hot : base, f));
      const int yu = mid - seam - 1 - k;
      const int yd = mid + seam + k;
      uint16_t* ru = s_low + (size_t)yu * s_lowW;
      uint16_t* rd = s_low + (size_t)yd * s_lowW;
      for (int dx = 0; dx < kArcW; ++dx) { ru[x + dx] = cc; rd[x + dx] = cc; }
    }
  }

  /* 4) 局部刷新: 只推下半区这一块 (不是整屏) */
  g_gfx->pushImage(s_lowX, s_lowY, s_lowW, s_lowH, s_low);
}
void clear_arc() {
  if (!s_low) return;
  const uint16_t c0 = swap565v(COLOR_BG);
  for (int i = 0, n = s_lowW * s_lowH; i < n; ++i) s_low[i] = c0;
  /* 注意: 不清慢速包络 —— 轮廓要跨 invalidate 保留, 否则每次主界面重画
   * 都会让弧形从最暗重新长一遍。 */
}

void clear_trace() {
  if (!s_trace) return;
  const uint16_t bg = swap565v(COLOR_SDR_BG);
  for (int i = 0, n = s_traceW * s_traceH; i < n; ++i) s_trace[i] = bg;
}

/*
 * 优先放 PSRAM: 内部堆只剩 ~96KB 余量, 不能拿来做纹理缓冲。
 *
 * V1.0.54: 瀑布的"每列 EMA" (kMaxW 个 float = 2KB) 已经不需要了;
 * V1.0.55: 换成弧形用的慢速包络 (kBars 个 float = 384B) —— PSRAM 净减约 1.6KB。
 */
bool alloc_buffers(bool reTrace, bool reLow) {
  if (!s_traceW || !s_traceH || !s_lowW || !s_lowH) return false;
  /* 状态数组 (ycol) 按 kMaxW 静态分配, 宽度超了就别越界写 */
  if (s_traceW > kMaxW || s_lowW > kMaxW) {
    LOG_PRINTF("[VIS] 绘图区宽度超过 %d, 状态数组放不下", kMaxW);
    return false;
  }

  /* 状态块: env/tgt/peak/noise (4*kBars) + xs/ys/yp (3*2*kBars) + ycol (kMaxW)
   * + barEma (kMaxBars) + slow (kBars: 下半区弧形用的慢速包络) */
  if (!s_env) {
    const size_t nf = (size_t)kBars * 10 + (size_t)kMaxW + (size_t)kMaxBars;
    const size_t ns = (size_t)kBars;      /* 慢速包络 (下半区弧形用) */
    s_env = (float*)heap_caps_malloc((nf + ns) * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_env) {
      LOG_PRINTF("[VIS] 状态块申请失败 (%u 字节)", (unsigned)((nf + ns) * sizeof(float)));
      return false;
    }
    s_tgt   = s_env + kBars;
    s_peak  = s_env + kBars * 2;
    s_noise = s_env + kBars * 3;
    s_xs    = s_env + kBars * 4;        /* 2*kBars */
    s_ys    = s_env + kBars * 6;        /* 2*kBars */
    s_yp    = s_env + kBars * 8;        /* 2*kBars */
    s_ycol  = s_env + kBars * 10;
    s_barEma = s_env + kBars * 10 + kMaxW;   /* 柱状频谱的帧间 EMA */
    s_slow    = s_env + nf;                  /* 下半区弧形: 慢速包络 */
    memset(s_env, 0, (nf + ns) * sizeof(float));
    for (int i = 0; i < kBars; ++i) {
      s_env[i]   = (float)SCOPE_NOISE_DB;
      s_tgt[i]   = (float)SCOPE_NOISE_DB;
      s_peak[i]  = (float)SCOPE_NOISE_DB;
      s_noise[i] = 0.0f;          /* 像素抖动偏移 */
    }
    for (int i = 0; i < kMaxBars; ++i) s_barEma[i] = (float)SCOPE_NOISE_DB;
    for (int i = 0; i < kBars; ++i) s_slow[i] = (float)SCOPE_NOISE_DB;
  }

  const size_t tb = (size_t)s_traceW * s_traceH * sizeof(uint16_t);
  const size_t lb = (size_t)s_lowW * s_lowH * sizeof(uint16_t);
  if (reTrace && s_trace) { heap_caps_free(s_trace); s_trace = nullptr; }
  if (reLow  && s_low)   { heap_caps_free(s_low);   s_low   = nullptr; }
  if (!s_trace) {
    s_trace = (uint16_t*)heap_caps_malloc(tb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_trace) { LOG_PRINTF("[VIS] 折线图缓冲申请失败 (%u 字节)", (unsigned)tb); return false; }
  }
  if (!s_low) {
    s_low = (uint16_t*)heap_caps_malloc(lb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_low) { LOG_PRINTF("[VIS] 下半区动态条缓冲申请失败 (%u 字节)", (unsigned)lb); return false; }
  }
  LOG_PRINTF("[VIS] 纹理缓冲 折线=%u 下半区=%u 字节 (PSRAM)", (unsigned)tb, (unsigned)lb);
  clear_trace();
  clear_arc();
  return true;
}

} // namespace

namespace uivis {

void begin(LGFX* gfx) {
  g_gfx = gfx;
  build_fill_ramp();
  s_ready = true;
}

void set_layout(int traceX, int traceY, int traceW, int traceH,
                int lowX, int lowY, int lowW, int lowH) {
  bool unchanged = (traceX == s_traceX && traceY == s_traceY && traceW == s_traceW &&
                    traceH == s_traceH && lowX == s_lowX && lowY == s_lowY &&
                    lowW == s_lowW && lowH == s_lowH);
  if (unchanged) return;          /* 布局没变就不重画, 免得纹理被清掉 */
  const bool reTrace = (traceW != s_traceW || traceH != s_traceH);
  const bool reLow   = (lowW  != s_lowW  || lowH != s_lowH);
  s_traceX = traceX; s_traceY = traceY; s_traceW = traceW; s_traceH = traceH;
  s_lowX = lowX; s_lowY = lowY; s_lowW = lowW; s_lowH = lowH;
  alloc_buffers(reTrace, reLow);
  invalidate();
}

void set_playing(bool playing) {
  s_playing = playing;
}

void set_level(uint8_t level) {
  s_level = level;
}

void invalidate() {
  clear_trace();
  clear_arc();
}

void tick(uint32_t now) {
  if (!g_gfx || !s_ready) return;
  if (now - s_lastTrace >= kTracePeriodMs) {
    uint32_t dt = now - s_lastTrace;
    s_lastTrace = now;
    update_spectrum(dt);
    render_trace();
  }
  if (now - s_lastLow >= kLowPeriodMs) {
    uint32_t dt = now - s_lastLow;
    s_lastLow = now;
    update_arc(dt);
  }
}

void release() {
  if (s_trace) { heap_caps_free(s_trace); s_trace = nullptr; }
  if (s_low)  { heap_caps_free(s_low);  s_low  = nullptr; }
  if (s_env)   { heap_caps_free(s_env);   s_env   = nullptr; }
  s_tgt = s_peak = s_noise = s_xs = s_ys = s_yp = s_ycol = nullptr;
  s_barEma = nullptr;
  s_slow = nullptr;        /* 与 s_env 同一块, 不单独 free */
  s_ready = false;
}

} // namespace uivis
