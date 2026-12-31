#pragma once

#include <Arduino.h>

/*
 * V1.0.21: 真实音频频谱采集 (PCM -> FFT)
 * --------------------------------------------------------------
 *  - 音频链路 (MP3 / HLS 解码后) 在 feed_pcm 里顺手拷一小段 PCM 进来,
 *    **不改任何解码/混音/增益/输出逻辑**, 只是多了一次拷贝;
 *  - UI 线程按需取最新一段做 512 点 FFT, 聚成对数频带 (100Hz ~ 20kHz),
 *    驱动主界面的频谱曲线与瀑布图 (真实音频数据, 不是随机动画);
 *  - 单生产者/单消费者环形缓冲, 无锁, 不阻塞音频任务;
 *  - 音频任务热路径里只有 "单声道化 + 存样本", 没有 FFT/浮点运算;
 *  - 内存: 环形缓冲 3 块 x 512 int16 = 3KB + FFT 工作区 2 x 512 float = 4KB
 *    + Q15 Hann 窗 1KB, 共约 8KB 内部静态
 *    (对比 V1.0.17 删掉的旧方案 30,992 B 内部 RAM + 234,240 B PSRAM)。
 */
namespace scope {

/* 初始化 (清零环形缓冲 + 预计算窗函数) */
void begin();

/* 音频链路喂入 PCM (单声道化后按块攒) */
void feed(const int16_t* pcm, int frames, int channels);

/*
 * 取最新频谱: out[0..bins) = dBFS + 100 (0..100, 即 -100dBFS ~ 0dBFS, 1 单位 = 1dB),
 * 已按 100Hz~20kHz 对数频带聚合。
 * 这里给的是**物理电平**, 显示用的底噪截断/增益/Gamma 由
 * scopemap (src/scope_map.h) 负责, 采集层不掺显示逻辑。
 * sampleRate 用于把频带边界换算成 FFT bin; 没有新数据返回 false。
 */
bool spectrum(uint8_t* out, int bins, uint32_t sampleRate);

/* 是否已经收到过音频 (区分"还没播"和"静音") */
bool hasAudio();

} // namespace scope
