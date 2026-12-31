#include "pcm_ring.h"

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "log.h"
#include "radio_config.h"

namespace {

SemaphoreHandle_t s_lock = nullptr;
int16_t*  s_buf = nullptr;
uint32_t  s_physCapFrames = 0;   /* PSRAM 物理分配帧数 (一次分配到位) */
uint32_t  s_capFrames = 0;       /* 逻辑硬容量 = 采样率 x 当前路径容量秒数 */
uint32_t  s_hwmFrames = 0;       /* 逻辑软高水位 = 采样率 x 当前路径高水位秒数 */
uint32_t  s_capSec = PCM_RING_CAP_SECONDS_MP3;   /* V1.0.43: 当前路径的容量秒数 (默认取 MP3 那套) */
uint32_t  s_hwmSec = PCM_RING_HWM_SECONDS_MP3;   /* V1.0.43: 当前路径的软高水位秒数 */
uint32_t  s_count = 0;           /* 当前缓存帧数 */
uint32_t  s_head = 0;            /* 读指针 (帧) */
uint32_t  s_tail = 0;            /* 写指针 (帧) */
uint32_t  s_rate = 44100;        /* 缓冲内数据的采样率 */
uint32_t  s_primeMs = 0;         /* 预缓冲门控 (毫秒) */
bool      s_started = false;
TaskHandle_t s_producerTask = nullptr;

volatile uint32_t s_underruns = 0;      /* 累计欠载 (起播瞬间清零) */
volatile uint32_t s_underrunsPlay = 0;  /* 播放期间欠载 (只在 started 状态下累加) */
volatile uint32_t s_waits = 0;
volatile uint32_t s_drops = 0;
volatile uint32_t s_droppedFrames = 0;
volatile uint32_t s_lastDropBuffered = 0;
volatile uint32_t s_lastDropWaitMs = 0;
volatile uint32_t s_conflicts = 0;
uint32_t  s_written = 0;
uint32_t  s_read = 0;

/* V1.0.36: 水位采样 (平均/峰值) —— 实际缓冲延迟的统计依据 */
uint64_t  s_levelSum = 0;
uint32_t  s_levelSamples = 0;
uint32_t  s_peakFrames = 0;
/* V1.0.38: 起播后最低水位 (帧) —— 判断 MP3 是不是水位见底导致卡顿 */
uint32_t  s_minFrames = 0xFFFFFFFFu;
/* V1.0.38: 环形写累计等待时长 (ms) —— 生产者被背压压住的总时间 */
volatile uint32_t s_waitMsTotal = 0;

/*
 * V1.0.35: 按当前采样率重算逻辑容量与软高水位。
 *   硬容量 = 采样率 x 当前路径容量秒数 (受物理分配限制);
 *   软高水位 = 采样率 x 当前路径高水位秒数 (不超过硬容量)。
 *   这样任何采样率下缓冲时长都是同一个秒数, 直播延迟不再随采样率放大。
 */
void apply_rate_limits() {
  if (s_physCapFrames == 0) return;
  uint64_t cap = (uint64_t)s_rate * (uint64_t)s_capSec;
  if (cap > (uint64_t)s_physCapFrames) cap = (uint64_t)s_physCapFrames;
  s_capFrames = (uint32_t)cap;
  uint64_t hwm = (uint64_t)s_rate * (uint64_t)s_hwmSec;
  if (hwm > (uint64_t)s_capFrames) hwm = (uint64_t)s_capFrames;
  s_hwmFrames = (uint32_t)hwm;
  /*
   * V1.0.40: 起播门槛按**实际高水位帧数**二次钳位。
   *   编译期常量只是近似 (采样率与路径都会变),
   *   门槛若触到实际高水位, 生产者会被限流器挡住而输出端又不起播 -> 死等。
   */
  if (s_primeMs > 0 && s_hwmFrames > 1) {
    uint32_t needFrames = (uint32_t)((uint64_t)s_rate * s_primeMs / 1000ULL);
    if (needFrames >= s_hwmFrames) {
      uint32_t keep = s_hwmFrames - 1;
      s_primeMs = (uint32_t)((uint64_t)keep * 1000ULL / (s_rate ? s_rate : 1));
      LOG_PRINTF("[PCM] 起播预缓冲触及高水位 (%u 帧), 自动降到 %u ms\n",
                 (unsigned)s_hwmFrames, (unsigned)s_primeMs);
    }
  }
  /* 采样率变化后容量可能变小: 丢掉最旧的数据, 保证 count <= 硬容量 */
  if (s_count > s_capFrames) {
    uint32_t excess = s_count - s_capFrames;
    s_head = (s_head + excess) % s_capFrames;
    s_count -= excess;
  }
}

} // namespace

