#include "audio_scope.h"

#include <math.h>
#include <string.h>

#include "log.h"
#include "radio_config.h"

namespace {

constexpr int      kBlock   = 512;    /* FFT 点数 */
constexpr int      kSlots   = 3;      /* 环形槽位: 1 个正在写 + 2 个可读 */
constexpr uint32_t kLiveMax = kSlots - 1;   /* 最多同时保留几块已就绪数据 */
constexpr float    kPi      = 6.2831853f;

/*
 * PCM 环形缓冲 (音频任务写, UI 线程读)。
 * 单生产者 / 单消费者, 无锁, 不阻塞音频任务。
 *
 * 三个单调计数器 (避免读写指针竞争):
 *   s_produced : 生产者完成过的块数 (只有生产者写)
 *   s_dropped  : 生产者丢掉的旧块数 (只有生产者写)
 *   s_consumed : 消费者读走的块数 (只有消费者写)
 * 第 n 块 (1 起) 存放在 s_ring[(n-1) % kSlots]。
 *
 * 生产者只往"当前正在填的槽位"写, 该槽位在填满前不可能是已就绪块;
 * 消费者取最新的块 (s_produced-1), 该块在生产者填下一块之前不会被覆盖;
 * 真发生覆盖时 (生产者在这 512 次拷贝期间又完成了一块), 计数会变化,
 * 消费者检测到后重拷一次 —— 因此 UI 永远不会读到"半写"的块。
 */
int16_t s_ring[kSlots][kBlock];
volatile uint32_t s_produced = 0;
volatile uint32_t s_dropped  = 0;
volatile uint32_t s_consumed = 0;
int      s_fill     = 0;    /* 生产者私有: 当前块已填样本数 */
int      s_writeIdx = 0;    /* 生产者私有: 正在填的槽位 */
volatile bool s_hasAudio = false;

/* FFT 工作区 (512 点复数) */
float s_re[kBlock];
float s_im[kBlock];

/* Q15 Hann 窗 (1KB), 降低频谱泄漏 */
uint16_t s_win[kBlock];


/* 基 2 FFT (迭代, 位反转 + 蝶形) */
void fft512(float* re, float* im) {
  const int N = kBlock;
  for (int i = 1, j = 0; i < N; i++) {
    int bit = N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      float t = re[i]; re[i] = re[j]; re[j] = t;
      t = im[i]; im[i] = im[j]; im[j] = t;
    }
  }
  for (int len = 2; len <= N; len <<= 1) {
    const int half = len >> 1;
    const float ang = -kPi / (float)len;
    const float wr = cosf(ang), wi = sinf(ang);
    for (int i = 0; i < N; i += len) {
      float cr = 1.0f, ci = 0.0f;
      for (int k = 0; k < half; ++k) {
        const float ur = re[i + k], ui = im[i + k];
        const float xr = re[i + k + half], xi = im[i + k + half];
        const float vr = xr * cr - xi * ci;
        const float vi = xr * ci + xi * cr;
        re[i + k] = ur + vr;      im[i + k] = ui + vi;
        re[i + k + half] = ur - vr; im[i + k + half] = ui - vi;
        const float ncr = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = ncr;
      }
    }
  }
}

} // namespace

