#pragma once

#include <Arduino.h>

/*
 * V1.0.15: 定点 AAC-LC 解码封装 (RealNetworks Helix fixed-point AAC decoder)
 *  - 解码器状态全部放在本模块的静态内存池里, 零 malloc/free
 *  - 输入: 单个完整 ADTS 帧; 输出: int16 PCM (立体声交错 LRLR..., 单声道连续)
 *  - 只编译 AAC-LC (SBR 关闭), 支持 24000/44100/48000 等 MPEG-4 采样率
 */
namespace aacdec {

bool     begin();          // 初始化解码器 (静态内存池), 失败返回 false
void     reset();          // 复位解码状态 (换流/重连时调用)
uint32_t state_bytes();    // 解码器静态状态占用字节数 (AACDecInfo + PSInfoBase)

/*
 * 解码一个完整 ADTS 帧。
 * 返回每声道采样数 (>0, 正常 1024); 失败返回负数 (Helix 错误码)。
 * outChannels: 1 或 2; outSampleRate: 解码器输出采样率 (Hz)。
 * pcmCapSamples 为 pcm 数组可容纳的 int16 样本总数 (立体声需 >= samples*2)。
 */
int decode_frame(const uint8_t* frame, int len, int16_t* pcm, int pcmCapSamples,
                 int& outChannels, int& outSampleRate);

} // namespace aacdec