namespace pcmring {

bool begin(uint32_t physCapFrames) {
  if (s_lock) return s_buf != nullptr;
  s_lock = xSemaphoreCreateMutex();
  if (!s_lock) {
    LOG_PRINTLN("[PCM] 环形互斥量创建失败");
    return false;
  }
  /*
   * PSRAM 不足时逐级降级: 100% -> 62% -> 37% -> 18%
   * (相对 PCM_RING_PHYS_SECONDS 的物理容量), 每级都打日志。
   */
  static const uint8_t kRatio[4] = { 100, 62, 37, 18 };
  s_buf = nullptr;
  for (int i = 0; i < 4; ++i) {
    uint32_t frames = (uint32_t)((uint64_t)physCapFrames * kRatio[i] / 100);
    if (frames < 4096) frames = 4096;
    size_t bytes = (size_t)frames * 2 * sizeof(int16_t);
    s_buf = (int16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_buf) {
      s_physCapFrames = frames;
      LOG_PRINTF("[PCM] 环形缓冲物理 %u 帧 x 立体声 = %u KB (PSRAM, 目标 %u%%)\n",
                 (unsigned)frames, (unsigned)(bytes / 1024), (unsigned)kRatio[i]);
      break;
    }
  }
  if (!s_buf) {
    LOG_PRINTLN("[PCM] PSRAM 环形缓冲分配失败");
    return false;
  }
  s_count = 0;
  s_head = 0;
  s_tail = 0;
  s_started = false;
  s_underruns = 0;
  s_waits = 0;
  s_drops = 0;
  s_droppedFrames = 0;
  s_lastDropBuffered = 0;
  s_lastDropWaitMs = 0;
  s_conflicts = 0;
  s_written = 0;
  s_read = 0;
  apply_rate_limits();
  LOG_PRINTF("[PCM] 容量按时间定容: 硬上限 %u 秒 / 软高水位 %u 秒 (当前采样率 %u Hz)\n",
             (unsigned)s_capSec, (unsigned)s_hwmSec, (unsigned)s_rate);
  return true;
}

void end() {
  if (s_buf) {
    heap_caps_free(s_buf);
    s_buf = nullptr;
  }
  if (s_lock) {
    vSemaphoreDelete(s_lock);
    s_lock = nullptr;
  }
  s_physCapFrames = 0;
  s_capFrames = 0;
  s_hwmFrames = 0;
  s_count = 0;
}

bool ready() { return s_buf != nullptr && s_lock != nullptr; }

bool write(const int16_t* pcm, int frames, int channels, unsigned waitMs) {
  if (!s_buf || !s_lock || !pcm || frames <= 0) return false;
  if (channels < 1) channels = 1;
  if (channels > 2) channels = 2;
  /*
   * 生产者校验: 只允许登记过的那个任务写。
   * HLS(radio_hls) 与 MP3(radio_play) 互斥, 万一同时写会把两路音频混在一起。
   */
  if (s_producerTask) {
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (self != s_producerTask) {
      s_conflicts = s_conflicts + 1;
      if (s_conflicts <= 3 || (s_conflicts % 50) == 0) {
        LOG_PRINTF("[PCM] 生产者冲突: 当前任务不是登记的生产者, 拒绝写入 (累计 %u 次)\n",
                   (unsigned)s_conflicts);
      }
      return false;
    }
  }
  unsigned long t0 = millis();
  bool waited = false;
  for (;;) {
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
      /*
       * V1.0.35: 软高水位限流 —— 水位到高水位就不再收, 等输出端放出来。
       *   这就是"生产者突发"的对症药: 以前生产者一口气灌满整个缓冲,
       *   稳态水位顶在硬容量上 (直播延迟 = 整个缓冲时长);
       *   现在水位被压在高水位, 直播延迟 = 高水位秒数, 与采样率无关。
       */
      uint32_t space = (s_count < s_hwmFrames) ? (s_hwmFrames - s_count) : 0;
      if ((uint32_t)frames <= space) {
        uint32_t t = s_tail;
        for (int i = 0; i < frames; ++i) {
          int16_t l, r;
          if (channels == 2) {
            l = pcm[2 * i];
            r = pcm[2 * i + 1];
          } else {
            l = pcm[i];
            r = pcm[i];
          }
          s_buf[2 * t] = l;
          s_buf[2 * t + 1] = r;
          t++;
          if (t >= s_physCapFrames) t = 0;
        }
        s_tail = t;
        s_count += (uint32_t)frames;
        s_written += (uint32_t)frames;
        xSemaphoreGive(s_lock);
        return true;
      }
      /* 水位到顶: 记下现场, 供丢弃时打日志 */
      s_lastDropBuffered = s_count;
      xSemaphoreGive(s_lock);
    }
    /* 等输出端腾空间 (绝不覆盖未播放的数据) */
    if (!waited) {
      waited = true;
      s_waits = s_waits + 1;
    }
    unsigned long waitedMs = millis() - t0;
    s_waitMsTotal += (uint32_t)waitedMs;   /* V1.0.38: 累计背压等待时长 */
    if (waitedMs >= waitMs) {
      s_drops = s_drops + 1;
      s_droppedFrames += (uint32_t)frames;
      s_lastDropWaitMs = (uint32_t)waitedMs;
      if (s_drops <= 3 || (s_drops % 20) == 0) {
        uint32_t r = s_rate;
        LOG_PRINTF("[PCM] 高水位等待超时丢弃 %d 帧 (水位=%u 帧/%.2f 秒, 高水位=%u 帧/%.2f 秒, 采样率=%u, 等待=%u ms, 累计丢弃=%u 帧, 等待次数=%u)\n",
                   frames, (unsigned)s_lastDropBuffered,
                   (double)s_lastDropBuffered / (r ? (double)r : 1.0),
                   (unsigned)s_hwmFrames,
                   (double)s_hwmFrames / (r ? (double)r : 1.0),
                   (unsigned)r, (unsigned)waitedMs, (unsigned)s_droppedFrames,
                   (unsigned)s_waits);
      }
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

int read(int16_t* dst, int maxFrames) {
  if (!s_buf || !s_lock || !dst || maxFrames <= 0) return 0;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return 0;
  uint32_t n = s_count;
  if (n > (uint32_t)maxFrames) n = (uint32_t)maxFrames;
  uint32_t h = s_head;
  for (uint32_t i = 0; i < n; ++i) {
    dst[2 * i] = s_buf[2 * h];
    dst[2 * i + 1] = s_buf[2 * h + 1];
    h++;
    if (h >= s_physCapFrames) h = 0;
  }
  s_head = h;
  s_count -= n;
  s_read += n;
  xSemaphoreGive(s_lock);
  return (int)n;
}

bool unread(const int16_t* data, int frames) {
  if (!s_buf || !s_lock || !data || frames <= 0) return false;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return false;
  if (s_count + (uint32_t)frames > s_physCapFrames) {
    xSemaphoreGive(s_lock);
    return false;
  }
  uint32_t h = (s_head + s_physCapFrames - (uint32_t)frames) % s_physCapFrames;
  for (int i = 0; i < frames; ++i) {
    s_buf[2 * h] = data[2 * i];
    s_buf[2 * h + 1] = data[2 * i + 1];
    h++;
    if (h >= s_physCapFrames) h = 0;
  }
  s_head = (s_head + s_physCapFrames - (uint32_t)frames) % s_physCapFrames;
  s_count += (uint32_t)frames;
  xSemaphoreGive(s_lock);
  return true;
}

size_t bufferedFrames() {
  if (!s_lock) return 0;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return 0;
  size_t n = s_count;
  xSemaphoreGive(s_lock);
  return n;
}

size_t freeFrames() {
  if (!s_lock) return 0;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return 0;
  size_t n = s_physCapFrames - s_count;
  xSemaphoreGive(s_lock);
  return n;
}

size_t capacityFrames() { return s_capFrames; }
uint32_t hwmFrames() { return s_hwmFrames; }
uint32_t capacitySeconds() { return s_capSec; }
uint32_t hwmSeconds() { return s_hwmSec; }

/*
 * V1.0.43: 按路径设置容量与软高水位 (秒) —— HLS / MP3 各一套, 互不覆盖。
 *   HLS: 容量 4 秒 / 高水位 4 秒 (B 档实测)
 *   MP3: 容量 6 秒 / 高水位 6 秒 (4 秒起播门槛需要高水位 > 4.5 秒)
 *   两条路径各在自己起播时调一次, 后调的覆盖先调的。
 */
void setLimits(uint32_t capSec, uint32_t hwmSec) {
  if (capSec == 0) capSec = 1;
  if (hwmSec == 0) hwmSec = 1;
  if (hwmSec > capSec) hwmSec = capSec;
  s_capSec = capSec;
  s_hwmSec = hwmSec;
  if (!s_lock) return;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) return;
  apply_rate_limits();
  xSemaphoreGive(s_lock);
}

/*
 * V1.0.44: 容量/高水位/门槛一次性原子设置 (说明见 pcm_ring.h)。
 *   全程持有环形互斥量, 不存在"新容量已生效但旧门槛还在"的中间态。
 */
void configure(uint32_t capSec, uint32_t hwmSec, uint32_t primeMs) {
  if (capSec == 0) capSec = 1;
  if (hwmSec == 0) hwmSec = 1;
  if (hwmSec > capSec) hwmSec = capSec;
  /* 门槛必须严格小于软高水位 (留 500 ms 余量), 否则生产者会被限流器挡住而输出端不起播 */
  uint32_t hwmMs = hwmSec * 1000u;
  if (primeMs >= hwmMs) primeMs = (hwmMs > 500u) ? (hwmMs - 500u) : hwmMs;
  if (!s_lock) {
    s_capSec = capSec;
    s_hwmSec = hwmSec;
    s_primeMs = primeMs;
    return;
  }
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) return;
  s_capSec = capSec;
  s_hwmSec = hwmSec;
  s_primeMs = primeMs;
  apply_rate_limits();   /* 再按实际帧数钳一次 (应该不会触发) */
  xSemaphoreGive(s_lock);
}

void flush() {
  if (!s_lock) return;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) return;
  s_count = 0;
  s_head = 0;
  s_tail = 0;
  xSemaphoreGive(s_lock);
}