namespace scope {

void begin() {
  memset(s_ring, 0, sizeof(s_ring));
  memset(s_re, 0, sizeof(s_re));
  memset(s_im, 0, sizeof(s_im));
  s_produced = s_dropped = s_consumed = 0;
  s_fill = 0;
  s_writeIdx = 0;
  s_hasAudio = false;
  for (int i = 0; i < kBlock; ++i) {
    const float w = 0.5f - 0.5f * cosf(kPi * (float)i / (float)(kBlock - 1));
    s_win[i] = (uint16_t)(w * 32767.0f);
  }
}

/*
 * 音频任务热路径: 只做 "单声道化 + 存样本", 不做任何浮点/三角运算,
 * 不在这里做 FFT (FFT 在 UI 线程按需做), 不阻塞。
 */
void feed(const int16_t* pcm, int frames, int channels) {
  if (!pcm || frames <= 0) return;
  const int ch = (channels >= 2) ? 2 : 1;
  for (int i = 0; i < frames; i++) {
    int16_t v;
    if (ch == 2) v = (int16_t)(((int32_t)pcm[2 * i] + pcm[2 * i + 1]) >> 1);
    else v = pcm[i];
    s_ring[s_writeIdx][s_fill++] = v;
    if (s_fill >= kBlock) {
      s_fill = 0;
      s_writeIdx = (s_writeIdx + 1) % kSlots;
      s_produced++;
      /*
       * UI 消费不过来时丢掉最老的块 (只动计数器, 不阻塞, 不覆盖正在写的槽位)。
       * 始终保留 kLiveMax 块, 其中最新一块留给消费者。
       */
      const uint32_t live = s_produced - s_dropped - s_consumed;
      if (live > kLiveMax) {
        s_dropped = s_produced - s_consumed - kLiveMax;
      }
      s_hasAudio = true;
    }
  }
}

bool hasAudio() { return s_hasAudio; }

bool spectrum(uint8_t* out, int bins, uint32_t sampleRate) {
  if (!s_hasAudio || !out || bins <= 0) return false;

  /*
   * 取最新一块。拷贝过程中如果生产者又完成了一块 (计数变化),
   * 说明槽位可能已被覆盖, 重来一次 —— 绝不让 UI 读到半写的块。
   */
  bool locked = false;
  for (int attempt = 0; attempt < 4 && !locked; ++attempt) {
    const uint32_t p = s_produced;
    if (p == 0 || p == s_consumed) return false;   /* 没有新块 */
    const int idx = (int)((p - 1) % kSlots);
    for (int i = 0; i < kBlock; ++i) {
      s_re[i] = (float)(((int32_t)s_ring[idx][i] * (int32_t)s_win[i]) >> 15);
      s_im[i] = 0.0f;
    }
    if (s_produced == p) { s_consumed = p; locked = true; }
  }
  if (!locked) return false;

  fft512(s_re, s_im);



  /* 幅度 -> dBFS, 并按 100Hz~20kHz 对数频带聚合 */
  const float binHz = (float)(sampleRate ? sampleRate : 48000) / (float)kBlock;
  const int maxBin = kBlock / 2 - 1;

  /*
   * 先把每个 FFT bin 的幅度换算成 dBFS。
   * s_re 在 FFT 之后就没用了, 直接原地改写成 dB 值 —— 不新增任何内存。
   */
  for (int k = 0; k <= maxBin; k++) {
    const float mag = sqrtf(s_re[k] * s_re[k] + s_im[k] * s_im[k]);
    /*
     * V1.0.29b **根因修复**: 幅度必须再除一次满刻度 32768 才算 dBFS。
     *
     * 推导: x[n] = A*sin(...), Hann 窗 (峰值 1, Σw ≈ N/2), 未归一化 DFT
     *   -> |X[k0]| ≈ (A/2) * (N/2) = A * N / 4
     *   -> mag * 4 / N == A  (A 是**峰值幅度, 单位还是 int16 LSB**, 0..32767)
     * 老代码在这里就 return 了: amp = A(LSB), 接着 "if (amp > 1.0) amp = 1.0"
     *   -> 只要幅度超过 **1 个 LSB** 就被压成 1.0 -> 20*log10(1.0) = **0.0 dBFS**
     *   -> 整条 dB 标尺偏高 20*log10(32768) = **90.31 dB**, 所有有内容的频带
     *      全部顶到 0 dBFS —— 这才是"频谱贴顶/发平"的真正原因,
     *      跟显示映射、DB_MIN/DB_MAX、GAIN 都没关系。
     * 修法: 再除一次 32768 (满刻度), dB 刻度才回到真正的 dBFS。
     */
    float amp = mag * 4.0f / (float)kBlock / 32768.0f;   /* Hann 相干增益 0.5 + 满刻度归一 */
    if (amp > 1.0f) amp = 1.0f;
    s_re[k] = 20.0f * log10f(amp + 1e-7f);      /* 约 -140..0 dBFS */
  }

  for (int b = 0; b < bins; b++) {
    /* 频带边界: 100Hz * 200^(b/bins) -> 100Hz * 200^((b+1)/bins) */
    const float f0 = 100.0f * powf(200.0f, (float)b / (float)bins);
    const float f1 = 100.0f * powf(200.0f, (float)(b + 1) / (float)bins);
    int k0 = (int)(f0 / binHz);
    int k1 = (int)(f1 / binHz);
    if (k0 < 1) k0 = 1;
    if (k1 < k0) k1 = k0;
    if (k1 > maxBin) k1 = maxBin;

    float db;
    if ((f1 - f0) < binHz) {
      /*
       * 频带比 FFT 分辨率还窄 (低频区常见): 在相邻两个 bin 之间线性插值。
       * 直接取整 bin 会让低频变成一串重复台阶, 插值后才是连续的锯齿曲线。
       */
      const float fc = 0.5f * (f0 + f1);
      const float pos = fc / binHz;
      int i0 = (int)pos;
      float fr = pos - (float)i0;
      if (i0 < 1) { i0 = 1; fr = 0.0f; }
      if (i0 > maxBin - 1) { i0 = maxBin - 1; fr = 1.0f; }
      db = s_re[i0] + (s_re[i0 + 1] - s_re[i0]) * fr;
    } else {
#if SCOPE_AGG_MAX
      /*
       * 取带内峰值 (SDR 常用的 peak 显示): 宽带里窄的谐波/音调不会被平均掉,
       * 呈现一根根针状尖峰, 而不是被摊平成一片平台。
       */
      db = s_re[k0];
      for (int k = k0 + 1; k <= k1; k++) {
        if (s_re[k] > db) db = s_re[k];
      }
#else
      db = 0.0f;
      for (int k = k0; k <= k1; k++) db += s_re[k];
      db /= (float)(k1 - k0 + 1);
#endif
    }

    float v = db + 100.0f;                             /* -100dB..0dB -> 0..100 */
    if (v < 0.0f) v = 0.0f;
    if (v > 100.0f) v = 100.0f;
    out[b] = (uint8_t)v;
  }
  return true;
}

} // namespace scope
