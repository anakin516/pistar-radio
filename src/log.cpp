#include "log.h"

#include <stdarg.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

namespace {

constexpr uint16_t RING_SIZE = 8192;

char      g_ring[RING_SIZE];
uint16_t  g_head    = 0;    // 下一个写入位置
uint16_t  g_len     = 0;    // 当前有效字节数
uint32_t  g_dropped = 0;    // 因缓冲写满被丢弃的字节数
portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

} // namespace

void log_puts(const char* s) {
  if (!s) return;

  /*
   * 只往环形缓冲里塞, 这里绝对不做串口 I/O。
   * 任何阻塞写都可能让调用者所在的线程长时间占着 CPU0,
   * 把空闲任务饿死 -> 任务看门狗复位 (V1.0.1 的真实死因)。
   */
  portENTER_CRITICAL(&g_mux);
  while (*s) {
    char c = *s++;
    if (g_len == RING_SIZE) {
      /*
       * V1.0.37: 缓冲满时丢**整行**, 不再丢单个字节。
       *   原来丢最老的一个字节, 丢在行中间就表现为"字节级乱码"(切台日志量大时最容易撞上,
       *   取证时很难解析)。现在从最老处扫到第一个换行, 整行丢掉:
       *   输出里最多缺几行, 但永远行对齐, 不会再出现半个字/半个词。
       */
      uint16_t start = (uint16_t)((g_head + RING_SIZE - g_len) % RING_SIZE);
      uint16_t adv = 1;
      for (uint16_t k = 0; k < g_len; ++k) {
        char oc = g_ring[(uint16_t)((start + k) % RING_SIZE)];
        if (oc == '\n') { adv = (uint16_t)(k + 1); break; }
      }
      g_dropped += adv;
      g_len = (uint16_t)(g_len - adv);
    }
    g_ring[g_head] = c;
    g_head = (uint16_t)((g_head + 1) % RING_SIZE);
    g_len++;
  }
  portEXIT_CRITICAL(&g_mux);
}

void log_writef(const char* fmt, ...) {
  /*
   * V1.0.45: 缓冲从 256 放大到 512。
   *   原因: [MP3] 心跳行本身就 ~300 字节, 256 会把行尾 (含 '\n') 一起截掉,
   *   下一行日志直接接上来变成"合并行", 行尾字段 (率=) 必然丢失。
   *   实测 (V1.0.43 存档): 591 条 [MP3] 行全部 >= 250 字节, 截断点恒定在第 255 字节。
   *   另外: 截断时强制补 '\n', 保证行边界 —— 以后任何行超长都不会再合并。
   */
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n >= sizeof(buf)) {
    n = (int)sizeof(buf) - 2;
    buf[n] = '\n';
  }
  buf[n] = '\0';
  log_puts(buf);
}

/*
 * 把缓冲里的内容送到两路串口。
 * 关键: 只送"现在送得出去"的量 (availableForWrite), 送不动就留着下次再送,
 * 任何情况下都不等待、不阻塞。
 *
 * V1.0.4 起由 diag 的独立日志任务每 20ms 调一次 (不再挂在主循环上),
 * 主循环卡死时日志照样往外走。
 */
void log_pump() {
  portENTER_CRITICAL(&g_mux);
  uint16_t len = g_len;
  portEXIT_CRITICAL(&g_mux);
  if (!len) return;

  static char out[512];
  uint16_t start = (uint16_t)((g_head + RING_SIZE - g_len) % RING_SIZE);
  uint16_t n = (uint16_t)(len > sizeof(out) ? sizeof(out) : len);

  portENTER_CRITICAL(&g_mux);
  for (uint16_t i = 0; i < n; ++i) out[i] = g_ring[(uint16_t)((start + i) % RING_SIZE)];
  portEXIT_CRITICAL(&g_mux);

  int sent = 0;

  /* USB CDC (主调试通道): 有多少空间写多少 */
  if (Serial) {
    int space = Serial.availableForWrite();
    if (space > 0) {
      int want = (space > (int)n) ? (int)n : space;
      int wrote = (int)Serial.write((const uint8_t*)out, (size_t)want);
      if (wrote > sent) sent = wrote;
    }
  }

  /* UART0: 同样只写送得出去的量, 没人读就跳过 */
  if (Serial0) {
    int space = Serial0.availableForWrite();
    if (space > 0) {
      int want = (space > (int)n) ? (int)n : space;
      Serial0.write((const uint8_t*)out, (size_t)want);
    }
  }

  /*
   * USB CDC 收到了多少, 缓冲里就去掉多少 (主通道决定进度)。
   * 最老的字节在 (g_head - g_len) 处, 写指针 g_head 不动, 只是有效长度变短。
   */
  if (sent > 0) {
    portENTER_CRITICAL(&g_mux);
    if (sent > (int)g_len) sent = (int)g_len;
    g_len = (uint16_t)(g_len - sent);
    portEXIT_CRITICAL(&g_mux);
  }
}

uint32_t log_dropped() { return g_dropped; }