uint32_t rate() { return s_rate; }

void setRate(uint32_t r) {
  /* 采样率不变时不用重算 (feed_pcm 每次都会调) */
  if (!r || r == s_rate) return;
  s_rate = r;
  apply_rate_limits();
}

uint32_t primeMs() { return s_primeMs; }

void setPrimeMs(uint32_t ms) {
  /*
   * V1.0.40: 起播门槛必须**严格小于**软高水位, 否则永远攒不够。
   *   等于高水位时是临界状态: 生产者写到最后一批会被限流器挡住,
   *   而输出端又因为门控没过而不取数 -> 互相死等, 表现是"一直卡在预缓冲"。
   *   这里留 500 ms 余量, apply_rate_limits() 里还会按实际帧数再钳一次。
   */
  uint32_t hwmMs = hwmSeconds() * 1000u;
  if (ms >= hwmMs) ms = (hwmMs > 500u) ? (hwmMs - 500u) : hwmMs;
  s_primeMs = ms;
}

uint32_t primeSeconds() { return s_primeMs / 1000u; }

void setPrimeSeconds(uint32_t sec) { setPrimeMs(sec * 1000u); }

bool started() { return s_started; }

void setStarted(bool s) {
  if (s && !s_started) {
    /*
     * V1.0.37: 起播瞬间清零欠载计数。
     *   之前起播前/切台间隙环形空着的时间都被记成欠载 (开机第一行就能看到 872),
     *   拿它当"断音次数"会严重误判。起播后只统计真正的播放期欠载。
     */
    s_underruns = 0;
    s_underrunsPlay = 0;
  }
  s_started = s;
}

