#pragma once

#include <Arduino.h>

/*
 * 音频链路: 电台流 (HTTP/HTTPS) -> MP3 解码 (minimp3) -> I2S -> ES8311 -> FM8002E 功放
 *
 * 引脚与寄存器序列依据:
 *   - LCDWIKI ES3C40P 官方引脚表 (I2S MCLK/BCLK/DOUT/LRCK/DIN = IO4/5/6/7/8, 功放使能 IO1 低有效)
 *   - Espressif esp-audio-dev 的 ES8311 驱动 (esp_codec_dev/device/es8311/es8311.c)
 *
 * 注意: 所有 ES8311 的 I2C 读写都放在主线程 (audio::service / audio::begin),
 * 播放任务只通过标志位请求"重配采样率", 避免和触摸 (共用 I2C0) 抢总线。
 */
namespace audio {

enum class PlayerState { Idle, Connecting, Playing, Reconnecting, Error };

bool        begin();                  // 初始化 codec + I2S + 功放 + 播放任务
void        service();                // 主循环调用: 处理播放器发来的采样率变更请求
bool        codec_present();
bool        output_ready();       // V1.0.34: PCM 环形 + I2S 输出任务是否就绪
uint8_t     codec_id_h();             // 0xFD
uint8_t     codec_id_l();             // 0xFE

void        set_volume(int percent);
int         volume();

void        play(const String& url, const String& name);                          // 旧接口 (无 HLS)
void        play(const String& url, const String& name, const String& hlsUrl);   // V1.0.15: MP3 兜底 + HLS 优先
void        stop();
/* V1.0.15: HLS 解码出的 PCM 统一喂入入口 (frames=每声道采样数, pcm 交错/单声道) */
void        feed_pcm(const int16_t* pcm, int frames, int channels, uint32_t rate);
/* V1.0.15: 一次性提示 (主循环 toast 用, 如「内存紧张，HLS 暂不可用」) */
bool        take_notice(String& msg);
PlayerState state();
const char* state_text();
uint8_t     level();                  // 0..100 音量电平
uint32_t    sample_rate();            // V1.0.11: 当前输出采样率 (Hz)

bool        take_next_request();      // 旧接口 (V1.0.12 起不再自动换台, 恒返回 false)
bool        take_fail_notice();       // V1.0.12: 当前台多次重试仍失败, 取一次失败提示

uint32_t    prev_stage();               // 上一次运行停在哪一步 (复位后仍在)

/* 播放链路诊断计数 (实机定位复位用) */
struct Stats {
  uint32_t bytes = 0;      // 已读取的音频正文字节
  int      frames = 0;     // 已解码的 MP3 帧数
  int      buffered = 0;   // 当前解码缓冲里的字节
  int      resync = 0;     // 连续找不到帧头的字节数
  uint8_t  op = 0;         // 网络层最后一步 (见 http_stream.h)
  long     chunk = 0;      // 当前 chunk 剩余字节
  bool     eof = false;
};
Stats stats();

} // namespace audio
