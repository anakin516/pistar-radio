#include "diag.h"

#include <stdarg.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>
#include <esp_task_wdt.h>

/* IDF 的日志出口重定向 (esp_log_set_vprintf 返回旧的处理函数) */
#include <esp_log_write.h>

#include "log.h"
#include "store.h"

namespace {

volatile uint32_t g_step = 0;
char             g_note[40] = {0};
portMUX_TYPE     g_mux = portMUX_INITIALIZER_UNLOCKED;

uint32_t       g_savedStep = 0xFFFFFFFFu;
unsigned long  g_lastSaveMs = 0;

/*
 * 有界写: 只写"当前送得出去"的量, 绝不阻塞。
 * Serial 是 USB CDC (HWCDC), 宿主不读时它的 write() 最多自旋 2 秒,
 * 所以一定要用 availableForWrite() 先探空间。
 */
template <class T>
void writeBounded(T& p, const char* s, size_t n) {
  if (!p) return;
  int space = p.availableForWrite();
  if (space <= 0) return;
  size_t want = ((size_t)space < n) ? (size_t)space : n;
  if (want == 0) return;
  p.write((const uint8_t*)s, want);
}

/*
 * IDF 日志的出口。
 * 任务看门狗触发时 IDF 会打 "Task watchdog got triggered" 和 panic 回溯,
 * 这些默认只走 UART0 (CONFIG_ESP_CONSOLE_UART_DEFAULT=y), 插原生 USB 口
 * 的人根本看不到 -> 表现成"静默复位"。这里把 IDF 日志同时送到两路串口。
 * 注意: ISR 里绝对不能碰串口 (HWCDC 的 write 会拿互斥量), 所以 ISR 上下文
 * 直接丢弃, 免得 assert。
 */
int diag_vprintf(const char* fmt, va_list args) {
  if (xPortInIsrContext()) return 0;
  char buf[256];
  int n = vsnprintf(buf, sizeof(buf), fmt, args);
  if (n < 0) return 0;
  if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
  writeBounded(Serial, buf, (size_t)n);
  writeBounded(Serial0, buf, (size_t)n);
  return n;
}

void log_task(void* arg) {
  (void)arg;
  /* 新建任务默认不在 TWDT 里, 不要调 esp_task_wdt_delete 刷噪声 */
  unsigned long lastBeat = 0;
  for (;;) {
    /* 日志必须与主循环解耦: 主循环卡住时, 这里照样把日志送出去 */
    log_pump();

    /*
     * 步骤号落盘: 只在变化时写, 最多 1.5 秒一次。
     *
     * V1.0.47: 这里原来有个大坑 —— 播放时 g_step 在
     *   STEP_BODY(210) / STEP_DECODE(220) / STEP_I2S(230) 之间高频来回跳
     *   (取数 / 解码 / 写 I2S 各写一次), 于是"步骤号几乎每时每刻都在变",
     *   结果是**每 1.5 秒往 NVS 写一次 Flash**: 30 分钟轮就是 ~500 次写。
     *   既磨损 Flash, 也可能在 NVS 分区整理 (擦除扇区) 时把整机卡住几十毫秒
     *   —— 这正好能解释"与任务优先级无关的、周期性的 60~80 ms 卡顿"。
     * 现在把三个音频热路径步骤归并成一个桶 (STEP_I2S): 播放期间不再落盘,
     * 只有真正的里程碑步骤 (开机/连网/拉目录/打开流/解析域名/建连/切采样率/重连)
     * 才写。崩溃面包屑照样保留, 写入频率从 ~0.67 Hz 降到 ~0 Hz。
     */
    uint32_t st = g_step;
    if (st == diag::STEP_BODY || st == diag::STEP_DECODE || st == diag::STEP_I2S) st = diag::STEP_I2S;
    unsigned long now = millis();
    if (st != g_savedStep && (now - g_lastSaveMs) > 1500) {
      /*
       * V1.0.47: 自述写盘耗时 —— 某次写要几十毫秒 = 发生了 Flash 扇区擦除,
       * 那是能卡住整机 (含 I2S DMA 中断) 的元凶, 必须把证据留下来。
       */
      uint32_t t0 = (uint32_t)micros();
      bool okSave = store::set_diag_step(st);
      uint32_t dtMs = ((uint32_t)micros() - t0) / 1000u;
      if (okSave) {
        g_savedStep = st;
        g_lastSaveMs = now;
      }
      if (dtMs >= 15) {
        LOG_PRINTF("[NVS] 步骤落盘 step=%u 耗时=%u ms (慢写盘: 疑似 Flash 扇区擦除)\n",
                   (unsigned)st, (unsigned)dtMs);
      }
    }

    if (now - lastBeat >= 2000) {
      lastBeat = now;
      char note[40];
      portENTER_CRITICAL(&g_mux);
      memcpy(note, g_note, sizeof(note));
      portEXIT_CRITICAL(&g_mux);
      note[sizeof(note) - 1] = 0;
      LOG_PRINTF("[ALIVE] step=%u note=%s heap=%u\n",
                 (unsigned)st, note, (unsigned)ESP.getFreeHeap());
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

} // namespace

namespace diag {

void begin() {
  esp_log_set_vprintf(diag_vprintf);
  xTaskCreate(log_task, "radio_log", 4096, nullptr, 2, nullptr);
}

void set_step(uint32_t s) { g_step = s; }
uint32_t step() { return g_step; }

void set_note(const char* s) {
  portENTER_CRITICAL(&g_mux);
  if (!s) {
    g_note[0] = 0;
  } else {
    strncpy(g_note, s, sizeof(g_note) - 1);
    g_note[sizeof(g_note) - 1] = 0;
  }
  portEXIT_CRITICAL(&g_mux);
}

const char* note() { return g_note; }

} // namespace diag
