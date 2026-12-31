#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>
#include <freertos/task.h>

/*
 * V1.0.33: PCM 环形缓冲 (PSRAM)
 *
 * 目的: 把"解码"(HLS/ADTS/AAC 或 MP3)与"I2S 输出"彻底解耦。
 *   生产者 (radio_hls / radio_play) 把解码出的 PCM 写进来;
 *   消费者 (radio_i2s) 按 I2S 的节奏取走并送进 ES8311。
 *
 * V1.0.35: 容量按**时间**定容 + 软高水位限流。
 *   - 固定帧数会让缓冲时长随采样率反比放大 (48k->8 秒, 24k->16 秒);
 *     现在逻辑容量 = 采样率 x 当前路径的容量秒数, 任何采样率都是同一个时间量。
 *   - 软高水位 (每路径一套): 水位超过它生产者就等输出端,
 *     于是稳态水位被压在高水位上, 直播延迟 = 高水位秒数 (不再顶满整个缓冲)。
 *
 * 规则:
 *   - 缓冲里恒为**立体声 int16 交错** (单声道由写端复制成双声道);
 *   - 单生产者 + 单消费者, 用互斥量保护;
 *   - **绝不覆盖未播放的数据**: 写满时等待输出端腾出空间 (背压);
 *   - 采样率随内容走: setRate() 记录当前缓冲内数据的采样率;
 *   - setProducerTask() 登记生产者任务, 防止 HLS/MP3 两个生产者同时写。
 */
namespace pcmring {

/* physCapFrames: PSRAM 物理分配帧数 (按最高采样率 x PCM_RING_PHYS_SECONDS 算) */
bool     begin(uint32_t physCapFrames);
void     end();
bool     ready();

/* 写入 frames 帧 (channels=1 或 2)。水位到软高水位后最多等 waitMs, 仍写不进则丢弃并返回 false。 */
bool     write(const int16_t* pcm, int frames, int channels, unsigned waitMs);
/* 取走最多 maxFrames 帧 (立体声交错), 返回实际取到的帧数 */
int      read(int16_t* dst, int maxFrames);
/* 把刚取走但没写出去的 PCM 放回队首 (I2S 短写时重试, 保持时间轴连续) */
bool     unread(const int16_t* data, int frames);

size_t   bufferedFrames();
size_t   freeFrames();
size_t   capacityFrames();      /* 逻辑硬容量 (帧, 当前采样率) */
uint32_t hwmFrames();           /* 逻辑软高水位 (帧, 当前采样率) */
uint32_t capacitySeconds();
uint32_t hwmSeconds();
/* V1.0.43: 按路径设置容量/软高水位 (秒), 起播时由 HLS/MP3 各自调用 */
void     setLimits(uint32_t capSeconds, uint32_t hwmSeconds);
/*
 * V1.0.44: 容量 + 软高水位 + 起播门槛**一次性原子设置**。
 *   为什么要合并: V1.0.43 板测出现过一行
 *     [PCM] 起播预缓冲触及高水位 (176400 帧), 自动降到 3999 ms
 *   原因是两步设置的中间态: 先 setLimits(新容量/高水位) 后 setPrimeMs(新门槛),
 *   两步之间门槛还是上一条路径的值 -> apply_rate_limits() 中的二次钳位被触发,
 *   先降到 3999 ms 才被新门槛覆盖。合并后不再有中间态, 也不会出现降档告警。
 */
void     configure(uint32_t capSeconds, uint32_t hwmSeconds, uint32_t primeMs);
void     flush();

uint32_t rate();
void     setRate(uint32_t r);

/* 预缓冲门控: 攒够 primeMs 毫秒才允许输出端起播 (0 = 立即起播)
 * V1.0.37: 改成毫秒粒度, HLS 用 2000ms, MP3 用 1000ms, 两个格式各用各的 */
uint32_t primeMs();
void     setPrimeMs(uint32_t ms);
uint32_t primeSeconds();          /* = primeMs / 1000 */
void     setPrimeSeconds(uint32_t sec);

bool     started();
void     setStarted(bool s);

/* 生产者任务登记 (0 = 不校验) */
void     setProducerTask(TaskHandle_t t);
TaskHandle_t producerTask();
uint32_t producerConflicts();

/*
 * V1.0.36: 实际缓冲延迟统计。
 *   输出端 (radio_i2s) 每秒把当前水位采样一次, 这里累计出
 *   当前水位 / 平均水位 / 峰值水位, 配合 rate 换算成秒就是真实直播延迟。
 */
void     noteLevelSample(uint32_t frames);
uint32_t avgLevelFrames();
uint32_t peakLevelFrames();
uint32_t levelSamples();
/* V1.0.38: 起播后观测到的最低水位 (帧) —— 判断是不是"水位见底"导致 MP3 卡顿 */
uint32_t minLevelFrames();
void     resetLevelStats();

/* V1.0.38: 环形写累计等待时长 (毫秒) —— 生产者被背压压住的总时间 */
uint32_t waitMsTotal();

/* 丢帧诊断
 * V1.0.37: underruns() 是累计值 (起播瞬间会清零), underrunsPlay() 只统计起播之后的欠载 */
uint32_t underruns();
uint32_t underrunsPlay();
void     noteUnderrun();
uint32_t waits();
uint32_t drops();
uint32_t droppedFrames();
uint32_t lastDropBuffered();
uint32_t lastDropWaitMs();
uint32_t writtenFrames();
uint32_t readFrames();

} // namespace pcmring
