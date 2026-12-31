#pragma once

#include <Arduino.h>

/*
 * ============================================================================
 * 诊断模块 (V1.0.4)
 * ----------------------------------------------------------------------------
 * V1.0.3 实机症状: 打印完 "[AUD] HTTP 200 ..." 之后完全静默, 约 10 秒后
 * USB CDC 断开, 引导程序记录"复位原因 7" (= ESP_RST_WDT, 看门狗复位)。
 *
 * 已经查实的两个致命点 (读 core 4.0 源码得到, 不是猜):
 *   1) NetworkClient / NetworkClientSecure 会把 connect() 的超时参数直接
 *      当成 socket 的 SO_RCVTIMEO / SO_SNDTIMEO 用
 *      (NetworkClientSecure/src/ssl_client.cpp: socket_timeout = timeout;
 *       lwip_setsockopt(SO_RCVTIMEO, tv) 其中 tv = timeout/1000)。
 *      我们在 http_stream 里传的是 12000 ms -> 任何一次阻塞读最多能卡 12 秒,
 *      而任务看门狗 CONFIG_ESP_TASK_WDT_TIMEOUT_S = 5 秒 ->
 *      播放任务被看门狗打死 -> 复位, 且复位前一行日志都发不出来。
 *      另外 Stream::setTimeout() 对 NetworkClient 根本无效:
 *      NetworkClient 自己遮蔽了 Stream::_timeout, 只有 connect(host, port,
 *      timeout) 这个参数才管用 —— 老代码里的 setTimeout() 是白写的。
 *   2) lwIP 的 gethostbyname 是阻塞的, DNS 服务器不回应时会按
 *      CONFIG_LWIP_DNS_MAX_RETRIES 反复重试, 最长十几秒, 同样会打死看门狗。
 *
 * 本模块负责:
 *   - 独立的日志任务: 主循环卡死时日志照样往外送
 *     (V1.0.3 的日志只在 loop() 里 pump, 主循环一卡就彻底没输出);
 *   - 全局"步骤号": 任意线程都能写, 复位后开机直接看到"死在哪一步";
 *   - 把 ESP-IDF 自己的日志 (含看门狗 / panic 信息) 也转到 USB CDC 上,
 *     以后复位不再是"静默"。
 * ============================================================================
 */
namespace diag {

/* 步骤号: 写进 NVS, 复位后开机打印 */
enum : uint32_t {
  STEP_BOOT      = 1,     // 开机
  STEP_WIFI      = 2,     // 连 Wi-Fi
  STEP_CATALOG   = 3,     // 拉电台目录
  STEP_STREAM    = 4,     // 拉目录用的 HTTP 短连接
  STEP_OPEN      = 200,   // 播放: 正在打开流
  STEP_DNS       = 201,   // 播放: 正在解析域名
  STEP_CONNECT   = 202,   // 播放: 正在建连
  STEP_HEAD      = 203,   // 播放: 正在读响应头
  STEP_BODY      = 210,   // 播放: 正在读正文
  STEP_DECODE    = 220,   // 播放: 正在解码
  STEP_I2S       = 230,   // 播放: 正在写 I2S
  STEP_RATE      = 240,   // 播放: 正在切采样率
  STEP_RECONNECT = 250,   // 播放: 正在重连
};

void     begin();               // 起日志任务 + 重定向 IDF 日志
void     set_step(uint32_t s);  // 任意线程可调用
uint32_t step();
void     set_note(const char* s);
const char* note();

} // namespace diag
