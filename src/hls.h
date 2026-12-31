#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/*
 * V1.0.15: HLS (M3U8 + TS/ADTS + AAC-LC 定点解码) 播放任务
 *  - 独立 FreeRTOS 任务, 栈 8KB, 优先级 3 (低于 player_task 的 5), 不订阅看门狗
 *  - 解码出的 PCM 统一喂给 audio::feed_pcm(), 与 MP3 共用 I2S/增益/采样率切换
 *  - 所有大缓冲放 PSRAM, 解码器状态静态分配, 播放线程内不做大块动态分配
 */
namespace hls {

bool         begin();                 // 分配缓冲 + 初始化解码器 + 创建 HLS 任务
TaskHandle_t task_handle();           // 供 [MEM] 日志读取栈余量
bool         start(const String& url); // 启动一次播放会话 (M3U8 地址)
void         abort();                 // 请求中止当前会话 (可跨任务调用)
bool         done();                  // 会话是否已结束
bool         ok();                    // 最近一次会话是否播出过 PCM
const char*  last_error();            // 最近一次失败原因 (空串=没失败)

} // namespace hls