void setProducerTask(TaskHandle_t t) { s_producerTask = t; }
TaskHandle_t producerTask() { return s_producerTask; }
uint32_t producerConflicts() { return s_conflicts; }

/* ---- V1.0.36: 水位统计 (实际缓冲延迟) ---- */
void noteLevelSample(uint32_t frames) {
  s_levelSum += (uint64_t)frames;
  s_levelSamples++;
  if (frames > s_peakFrames) s_peakFrames = frames;
  /* V1.0.38: 只在起播后记录最低水位, 起播前的空转不算 */
  if (s_started && frames < s_minFrames) s_minFrames = frames;
}

uint32_t avgLevelFrames() {
  if (!s_levelSamples) return 0;
  return (uint32_t)(s_levelSum / (uint64_t)s_levelSamples);
}

uint32_t peakLevelFrames() { return s_peakFrames; }
uint32_t levelSamples() { return s_levelSamples; }
/* V1.0.38: 起播后最低水位; 从未起播过返回 0 */
uint32_t minLevelFrames() { return (s_minFrames == 0xFFFFFFFFu) ? 0 : s_minFrames; }

void resetLevelStats() {
  s_levelSum = 0;
  s_levelSamples = 0;
  s_peakFrames = 0;
  s_minFrames = 0xFFFFFFFFu;   /* V1.0.38 */
  s_waitMsTotal = 0;          /* V1.0.38 */
}

uint32_t underruns() { return s_underruns; }
uint32_t underrunsPlay() { return s_underrunsPlay; }
void noteUnderrun() {
  s_underruns = s_underruns + 1;
  /* 只有起播之后的空转才算"播放期间欠载" */
  if (s_started) s_underrunsPlay = s_underrunsPlay + 1;
}
uint32_t waits() { return s_waits; }
uint32_t waitMsTotal() { return s_waitMsTotal; }   /* V1.0.38 */
uint32_t drops() { return s_drops; }
uint32_t droppedFrames() { return s_droppedFrames; }
uint32_t lastDropBuffered() { return s_lastDropBuffered; }
uint32_t lastDropWaitMs() { return s_lastDropWaitMs; }
uint32_t writtenFrames() { return s_written; }
uint32_t readFrames() { return s_read; }

} // namespace pcmring
