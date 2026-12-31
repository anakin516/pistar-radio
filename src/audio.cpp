#include "audio.h"

#include <LovyanGFX.hpp>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <driver/i2s_std.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_task_wdt.h>

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#include "audio_scope.h"
#include "board_pins.h"
#include "diag.h"
#include "http_stream.h"
#include "hls.h"
#include "pcm_ring.h"
#include "log.h"
#include "radio_config.h"
#include "store.h"

namespace {

/* ---------------- ES8311 寄存器 (来自 es8311_reg.h) ---------------- */
#define ES8311_RESET_REG00      0x00
#define ES8311_CLK1_REG01       0x01
#define ES8311_CLK2_REG02       0x02
#define ES8311_CLK3_REG03       0x03
#define ES8311_CLK4_REG04       0x04
#define ES8311_CLK5_REG05       0x05
#define ES8311_CLK6_REG06       0x06
#define ES8311_CLK7_REG07       0x07
#define ES8311_CLK8_REG08       0x08
#define ES8311_SDPIN_REG09      0x09
#define ES8311_SDPOUT_REG0A     0x0A
#define ES8311_SYSTEM_REG0B     0x0B
#define ES8311_SYSTEM_REG0C     0x0C
#define ES8311_SYSTEM_REG0D     0x0D
#define ES8311_SYSTEM_REG0E     0x0E
#define ES8311_SYSTEM_REG10     0x10
#define ES8311_SYSTEM_REG11     0x11
#define ES8311_SYSTEM_REG12     0x12
#define ES8311_SYSTEM_REG13     0x13
#define ES8311_ADC_REG16        0x16
#define ES8311_ADC_REG1B        0x1B
#define ES8311_ADC_REG1C        0x1C
#define ES8311_DAC_REG31        0x31
#define ES8311_DAC_REG32        0x32
#define ES8311_DAC_REG37        0x37
#define ES8311_GPIO_REG44       0x44
#define ES8311_GP_REG45         0x45
#define ES8311_CHIPID1_REGFD    0xFD
#define ES8311_CHIPID2_REGFE    0xFE

/* ---------------- 全局状态 ---------------- */
i2s_chan_handle_t s_tx = nullptr;
bool     s_codecOk = false;
uint8_t  s_codecIdH = 0, s_codecIdL = 0;
int      s_vol = AUDIO_DEFAULT_VOLUME;
/* V1.0.48: 数字域音量曲线 (Q12 定点)。DAC 固定 0 dB, 音量全部交给软件曲线 */
int      s_gainQ12 = AUDIO_GAIN_Q12_ONE;
/* V1.0.48: 增益后 (s_outBuf) 的客观电平度量, 由输出任务每秒发布一次 */
static uint64_t s_outSumSq   = 0;   /* 本秒输出样本平方和 */
static uint32_t s_outCount   = 0;   /* 本秒输出样本数 */
static int32_t  s_outPeakAbs = 0;   /* 本秒输出峰值 (绝对值) */
static uint32_t s_limHitAcc  = 0;   /* 本秒限幅触发样本数 */
/* V1.0.51: 限幅**前**的数字域峰值 (增益后、限幅前) —— 削波/过载判定的关键量 */
static int32_t  s_outPeakPreAbs = 0;   /* 本秒限幅前峰值 (绝对值) */
volatile int32_t s_outPeakPreVal = 0;   /* 已发布的本秒限幅前峰值 */
volatile uint32_t s_outRmsPct   = 0; /* 输出 RMS (0..100, 与 [LVL] 同量纲) */
volatile int32_t  s_outPeakVal  = 0; /* 输出峰值 (int16 绝对值) */
volatile uint32_t s_outLimHit   = 0; /* 本秒限幅触发样本数 (已发布) */
volatile uint32_t s_outSamples  = 0; /* 本秒输出样本数 (已发布) */
/* V1.0.48: 欠载分类的判定输入自述 (供离线逐条复核, 不改变分类结果) */
volatile uint8_t  s_clsType     = 0; /* 1=源侧 2=播放器 3=恢复期 */
volatile uint32_t s_clsSupply   = 0; /* 判定时读到的供给率 */
volatile uint8_t  s_clsEvidence = 0; /* bit0 写耗时>30ms bit1 解码超预算 bit2 短写 bit3 丢弃 */
volatile uint32_t s_clsCount    = 0; /* 本秒分类次数 (已发布) */
static uint32_t s_clsAcc  = 0;   /* 本秒分类次数 (累计中) */
/* V1.0.48: 输出任务是否已经真正写过 I2S (起播前不计欠载) */
volatile bool s_outStarted = false;
bool     s_dacOn = false;
/* V1.0.47: 诊断基线 —— 窗口计时 / 本秒最低水位 / 停顿取证 / 断流空档补行 */
volatile uint32_t      s_outMinFrames = 0xFFFFFFFFu; /* 输出任务本秒累计的最低水位 */
volatile uint32_t      s_outMinPub    = 0;            /* 已发布的本秒最低水位 */
volatile unsigned long s_mp3BeatMs    = 0;            /* MP3 心跳时刻 (断流空档补行用) */
/*
 * V1.0.52r3: 窗口语义修正 (移植 V1.0.47r3) 用的共享状态。
 *   s_lastRowMs    : 上一行 [MP3] (实窗口行或 补=1 补行) 的发布时间
 *   s_decFramesWin : 上一行发布以来解码出来的帧数
 * 谁发行谁更新, 于是:
 *   每行 窗口= = 本行时刻 - 上一行时刻 -> 各行窗口首尾相接, 不重不漏;
 *   每行 帧=    = 本行窗口内解码出来的帧 -> 与自己的窗口严格对齐;
 *   逐行归一与聚合归一 (Σ帧 ÷ Σ实时应有帧) 因此必然相等。
 */
volatile uint32_t s_lastRowMs    = 0;
volatile uint32_t s_decFramesWin = 0;

volatile uint32_t      s_frameSamples = 1152u;        /* 当前 MP3 帧长 (补行用) */

/*
 * I2S 通道互斥锁:
 * 采样率切换要删掉重建 I2S 通道, 而播放任务正在往同一个通道写数据,
 * 两边撞上就是往已释放的句柄里写 -> 驱动里跑飞 -> 看门狗复位。
 * 所以"删建"和"写入"必须互斥。
 */
SemaphoreHandle_t s_i2sLock = nullptr;

/*
 * 阶段面包屑 (RTC_NOINIT: 复位后仍保留, 断电才清)
 * 上一次运行死在哪一步, 开机打一行就知道, 不用猜。
 */
RTC_NOINIT_ATTR uint32_t g_stage;
volatile uint32_t s_stagePending = 0;   // 待写入 NVS 的阶段
uint32_t          s_stageSaved = 0;
volatile uint32_t s_stageLast = 0;      // 本次运行最近一次阶段, 用于去重
/*
 * V1.0.8: 阶段只在真正变化时更新。
 * 之前 player_task 每解一帧都会 set_stage(10) -> set_stage(8), 主循环 service()
 * 看到 pending != saved 就写一次 NVS, 播放时一秒几十次 flash 写, 主循环被拖慢,
 * ui 的触摸轮询被饿死 -> 点击漏采、整机触摸发钝, 还磨损 flash。
 */
void set_stage(uint32_t s) {
  if (s_stageLast == s) return;
  s_stageLast = s;
  g_stage = s;
  s_stagePending = s;
}

/* 播放链路计数 (心跳日志用) */
volatile uint32_t s_bytes = 0;
volatile int      s_frames = 0;
volatile int      s_resync = 0;

volatile uint32_t s_pendingRate = 0;   /* 播放任务请求切换采样率 */
volatile uint32_t s_appliedRate = 44100;
volatile audio::PlayerState s_state = audio::PlayerState::Idle;
volatile uint8_t  s_level = 0;
volatile bool     s_playReq = false;
volatile bool     s_stopReq = false;
volatile bool     s_nextReq = false;   /* 旧接口保留, V1.0.12 起不再置位 */
volatile bool     s_newReq = false;    /* V1.0.12: 用户重新选台/重播, 清零重试计数 */
volatile bool     s_failNotice = false;/* V1.0.12: 多次重试仍失败, 主循环弹一次提示 */
volatile bool     s_playing = false;
/* 播放任务最近一次有进展的时刻: 卡死检测靠它 (见 audio::service) */
volatile unsigned long s_progressMs = 0;
/* V1.0.15: 0=空闲 1=MP3 2=HLS (15s 卡死检测只针对 MP3 的 s_stream) */
volatile int      s_mode = 0;
volatile uint32_t s_feedFailedRate = 0;
volatile bool     s_noticePending = false;
char              s_noticeText[96] = "";
TaskHandle_t      s_playerTask = nullptr;
TaskHandle_t      s_i2sTask = nullptr;   /* V1.0.33: I2S 输出任务 (音频输出的唯一写入者) */

/* V1.0.33: I2S 异常计数 (短写 / 超时) 与写入耗时统计 */
volatile uint32_t s_i2sShortWrite = 0;
volatile uint32_t s_i2sLastMs = 0;    /* 最近一次 I2S 写入耗时 */
volatile uint32_t s_i2sMaxMs = 0;     /* 本次会话最长写入耗时 */
volatile uint32_t s_i2sLostFrames = 0;  /* V1.0.34: 短写且无法放回 -> 真正丢失的帧数 */
volatile uint32_t s_i2sPushback = 0;    /* V1.0.34: 短写后放回环形待重试的帧数 */
/* V1.0.44: I2S 写耗时异常 (系统级停顿) 诊断 */
volatile uint32_t s_i2sStallCount = 0;   /* 写耗时 > 30 ms 的次数 */
unsigned long s_i2sStallLogMs = 0;      /* 上次打诊断日志的时刻 */
volatile uint32_t s_i2sFailStreak = 0;  /* V1.0.34: 连续写失败次数 (防死循环重试) */
/* V1.0.45: 输出任务实测调度间隙 (环形有数据但本任务没被调度运行的时长) */
volatile uint32_t s_outGapMax = 0;

/*
 * V1.0.45: 恢复时间分解 + 欠载三分类 (验收标准 §3 / §4)
 *   RST 记号: T1 断流被检测 / T2 重连后收到首个有效帧 / T3 门槛达成 / T4 首帧写入 I2S
 *   欠载三分类: 1=源侧供给不足  2=播放器消费欠载  3=网络恢复期间欠载
 */
struct RstMark {
  uint32_t t1, t2, t3, t4;
  uint8_t  flags;   /* bit0 T1  bit1 T2  bit2 T3  bit3 T4  bit4 重连模式 */
};
volatile RstMark  g_rst            = {0, 0, 0, 0, 0};
volatile bool     s_inRecovery     = false;  /* T1 ~ T4 之间为 true */
volatile uint32_t s_lastSupplyPct  = 0;      /* V1.0.48: 播放任务每秒更新。
                                                      * 初值原来 100, 会让"还没开始供给"的时段
                                                      * (切台后首帧前) 被兜底判成"播放器消费欠载"
                                                      * (板测 P5), 现在初值 0 -> 判源侧 */
volatile uint32_t s_decUsMaxNow    = 0;      /* 上一秒解码单帧 max (us) */
volatile bool     s_decOverBudget  = false;  /* 上一秒是否超过解码预算 */
volatile uint32_t s_underSrc       = 0;      /* 欠载: 源侧供给不足 */
volatile uint32_t s_underPlayer    = 0;      /* 欠载: 播放器消费欠载 */
volatile uint32_t s_underRecover   = 0;      /* 欠载: 网络恢复期间 */

/* MP3 每帧样本数 (只用 Layer III): MPEG-1=1152, MPEG-2=576, MPEG-2.5=384 */
static uint32_t mp3_frame_samples(int hz) {
  if (hz >= 32000) return 1152u;
  if (hz >= 16000) return 576u;
  return 384u;
}

/* 解码单帧预算 = 该采样率下实时帧周期的一半 (验收标准 §4.1 的解码侧异常线) */
static uint32_t mp3_dec_budget_us(uint32_t frameSamples, uint32_t rate) {
  if (rate == 0) return 0;
  return (uint32_t)(((uint64_t)frameSamples * 1000000ULL) / (uint64_t)rate / 2ULL);
}

/* V1.0.45: T1 = 断流被检测 (验收标准 §3.2) */
static void rst_mark_t1(unsigned long lastDataMs, const char* why) {
  unsigned long now = millis();
  g_rst.t1 = (uint32_t)now;
  g_rst.t2 = 0; g_rst.t3 = 0; g_rst.t4 = 0;
  g_rst.flags = 0x11;   /* T1 + 重连模式 */
  s_inRecovery = true;
  LOG_PRINTF("[RST] T1 断流检测 (%s) 检测延迟=%u ms\n",
             why, (unsigned)(now - lastDataMs));
}

/*
 * V1.0.34: 采样率切换的输出暂停/恢复握手
 *   s_rateSwitching: 主线程切采样率期间置位, 输出任务看到就不再取新 PCM;
 *   s_outPauseAck   : 输出任务确认已看到暂停标志的次数 (主线程等它, 最多 200ms)。
 */
volatile bool    s_rateSwitching = false;
volatile uint32_t s_outPauseAck = 0;

/* V1.0.34: 音频输出链路是否可用 (PCM 环形 + I2S 输出任务) */
bool             s_audioOutOk = false;

String s_url;
String s_name;
String s_hlsUrl;   /* V1.0.15: 同台 HLS 优先地址 (可空) */

/* 解码缓冲 (minimp3 需要 mp3dec_t, 放静态避免占用任务栈) */
mp3dec_t s_dec;
int16_t  s_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
/* V1.0.33: I2S 输出任务的暂存区 (1024 帧立体声 = 4KB, 不占任务栈)
 * V1.0.35: 搬到 PSRAM —— 实测开机目录拉取阶段内部堆最低只剩 3,460 B,
 *   内部 RAM 每一 B 都要省; 这里腾出 4KB。
 *   (s_outBuf 是 I2S DMA 的源, 必须留在内部 RAM, 不能搬) */
int16_t  s_stageBuf[PCM_STAGE_FRAMES * 2] EXT_RAM_BSS_ATTR;
/* V1.0.34: 施加增益后的副本; s_stageBuf 保留未增益原始数据, 短写时按原样放回环形 */
int16_t  s_outBuf[PCM_STAGE_FRAMES * 2];


const int   kBufCap = 32768;
uint8_t*    s_buf = nullptr;
int         s_head = 0;
int         s_len = 0;

/* 网络流做成静态对象: WiFiClientSecure 内含 TLS 上下文, 放栈上会爆 */
http::Stream s_stream;

/* ---------------- ES8311 I2C ---------------- */
/*
 * ES8311 的 I2C 访问 (V1.0.8):
 * 与触摸共用 I2C0 (SDA=GPIO16 / SCL=GPIO15), 统一走 LovyanGFX 的 lgfx::i2c 接口。
 * 原来这里用 Arduino Wire, 而 lcd.begin() 已由触摸初始化同一端口, 再 Wire.begin()
 * 等于对同一端口做第二次驱动安装 (终端固件里踩过"重复初始化 I2C 偶发失败"的坑):
 * LovyanGFX 是直接操作控制器寄存器的, 另一套驱动同时挂上去会破坏它的时序状态。
 * 现在只有 LovyanGFX 一个 I2C 使用者, 触摸和 ES8311 走同一条路径。
 */
const int      kCodecI2cPort = 0;
const uint32_t kCodecI2cFreq = 400000;

bool codec_write(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = { reg, val };
  return lgfx::i2c::transactionWrite(kCodecI2cPort, ES8311_I2C_ADDRESS, buf, 2, kCodecI2cFreq).has_value();
}

bool codec_read(uint8_t reg, uint8_t& val) {
  uint8_t r = 0;
  if (!lgfx::i2c::transactionWriteRead(kCodecI2cPort, ES8311_I2C_ADDRESS, &reg, 1, &r, 1, kCodecI2cFreq).has_value()) {
    return false;
  }
  val = r;
  return true;
}

void codec_update(uint8_t reg, uint8_t mask, uint8_t data) {
  uint8_t v = 0;
  if (!codec_read(reg, v)) return;
  v = (uint8_t)((v & (uint8_t)~mask) | (uint8_t)(mask & data));
  codec_write(reg, v);
}

/*
 * ES8311 上电初始化 (对齐 esp-audio-dev 的 es8311_open + config_fmt + set_bits_per_sample)
 */
bool codec_open() {
  /* 提高 I2C 抗噪; 首次写入可能失败, 重复一次 */
  codec_write(ES8311_GPIO_REG44, 0x08);
  codec_write(ES8311_GPIO_REG44, 0x08);

  uint8_t v = 0;
  if (codec_read(ES8311_SYSTEM_REG0D, v) && v != 0xFA) {
    codec_write(ES8311_SYSTEM_REG0D, 0xFA);
  }

  codec_write(ES8311_CLK1_REG01, 0x30);
  codec_write(ES8311_CLK2_REG02, 0x00);
  codec_write(ES8311_CLK3_REG03, 0x10);
  codec_write(ES8311_ADC_REG16, 0x24);
  codec_write(ES8311_CLK4_REG04, 0x10);
  codec_write(ES8311_CLK5_REG05, 0x00);
  codec_write(ES8311_SYSTEM_REG0B, 0x00);
  codec_write(ES8311_SYSTEM_REG0C, 0x00);
  codec_write(ES8311_SYSTEM_REG10, 0x1F);
  codec_write(ES8311_SYSTEM_REG11, 0x7F);
  codec_write(ES8311_RESET_REG00, 0x80);

  /* codec 做从机 (MCU 是 I2S 主机): 清掉 master 位 */
  if (codec_read(ES8311_RESET_REG00, v)) {
    v &= 0xBF;
    codec_write(ES8311_RESET_REG00, v);
  }
  /* MCLK 取自 MCLK 引脚 */
  codec_write(ES8311_CLK1_REG01, 0x3F);
  codec_write(ES8311_SYSTEM_REG13, 0x10);
  codec_write(ES8311_ADC_REG1B, 0x0A);
  codec_write(ES8311_ADC_REG1C, 0x6A);
  codec_write(ES8311_GPIO_REG44, 0x08);   /* 关闭 DAC 内部参考信号 */
  codec_write(ES8311_SYSTEM_REG0D, 0x01);

  /* 16bit 数据长度 (SDPIN/SDPOUT 的 [4:2]) */
  codec_update(ES8311_SDPIN_REG09, 0x1C, 0x0C);
  codec_update(ES8311_SDPOUT_REG0A, 0x1C, 0x0C);
  /* 标准 I2S 格式: 清掉 [1:0] */
  codec_update(ES8311_SDPIN_REG09, 0x03, 0x00);
  codec_update(ES8311_SDPOUT_REG0A, 0x03, 0x00);

  delay(20);
  return true;
}

void dac_start() {
  codec_update(ES8311_SDPIN_REG09, 0x40, 0x00);
  codec_write(ES8311_SYSTEM_REG0E, 0x02);
  codec_write(ES8311_SYSTEM_REG12, 0x00);
  codec_update(ES8311_SYSTEM_REG0D, 0x08, 0x00);
  codec_write(ES8311_DAC_REG37, 0x08);
  codec_update(ES8311_RESET_REG00, 0x01, 0x00);
  codec_update(ES8311_CLK1_REG01, 0x05, 0x05);
  delay(50);
  codec_write(ES8311_GP_REG45, 0x00);
}

void dac_stop() {
  codec_update(ES8311_SDPIN_REG09, 0x40, 0x40);
  codec_write(ES8311_SYSTEM_REG12, 0x02);
  codec_update(ES8311_SYSTEM_REG0D, 0x08, 0x08);
  codec_write(ES8311_DAC_REG37, 0x08);
  codec_update(ES8311_RESET_REG00, 0x01, 0x01);
  codec_update(ES8311_CLK1_REG01, 0x05, 0x00);
  delay(20);
  codec_write(ES8311_GP_REG45, 0x00);
}

void dac_mute(bool mute) {
  uint8_t v = 0;
  if (!codec_read(ES8311_DAC_REG31, v)) return;
  if (mute) v |= 0x60; else v &= 0x9F;
  codec_write(ES8311_DAC_REG31, v);
}

void dac_volume(int percent) {
  (void)percent;
  /*
   * V1.0.48: DAC 固定 0 dB (0xBF), 音量全部交给软件曲线。
   * 原因: ES8311 的 DAC 音量寄存器 0x32 的 +dB 段是 codec **内部的数字乘法**
   *   (0xBF = 0 dB, 0xFF = +32 dB), 抬过 0 dB 等于在 codec 内部硬削波,
   *   比软件软限幅更难听 (旧代码注释里"0xFF 播放时严重削波"就是这个原因);
   *   而源素材 (MP3/HLS) 的峰值本就接近满刻度, 没有可用的"干净模拟增益"余量。
   */
  codec_write(ES8311_DAC_REG32, 0xBF);
}

/* ---------------- 采样率系数 (MCLK = 256 x fs) ---------------- */
struct Coeff {
  uint32_t rate;
  uint8_t pre_div, pre_multi, adc_div, dac_div, fs_mode;
  uint8_t lrck_h, lrck_l, bclk_div, adc_osr, dac_osr;
};
const Coeff kCoeff[] = {
  {  8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x20 },
  { 11025, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x20 },
  { 12000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x20 },
  { 16000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x20 },
  { 22050, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10 },
  { 24000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10 },
  { 32000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10 },
  { 44100, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10 },
  { 48000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10 },
};

bool codec_set_rate(uint32_t rate) {
  const Coeff* c = nullptr;
  for (const Coeff& k : kCoeff) {
    if (k.rate == rate) { c = &k; break; }
  }
  if (!c) {
    LOG_PRINTF("[AUD] 不支持的采样率 %lu Hz\n", (unsigned long)rate);
    return false;
  }

  uint8_t v = 0;
  int datmp = 0;
  switch (c->pre_multi) {
    case 1: datmp = 0; break;
    case 2: datmp = 1; break;
    case 4: datmp = 2; break;
    case 8: datmp = 3; break;
    default: break;
  }

  codec_read(ES8311_CLK2_REG02, v);
  v = (uint8_t)((v & 0x07) | ((uint8_t)(c->pre_div - 1) << 5) | (uint8_t)(datmp << 3));
  codec_write(ES8311_CLK2_REG02, v);

  v = (uint8_t)(((uint8_t)(c->adc_div - 1) << 4) | (uint8_t)(c->dac_div - 1));
  codec_write(ES8311_CLK5_REG05, v);

  codec_read(ES8311_CLK3_REG03, v);
  v = (uint8_t)((v & 0x80) | (uint8_t)(c->fs_mode << 6) | c->adc_osr);
  codec_write(ES8311_CLK3_REG03, v);

  codec_read(ES8311_CLK4_REG04, v);
  v = (uint8_t)((v & 0x80) | c->dac_osr);
  codec_write(ES8311_CLK4_REG04, v);

  codec_read(ES8311_CLK7_REG07, v);
  v = (uint8_t)((v & 0xC0) | c->lrck_h);
  codec_write(ES8311_CLK7_REG07, v);

  codec_write(ES8311_CLK8_REG08, c->lrck_l);

  codec_read(ES8311_CLK6_REG06, v);
  v = (uint8_t)((v & 0xE0) | (uint8_t)(c->bclk_div - 1));
  codec_write(ES8311_CLK6_REG06, v);

  return true;
}

/* ---------------- I2S ---------------- */
/*
 * I2S 配置 / 采样率切换 (V1.0.6):
 * 已有通道时不再"删通道再重建" —— IDF 不允许删除未 disable 的通道
 * (i2s_del_channel 报 "the channel can't be deleted unless it is disabled"),
 * 删了又建还会因为通道没释放干净而 i2s_new_channel 失败 0x105, 从此 I2S 永久失效。
 * 正确做法: disable -> reconfig_std_clock -> enable, 失败也保留原通道。
 */
bool i2s_setup(uint32_t rate) {
  if (s_tx) {
    esp_err_t e = i2s_channel_disable(s_tx);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
      LOG_PRINTF("[AUD] i2s_channel_disable 失败 0x%x\n", (unsigned)e);
      return false;
    }
    i2s_std_clk_config_t clk = {};
    clk.sample_rate_hz = rate;
    clk.clk_src = I2S_CLK_SRC_DEFAULT;
    clk.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    e = i2s_channel_reconfig_std_clock(s_tx, &clk);
    if (e != ESP_OK) {
      LOG_PRINTF("[AUD] i2s_channel_reconfig_std_clock 失败 0x%x\n", (unsigned)e);
      i2s_channel_enable(s_tx);     /* 恢复旧时钟, 保持可播放 */
      return false;
    }
    e = i2s_channel_enable(s_tx);
    if (e != ESP_OK) {
      LOG_PRINTF("[AUD] i2s_channel_enable 失败 0x%x\n", (unsigned)e);
      return false;
    }
    return true;
  }
  i2s_chan_config_t chan = {};
  chan.id = I2S_NUM_0;
  chan.role = I2S_ROLE_MASTER;
  chan.dma_desc_num = 6;
  chan.dma_frame_num = 240;
  chan.auto_clear_after_cb = true;
  chan.auto_clear_before_cb = false;
  chan.intr_priority = 0;

  esp_err_t e = i2s_new_channel(&chan, &s_tx, nullptr);
  if (e != ESP_OK || !s_tx) {
    LOG_PRINTF("[AUD] i2s_new_channel 失败 0x%x\n", (unsigned)e);
    s_tx = nullptr;
    return false;
  }

  i2s_std_config_t std = {};
  std.clk_cfg.sample_rate_hz = rate;
  std.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
  std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  std.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
  std.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
  std.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
  std.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
  std.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_16BIT;
  std.slot_cfg.ws_pol = false;
  std.slot_cfg.bit_shift = true;
  std.slot_cfg.left_align = true;
  std.slot_cfg.big_endian = false;
  std.slot_cfg.bit_order_lsb = false;
  std.gpio_cfg.mclk = (gpio_num_t)PIN_I2S_MCLK;
  std.gpio_cfg.bclk = (gpio_num_t)PIN_I2S_BCLK;
  std.gpio_cfg.ws = (gpio_num_t)PIN_I2S_LRCK;
  std.gpio_cfg.dout = (gpio_num_t)PIN_I2S_DOUT;
  std.gpio_cfg.din = I2S_GPIO_UNUSED;

  e = i2s_channel_init_std_mode(s_tx, &std);
  if (e != ESP_OK) {
    LOG_PRINTF("[AUD] i2s_channel_init_std_mode 失败 0x%x\n", (unsigned)e);
    i2s_del_channel(s_tx);
    s_tx = nullptr;
    return false;
  }
  e = i2s_channel_enable(s_tx);
  if (e != ESP_OK) {
    LOG_PRINTF("[AUD] i2s_channel_enable 失败 0x%x\n", (unsigned)e);
    i2s_del_channel(s_tx);
    s_tx = nullptr;
    return false;
  }
  return true;
}

/* 写音频: 与"删建通道"互斥, 保证不会往已释放的句柄里写 */
/*
 * 写 I2S —— **调用方必须已持有 s_i2sLock**。
 * 返回实际写入的字节数 (0 = 完全没写进去)。
 * V1.0.34: 返回值从 bool 改成"实际字节数", 输出任务据此算出丢了多少帧,
 *           把没写出去的部分放回环形队首重试, 不让 PCM 静默消失。
 */
size_t i2s_write_locked(const int16_t* data, size_t bytes) {
  if (!s_tx || !data || bytes == 0) return 0;
  size_t written = 0;
  unsigned long t0 = millis();
  esp_err_t e = i2s_channel_write(s_tx, data, bytes, &written, pdMS_TO_TICKS(100));
  unsigned long dt = millis() - t0;
  s_i2sLastMs = (uint32_t)dt;
  if ((uint32_t)dt > s_i2sMaxMs) s_i2sMaxMs = (uint32_t)dt;
  if (e != ESP_OK || written != bytes) {
    s_i2sShortWrite = s_i2sShortWrite + 1;
    if (s_i2sShortWrite <= 5 || (s_i2sShortWrite % 50) == 0) {
      LOG_PRINTF("[AOUT] I2S 写入异常 e=0x%x 期望=%u 实际=%u 耗时=%u ms\n",
                 (unsigned)e, (unsigned)bytes, (unsigned)written, (unsigned)dt);
    }
  }
  return written;
}

void pa_enable(bool on) {
#if PIN_AUDIO_EN >= 0
  pinMode(PIN_AUDIO_EN, OUTPUT);
#if AUDIO_EN_ACTIVE_LOW
  digitalWrite(PIN_AUDIO_EN, on ? LOW : HIGH);
#else
  digitalWrite(PIN_AUDIO_EN, on ? HIGH : LOW);
#endif
  (void)on;
#endif
}

/* ---------------- MP3 帧头解析 ---------------- */
int mp3_frame_len(const uint8_t* h, int avail) {
  if (avail < 4) return 0;
  if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;

  int verBits = (h[1] >> 3) & 0x03;    // 0=MPEG2.5 2=MPEG2 3=MPEG1
  int layerBits = (h[1] >> 1) & 0x03;  // 1=Layer3 2=Layer2 3=Layer1
  int brIdx = (h[2] >> 4) & 0x0F;
  int srIdx = (h[2] >> 2) & 0x03;
  int pad = (h[2] >> 1) & 0x01;

  if (verBits == 1 || layerBits == 0 || brIdx == 0 || brIdx == 15 || srIdx == 3) return 0;

  static const int brL1[16]  = {0,32,64,96,128,160,192,224,256,288,320,352,384,416,448,0};
  static const int brV1[16]  = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
  static const int brV2[16]  = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
  static const int srTab[4]  = {44100, 48000, 32000, 0};

  int sr;
  if (verBits == 3) sr = srTab[srIdx];
  else if (verBits == 2) sr = srTab[srIdx] / 2;
  else sr = srTab[srIdx] / 4;

  int br;
  if (layerBits == 3) br = brL1[brIdx];
  else if (verBits == 3) br = brV1[brIdx];
  else br = brV2[brIdx];
  if (!br || !sr) return 0;

  int len;
  if (layerBits == 3) len = (12 * br * 1000 / sr + pad) * 4;     // Layer I
  else if (verBits == 3) len = (144 * br * 1000 / sr) + pad;      // MPEG1 Layer II/III
  else len = (72 * br * 1000 / sr) + pad;                         // MPEG2/2.5 Layer III
  if (len < 16) return 0;
  return len;
}

/* ---------------- 播放任务 ---------------- */
void buffer_reset() { s_head = 0; s_len = 0; }

void buffer_compact() {
  if (s_head == 0) return;
  memmove(s_buf, s_buf + s_head, s_len);
  s_head = 0;
}

/*
 * 请求主线程切换采样率, 等它真的切完 (由 s_appliedRate 变成 rate 表示)。
 * V1.0.33: 等待期间 I2S 输出任务照常播环形里的旧数据 -> 不会断音。
 */
bool request_rate(uint32_t rate) {
  if (rate == s_appliedRate) return true;
  s_pendingRate = rate;
  unsigned long start = millis();
  while (s_appliedRate != rate && s_pendingRate != 0 && millis() - start < 2000) {
    delay(5);
  }
  return s_appliedRate == rate;
}

/*
 * V1.0.48 输出软件增益 (唯一的音量控制点, MP3 / HLS 共用同一条):
 *   DAC 固定 0 dB (见 dac_volume), 音量全部走这一条数字曲线:
 *     gain_dB(vol) = AUDIO_GAIN_MIN_DB + (vol - AUDIO_VOL_MIN)
 *                    * (AUDIO_GAIN_MAX_DB - AUDIO_GAIN_MIN_DB)
 *                    / (AUDIO_VOL_MAX - AUDIO_VOL_MIN)
 *   即 10% -> -45 dB, 100% -> +12 dB (形状与旧曲线一致, 整体上移约 6 dB)。
 *   Q12 定点 (4096 = 1.0): 最大 x3.98, 最小 x0.0056;
 *   int32 中间值安全 (32767 * 16307 < 2^31)。
 *   超过 0.8 满幅 (26214) 的部分仍用原有软限幅压进 32767
 *   (削波保护保留, 阈值与拐点参数一字未改)。
 */
/* V1.0.51: int16 幅度 -> dBFS (百分之一 dB)。a=0 返回 -10000 (即 -100.00 dB 下限)。
 *   上限故意不钳位: 允许出现正值, 表示"超过满刻度"的过载量, 削波判定需要这个量。 */
static int32_t amp_dbfs_c100(int32_t a) {
  if (a <= 0) return -10000;
  float r = (float)a / 32768.0f;
  int32_t c = (int32_t)(20.0f * log10f(r) * 100.0f);
  if (c < -10000) c = -10000;
  return c;
}

/* V1.0.51: 把"百分之一 dB"格式化成 "±x.xx"。
 *   不用 "%+d.%02d" 直接打: 那样 -0.44 dB 的整数部分被截成 0, **符号会丢掉**,
 *   打印成 "0.44" —— 源峰值贴着 0 dBFS 时会被误读成正的过载量。 */
static void fmt_c100(char* buf, size_t n, int32_t c) {
  int32_t a = (c < 0) ? -c : c;
  /* V1.0.52r4: 恰好 0 时打印 "0.00" (不带符号), 避免 "+0.00" 被误读成正值过载
     (板测方 2026-12-23 反馈: 满刻度零值被当成严格正值)。正数仍带 '+', 负数仍带 '-'。 */
  if (c == 0) { snprintf(buf, n, "0.%02d", (int)(a % 100)); return; }
  snprintf(buf, n, "%c%d.%02d", (c < 0) ? '-' : '+', (int)(a / 100), (int)(a % 100));
}
void apply_output_gain(int16_t* buf, int n) {
  const int gainQ12 = s_gainQ12;
  const int kThr = 26214;                 /* 0.8 * 32768 */
  const int kRoom = 32767 - kThr;         /* 6553 */
  uint64_t sumsq = 0;
  int32_t  peak = 0;
  int32_t  peakPre = 0;   /* V1.0.51: 限幅前峰值 (增益后、限幅前) */
  uint32_t hits = 0;
  for (int i = 0; i < n; ++i) {
    int32_t v = ((int32_t)buf[i] * gainQ12) >> 12;
    int32_t sgn = 1;
    if (v < 0) { sgn = -1; v = -v; }
    if (v > peakPre) peakPre = v;   /* V1.0.51: 限幅前 */
    if (v > kThr) {
      hits++;
      int32_t e = v - kThr;
      v = kThr + (e * kRoom) / (e + kRoom);
    }
    if (v > 32767) v = 32767;
    buf[i] = (int16_t)(v * sgn);
    /* V1.0.48: 增益后客观度量 (RMS / 峰值 / 限幅触发), 供音量验收用 */
    sumsq += (uint64_t)v * (uint64_t)v;
    if (v > peak) peak = v;
  }
  s_outSumSq += sumsq;
  s_outCount += (uint32_t)n;
  if (peak > s_outPeakAbs) s_outPeakAbs = peak;
  if (peakPre > s_outPeakPreAbs) s_outPeakPreAbs = peakPre;
  s_limHitAcc += hits;
}

/* V1.0.48: 音量 -> Q12 增益系数 (形状保持曲线, 参数在 radio_config.h) */
static void update_gain_q12(int vol) {
  if (vol < AUDIO_VOL_MIN) vol = AUDIO_VOL_MIN;
  if (vol > AUDIO_VOL_MAX) vol = AUDIO_VOL_MAX;
  float span = (float)(AUDIO_VOL_MAX - AUDIO_VOL_MIN);
  float db = AUDIO_GAIN_MIN_DB
             + (float)(vol - AUDIO_VOL_MIN) * (AUDIO_GAIN_MAX_DB - AUDIO_GAIN_MIN_DB) / span;
  float lin = powf(10.0f, db / 20.0f);
  int q = (int)lroundf(lin * (float)AUDIO_GAIN_Q12_ONE);
  if (q < 1) q = 1;
  if (q > 32767) q = 32767;
  s_gainQ12 = q;
}

/*
 * V1.0.33: I2S 输出任务 —— 音频输出的**唯一写入者**
 *
 * 从 PCM 环形取数据 -> 内部 RAM 暂存 -> 软件增益 -> I2S -> ES8311。
 * 与解码彻底解耦: 解码侧 (radio_hls / radio_play) 只管往环形里塞数据,
 * 网络抖动与 M3U8 刷新空窗都由环形里已有的数据顶着, 不会断音。
 */
/*
 * V1.0.47: I2S 停顿现场取证
 * ---------------------------------------------------------------------------
 * 板测 V1.0.46 (30 分钟轮) 抓到: 每 ~118 秒一次, 写耗时 58~77 ms,
 * 输出任务调度间隙 60~78 ms; V1.0.44 上同样有这个周期 -> 与 TCP 窗口放大无关,
 * 是既有问题。关键线索: "间隙 ≈ 写耗时" -> 输出任务不是被别的任务**抢占**,
 * 而是**堵在 i2s_channel_write 里等 DMA 腾位置** (环形常年满, 写满就得等);
 * 突然多等 30~50 ms, 说明 DMA 抽得慢了。
 * 本版在每次停顿发生时把现场抓下来: 写耗时/间隙/间隔/水位/堆/ES8311 芯片 ID/
 * FreeRTOS 全部任务 (名字/优先级/状态)。下一轮 30 分钟判定轮就能定位。
 * 取证放在独立低优先级任务里做, 不占输出任务的栈, 也不拖慢音频路径。
 */
static TaskHandle_t      s_ftsTask = nullptr;
static StaticTask_t      s_ftsTcb;           /* V1.0.52r3: 诊断任务栈放 PSRAM */
static StaticTask_t      s_hbTcb;            /* 同上 */
static bool              s_hbTaskOk = false; /* 同上: 补行任务是否起得来 */
static unsigned long     s_lastDumpMs = 0;   /* V1.0.52r3: 现场倾印限流 */
static volatile uint32_t s_ftsReq   = 0;
static volatile uint32_t s_ftsDone  = 0;
static volatile uint32_t s_ftsWriteMs = 0;
static volatile uint32_t s_ftsGapMs   = 0;
static volatile uint32_t s_ftsWater   = 0;
static volatile uint32_t s_ftsThrMs   = 0;   /* V1.0.61: 触发本次取证的 STALL 阈值 */
static unsigned long     s_ftsLastMs  = 0;

static void fts_task(void* arg) {
  (void)arg;
  for (;;) {
    if (s_ftsReq != s_ftsDone) {
      s_ftsDone = s_ftsReq;
      uint32_t seq     = s_ftsDone;
      uint32_t writeMs = s_ftsWriteMs;
      uint32_t gapMs   = s_ftsGapMs;
      uint32_t water   = s_ftsWater;
      uint32_t thrMs   = s_ftsThrMs;
      unsigned long nowMs = millis();
      uint32_t since = s_ftsLastMs ? (uint32_t)(nowMs - s_ftsLastMs) : 0;
      s_ftsLastMs = nowMs;

      LOG_PRINTF("[STALL] #%u 写耗时=%u ms 调度间隙=%u ms 距上次=%u ms 水位=%u 帧 堆=%u 最小堆=%u 阈值=%u ms\n",
                 (unsigned)seq, (unsigned)writeMs, (unsigned)gapMs, (unsigned)since,
                 (unsigned)water, (unsigned)ESP.getFreeHeap(),
                 (unsigned)ESP.getMinFreeHeap(), (unsigned)thrMs);

      /*
       * V1.0.52r3: 现场倾印限流 (最多 1 次/秒)。
       *   板测 V1.0.51 实测: HLS 路径 STALL 风暴 5 分钟 4861 次, 每次倾印 ~8 行
       *   -> 217 行/秒, 把 115200 串口打满 -> 抓取端丢字节, [OUT] 行被截断, 测量数据作废。
       *   摘要行 (第一行) 保持每次一条 —— 判据输入不变; 只把重 dump 限流。
       */
      if (nowMs - s_lastDumpMs >= 1000) {
        s_lastDumpMs = nowMs;
      } else {
        vTaskDelay(pdMS_TO_TICKS(20));
        continue;   /* 跳过重 dump (摘要行已打印) */
      }
      /* ES8311 芯片 ID: codec 掉电/复位/I2C 挂死都会让这里读回 0x00 或 0xFF */
      uint8_t id1 = 0, id2 = 0;
      bool ok1 = codec_read(ES8311_CHIPID1_REGFD, id1);
      bool ok2 = codec_read(ES8311_CHIPID2_REGFE, id2);
      LOG_PRINTF("[STALL] ES8311 芯片 ID = %02X %02X (读 %s/%s, 正常应为 83 11)\n",
                 id1, id2, ok1 ? "OK" : "失败", ok2 ? "OK" : "失败");

      /* FreeRTOS 任务表: 看停顿那一刻谁在跑 */
      UBaseType_t n = uxTaskGetNumberOfTasks();
      size_t need = (size_t)(n + 8) * sizeof(TaskStatus_t);
      TaskStatus_t* st = (TaskStatus_t*)malloc(need);
      if (!st) {
        LOG_PRINTLN("[STALL] 任务枚举缓冲分配失败");
      } else {
        UBaseType_t got = uxTaskGetSystemState(st, (UBaseType_t)(need / sizeof(TaskStatus_t)), NULL);
        LOG_PRINTF("[STALL] 任务总数=%u 已枚举=%u\n", (unsigned)n, (unsigned)got);
        for (UBaseType_t i = 0; i < got; ++i) {
          char nm[24];
          const char* p = st[i].pcTaskName;
          size_t k = 0;
          while (p && p[k] && k < sizeof(nm) - 1) { nm[k] = p[k]; k++; }
          nm[k] = 0;
          LOG_PRINTF("[STALL]   %-16s 优先级=%2u 状态=%u\n", nm,
                     (unsigned)st[i].uxCurrentPriority, (unsigned)st[i].eCurrentState);
        }
        free(st);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

/*
 * V1.0.47: 断流空档补行任务
 * ---------------------------------------------------------------------------
 * 板测发现 (Q5): 断流时 socket 读会阻塞最长 12 秒 (SO_RCVTIMEO), 播放任务被卡住,
 * 这段时间**一行 [MP3] 都不打** -> 冻结标准 §2.5 "0 数据秒计入分母" 在断流场景下
 * 无法落地 (qingting 重连轮: 10 次断流空档合计约 176 秒没有窗口行)。
 * 本任务在 "MP3 模式下超过 1.2 秒没有心跳" 时补打一行 0 数据窗口行,
 * 让断流秒也能进入统计分母。只补日志, 不碰任何播放逻辑。
 */
static void hb_task(void* arg) {
  (void)arg;
  for (;;) {
    unsigned long now = millis();
    if (s_mode != 1) {
      /* 不是 MP3 模式 -> 不断重置基准 (切进 MP3 时自然有约 1 秒宽限) */
      s_mp3BeatMs = now;
    } else if (now - s_mp3BeatMs > 1200) {
      uint32_t gapMs = (uint32_t)(now - s_mp3BeatMs);
      s_mp3BeatMs = now;
      /* V1.0.52r3: 补行也按距上一行 (实窗口行或补行) 的时长算窗口, 并取共享帧数 */
      const uint32_t nowHb = (uint32_t)now;
      const uint32_t winMsHb = s_lastRowMs ? (nowHb - s_lastRowMs) : gapMs;
      s_lastRowMs = nowHb;
      const uint32_t winFramesHb = s_decFramesWin;
      s_decFramesWin = 0;

      uint32_t rr  = pcmring::rate();
      uint32_t fs  = s_frameSamples ? s_frameSamples : 1152u;
      uint32_t cur = (uint32_t)pcmring::bufferedFrames();
      uint32_t mn  = pcmring::minLevelFrames();
      uint32_t budget = mp3_dec_budget_us(fs, rr);
      LOG_PRINTF("[MP3] 率=%u 帧长=%u 窗口=%u ms | 读: 字节=0 次数=0 最大=0 间隔max=0 ms | 解码: 帧=%u 供给=%u%% 单帧max=0 us 预算=%u us | 环: 当前=%u 帧(%.2f s) 最低=%u 帧(%.2f s) 本秒最低=%u 帧 欠载=%u(播%u) 等待=%u 累计等待=%u ms 丢弃=0 帧 | I2S: 短写=%u 写耗时=%u/%u ms | 欠载三分类: 源侧=%u 播放器=%u 恢复期=%u | 补=1\n",
                 (unsigned)rr, (unsigned)fs, (unsigned)winMsHb,
                 (unsigned)winFramesHb,
                 (unsigned)((rr > 0) ? (uint32_t)((uint64_t)winFramesHb * (uint64_t)fs * 100ULL / (uint64_t)rr) : 0u),
                 (unsigned)budget,
                 (unsigned)cur, (double)cur / (rr ? (double)rr : 1.0),
                 (unsigned)mn, (double)mn / (rr ? (double)rr : 1.0),
                 (unsigned)s_outMinPub,
                 (unsigned)pcmring::underruns(), (unsigned)pcmring::underrunsPlay(),
                 (unsigned)pcmring::waits(), (unsigned)pcmring::waitMsTotal(),
                 (unsigned)s_i2sShortWrite, (unsigned)s_i2sLastMs, (unsigned)s_i2sMaxMs,
                 (unsigned)s_underSrc, (unsigned)s_underPlayer, (unsigned)s_underRecover);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

/*
 * V1.0.61: STALL (I2S 写耗时异常) 判定阈值按采样率归一。
 *
 * 背景 (板测方 2026-12-23 实测 + 开发侧代码复核):
 *   输出任务每轮固定取 PCM_STAGE_FRAMES (1024) 帧一次性写 I2S, 于是
 *   **理论块时长 = 1024 / 采样率**:
 *     48 kHz -> 21.33 ms   44.1 kHz -> 23.22 ms
 *     32 kHz -> 32.00 ms   24 kHz -> 42.67 ms   22.05 kHz -> 46.44 ms
 *   旧判定是**固定 30 ms** -> 凡理论块本身 > 30 ms 的源 (24 kHz 及以下),
 *   **一次正常写就必然触发** -> STALL 计数与现场倾印请求风暴
 *   (板测实测 24 kHz 源 17 s 内 183 次, 写耗时均值 41.6 ms ~= 理论 42.67 ms)。
 *   48 kHz 下理论块 21.33 ms < 30 ms, 只有真异常才触发 -> 此前所有测量轮都跑在 48 kHz,
 *   所以这个特性此前从未被覆盖。
 *
 * 归一公式: thr = max(30 ms, 1.25 x 1024 / 率)
 *   48 kHz -> 30 ms   (**与旧版一字不变**)
 *   44.1 kHz -> 30 ms (**与旧版一字不变**)
 *   32 kHz -> 40 ms ; 24 kHz -> 53 ms ; 22.05 kHz -> 58 ms ; 16 kHz -> 80 ms
 *   系数取 **1.25** 而不是 1.5: 1.5 会把 48 kHz 抬到 32 ms, 那样历史上「31 ms 单次尖峰」
 *   的事件口径就会失效 (31 ms 不再被记为事件) -> 1.25 + 30 ms 下限让 44.1/48 kHz 行为完全不变,
 *   只把「理论块本身就超 30 ms」的低采样率抬起来。
 *
 * **只改诊断量, 不改任何判据 / 阈值 / 音频通路**: 判据输入是 [OUT]/[AOUT] 的电平与丢帧字段,
 * [STALL] / 写耗时异常只作记录与现场取证。
 */
static inline uint32_t stall_threshold_ms() {
  uint32_t rate = pcmring::rate();
  uint32_t thr  = 30u;
  if (rate >= 8000u) {
    uint32_t scaled = (uint32_t)(((uint64_t)PCM_STAGE_FRAMES * 1250u) / (uint64_t)rate);
    if (scaled > thr) thr = scaled;
  }
  return thr;
}

void i2s_out_task(void* arg) {

  (void)arg;
  unsigned long lastLogMs = millis();
  unsigned long lastStatMs = millis();
  unsigned long emptyMs = 0;
  unsigned long lastLoopMs = millis();
  /* V1.0.45: 本秒"播放器侧异常证据" (供欠载三分类用) */
  static bool     outStallFlag = false;   /* 本秒出现过 I2S 写耗时 > 30 ms */
  static bool     outNewShort  = false;   /* 本秒新增短写 */
  static bool     outNewDrop   = false;   /* 本秒新增丢弃帧 */
  static uint32_t outShortPrev = 0;
  static uint32_t outDropPrev  = 0;
  for (;;) {
    if (!pcmring::ready()) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }

    /*
     * V1.0.45: 实测调度间隙 —— 环形里有数据、但本任务没被调度运行的时长。
     *   这是"网络栈抢占音频"的直接度量, 不依赖任何配置宏 (比打印 WiFi 优先级更硬)。
     */
    {
      unsigned long nowMs = millis();
      uint32_t lvl = pcmring::bufferedFrames();
      /*
       * V1.0.47: 累计本秒最低水位 (输出侧)。
       *   原来的 "最低=" 字段是**起播以来的累计最小值** (整个会话只降不升),
       *   拿它做逐窗口水位分析会失真 (板测 Q2)。这个才是本秒的谷值。
       */
      if (pcmring::started() && lvl < s_outMinFrames) s_outMinFrames = lvl;
      if (lvl > 0) {
        uint32_t gap = (uint32_t)(nowMs - lastLoopMs);
        if (gap > s_outGapMax) s_outGapMax = gap;
      }
      lastLoopMs = nowMs;
    }

    /*
     * V1.0.36: 每秒采一次水位 -> 平均/峰值 (实际缓冲延迟)。
     * 放在最前面, 保证环形空/未起播时也照样采样 (否则统计会偏乐观)。
     */
    if (millis() - lastStatMs >= 1000) {
      lastStatMs = millis();
      pcmring::noteLevelSample((uint32_t)pcmring::bufferedFrames());
      /* V1.0.45: 刷新"本秒异常证据", 供欠载三分类 (B 类) 判定 */
      uint32_t shortNow = s_i2sShortWrite;
      uint32_t dropNow  = pcmring::droppedFrames();
      /* V1.0.47: 发布本秒最低水位, 并重新累计 */
      /* V1.0.52r3: 0xFFFFFFFF 是"本秒没采到样"的哨兵值, 直接发出去会被解析脚本
       * 当成一个巨大的帧数 (板测 V1.0.51 实测 26 行 本秒最低=4294967295, 全在补=1 行)。
       * 这里改成 0 —— V1.0.47r2 的修复, 在 V1.0.49/50/51 这条线上丢了, 本版恢复。 */
      s_outMinPub    = (s_outMinFrames == 0xFFFFFFFFu) ? 0u : s_outMinFrames;
      s_outMinFrames = 0xFFFFFFFFu;

      outNewShort = (shortNow != outShortPrev); outShortPrev = shortNow;
      outNewDrop  = (dropNow  != outDropPrev);  outDropPrev  = dropNow;
      outStallFlag = false;
      /* V1.0.48: 发布增益后客观电平度量 (输出 RMS / 峰值 / 限幅触发) */
      {
        uint32_t cnt = s_outCount;
        float rmsn = cnt ? (float)(sqrt((double)s_outSumSq / (double)cnt) / 32768.0) : 0.0f;
        uint32_t pct = (uint32_t)(rmsn * 400.0f + 0.5f);
        if (pct > 100) pct = 100;
        s_outRmsPct  = pct;
        s_outPeakVal = s_outPeakAbs;
        s_outPeakPreVal = s_outPeakPreAbs;   /* V1.0.51: 限幅前峰值 */
        s_outLimHit  = s_limHitAcc;
        s_outSamples = cnt;
        s_outSumSq   = 0;
        s_outCount   = 0;
        s_outPeakAbs = 0;
        s_outPeakPreAbs = 0;
        s_limHitAcc  = 0;
        s_clsCount   = s_clsAcc;
        s_clsAcc     = 0;
        /* V1.0.51: 每秒发布输出电平明细 —— 削波/失真的离线量化依据。
         *   峰前 = 增益后、限幅**前**的峰值 (dBFS 为正 = 超过满刻度的过载量);
         *   源峰 = 峰前 - 增益 = 源侧等效峰值, 可直接与 PC 侧 astats 的每声道峰值相比;
         *   峰后 = 软限幅之后的峰值 (恒 <= 0 dBFS);
         *   限幅 = 被软限幅命中的样本数 / 总样本数 (占比 = 失真强度的直接度量)。
         *   有了"源峰"和"限幅占比", 就能把 PC 侧 astats 基线与板端实测对上, 验证增益预算表。 */
        {
          static bool limEdgePrev = false;
          /* static 缓冲区: 不占 i2s 任务 (4096 B 栈) 的栈空间 */
          static char bRms[12], bPre[12], bSrc[12], bPost[12], bGain[12];
          const int32_t preDb  = amp_dbfs_c100(s_outPeakPreVal);
          const int32_t postDb = amp_dbfs_c100(s_outPeakVal);
          int32_t rmsDb = -10000;
          if (rmsn > 0.0f) {
            rmsDb = (int32_t)(20.0f * log10f((float)rmsn) * 100.0f);
            if (rmsDb < -10000) rmsDb = -10000;
          }
          int32_t gainDb = -10000;
          if (s_gainQ12 > 0) {
            gainDb = (int32_t)(20.0f * log10f((float)s_gainQ12 / (float)AUDIO_GAIN_Q12_ONE) * 100.0f);
            if (gainDb < -10000) gainDb = -10000;
          }
          int32_t srcDb = -10000;
          if (preDb > -10000) {
            srcDb = preDb - gainDb;
            if (srcDb < -10000) srcDb = -10000;
          }
          fmt_c100(bRms,  sizeof(bRms),  rmsDb);
          fmt_c100(bPre,  sizeof(bPre),  preDb);
          fmt_c100(bSrc,  sizeof(bSrc),  srcDb);
          fmt_c100(bPost, sizeof(bPost), postDb);
          fmt_c100(bGain, sizeof(bGain), gainDb);
          uint32_t hitTot = s_outLimHit;
          uint32_t smpTot = s_outSamples;
          uint32_t pctHit = smpTot ? (uint32_t)((uint64_t)hitTot * 10000ULL / smpTot) : 0;
          LOG_PRINTF("[OUT] RMS=%s dBFS 峰前=%s dBFS 源峰=%s dBFS 峰后=%s dBFS 限幅=%u/%u(%.2f%%) 音量=%d 增益=%s dB 采样率=%u\n",
                     bRms, bPre, bSrc, bPost,
                     (unsigned)hitTot, (unsigned)smpTot, (double)pctHit / 100.0,
                     (int)s_vol, bGain, (unsigned)pcmring::rate());
          /* 上升沿: 增益后峰值超过 16 位满刻度 (真正过载) 时发一行, 不刷屏 */
          bool over = (s_outPeakPreVal > 32767);
          if (over && !limEdgePrev) {
            LOG_PRINTF("[LIM] 数字域过载(增益后超满刻度): 峰前=%s dBFS(>0=过载量) 源峰=%s dBFS 限幅=%u/%u(%.2f%%) 音量=%d 增益=%s dB\n",
                       bPre, bSrc,
                       (unsigned)hitTot, (unsigned)smpTot, (double)pctHit / 100.0,
                       (int)s_vol, bGain);
          }
          limEdgePrev = over;
        }
      }
    }

    /*
     * 预缓冲门控: 攒够 prime 毫秒才起播。
     * V1.0.43: HLS 用 PCM_HLS_PRIME_MS(2 秒), MP3 用 PCM_MP3_PRIME_MS(4 秒)/PCM_MP3_RECONNECT_PRIME_MS(0.5 秒),
     *   两个格式各用各的 —— MP3 生产实时, 不攒这一秒就没有抖动缓冲。
     */
    if (!pcmring::started()) {
      uint32_t r = pcmring::rate();
      uint32_t primeMs = pcmring::primeMs();
      uint32_t prime = (uint32_t)((uint64_t)r * primeMs / 1000ULL);
      if (prime == 0) {
        if (pcmring::bufferedFrames() > 0) pcmring::setStarted(true);
      } else if (pcmring::bufferedFrames() >= prime) {
        pcmring::setStarted(true);
        LOG_PRINTF("[AOUT] 预缓冲 %u 帧 (%.2f 秒) 达标, 开始输出\n",
                   (unsigned)prime, (double)primeMs / 1000.0);
        /* V1.0.45: T3 = 门槛达成 (环形水位达到 prime) */
        g_rst.t3 = (uint32_t)millis();
        g_rst.flags |= 0x04;
      }
      if (!pcmring::started()) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
    }

    /*
     * V1.0.34: 采样率切换握手 —— 主线程正在重建 I2S 时, 先不取新 PCM。
     *   (真正的互斥靠下面的 s_i2sLock: 主线程切采样率也要拿这把锁)
     */
    if (s_rateSwitching) {
      s_outPauseAck = s_outPauseAck + 1;
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }

    /*
     * V1.0.34: 取数 + 写 I2S **全程持有 s_i2sLock**。
     *   主线程切采样率时也要拿这把锁, 于是"旧采样率 PCM 已取到暂存区、
     *   还没写出去"的窗口被彻底关掉 —— 旧 PCM 绝不会按新采样率播出去。
     */
    if (xSemaphoreTake(s_i2sLock, pdMS_TO_TICKS(100)) != pdTRUE) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    int n = pcmring::read(s_stageBuf, PCM_STAGE_FRAMES);
    if (n <= 0) {
      xSemaphoreGive(s_i2sLock);
      /*
       * 环形排空: 连续 250ms 以上才算一次欠载。
       * V1.0.48: 起播前 (输出任务还没真正写过 I2S) 不计欠载 ——
       *   切台后、首帧前的预缓冲期里环形本来就是空的, 那段不是"播放期欠载",
       *   原来还会被兜底判成"播放器消费欠载" (板测 P5)。
       */
      emptyMs += 5;
      if (emptyMs >= 250) {
        emptyMs = 0;
        if (s_outStarted) {
          pcmring::noteUnderrun();
          /*
           * V1.0.45: 欠载三分类 (验收标准 §4.2 的判定顺序, 不可颠倒)
           *   ① 落在恢复窗口 (T1~T4) 内            -> C 网络恢复期间
           *   ② 同秒有播放器侧异常证据              -> B 播放器消费欠载
           *   ③ 否则同秒供给率 < 95%                -> A 源侧供给不足
           *   ④ 兜底: 供给率 >= 95% 且无异常证据    -> B (数据按时到却还是欠载 = 播放器问题)
           * V1.0.48: 同时把判定输入 (供给率 + 证据位) 记下来自述, 供离线逐条复核。
           *   分类顺序与结果完全不变, 只是把依据打印出来 (板测 P4 的 ±1 秒对齐问题)。
           */
          uint8_t ev = 0;
          if (outStallFlag)    ev |= 0x01;
          if (s_decOverBudget) ev |= 0x02;
          if (outNewShort)     ev |= 0x04;
          if (outNewDrop)      ev |= 0x08;
          uint8_t cls;
          if (s_inRecovery) cls = 3;
          else if (ev) cls = 2;
          else if (s_lastSupplyPct < 95) cls = 1;
          else cls = 2;
          if (cls == 1)      s_underSrc     = s_underSrc + 1;
          else if (cls == 2) s_underPlayer  = s_underPlayer + 1;
          else               s_underRecover = s_underRecover + 1;
          s_clsType     = cls;
          s_clsSupply   = s_lastSupplyPct;
          s_clsEvidence = ev;
          s_clsAcc      = s_clsAcc + 1;
        }
      }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    emptyMs = 0;

    /* 增益在输出端施加 (改音量立刻生效); s_stageBuf 保留未增益原始数据 */
    memcpy(s_outBuf, s_stageBuf, (size_t)n * 2 * sizeof(int16_t));
    apply_output_gain(s_outBuf, n * 2);
    diag::set_step(diag::STEP_I2S);
    size_t want = (size_t)n * 2 * sizeof(int16_t);
    size_t written = i2s_write_locked(s_outBuf, want);
    xSemaphoreGive(s_i2sLock);
    /*
     * V1.0.45: T4 = 首帧写入 I2S (恢复起播), 打印恢复时间分解 (验收标准 §3.3)
     *   网络恢复 = T2-T1, 攒音频 = T3-T2, 输出 = T4-T3, 门槛总 = T4-T2 (判定项)
     */
    /*
     * V1.0.47: T4 只能在环形"已起播"(预缓冲门槛达成)之后才记。
     *   切台时旧台的尾数据还在环里, 输出任务会先把它写出去 ——
     *   那一次写会把 T4 提前记到"新台首帧"附近, 于是 [RST] 打出
     *   攒音频=0 输出=0 门槛总=5 ms 的错值 (板测 V1.0.46 已复现)。
     */
    if (!(g_rst.flags & 0x08) && pcmring::started()) {
      g_rst.t4 = (uint32_t)millis();
      g_rst.flags |= 0x08;
      if (g_rst.flags & 0x02) {
        uint32_t net = (g_rst.flags & 0x01) ? (g_rst.t2 - g_rst.t1) : 0;
        uint32_t buf = (g_rst.flags & 0x04) ? (g_rst.t3 - g_rst.t2) : 0;
        uint32_t out = (g_rst.flags & 0x04) ? (g_rst.t4 - g_rst.t3) : 0;
        uint32_t tot = g_rst.t4 - g_rst.t2;
        LOG_PRINTF("[RST] 模式=%s 网络恢复=%u 攒音频=%u 输出=%u 门槛总=%u ms\n",
                   (g_rst.flags & 0x10) ? "断流恢复" : "首次起播",
                   (unsigned)net, (unsigned)buf, (unsigned)out, (unsigned)tot);
      }
      s_inRecovery = false;   /* 恢复窗口关闭 */
    }
    /*
     * V1.0.44: I2S 写耗时异常诊断。
     *   30 分钟轮里出现过 5 次 "解码单帧 max = 63~65 ms", 同一秒 I2S 写耗时也从 19 ms 起到 61~80 ms
     *   -> 解码与输出同时变慢, 是系统级停顿 (网络栈任务抢占), 不是解码器慢。
     *   这里把现场 (堆/水位/优先级) 记下来, 每 5 秒最多一条。
     */
    uint32_t thrMs = stall_threshold_ms();
    if (s_i2sLastMs > thrMs) {
      s_i2sStallCount = s_i2sStallCount + 1;
      /* V1.0.47: 每次停顿都交一份现场给取证任务 (30 分钟轮只有个位数次, 不节流) */
      s_ftsWriteMs = s_i2sLastMs;
      s_ftsGapMs   = s_outGapMax;
      s_ftsWater   = pcmring::bufferedFrames();
      s_ftsThrMs   = thrMs;
      s_ftsReq     = s_ftsReq + 1;
      if (millis() - s_i2sStallLogMs >= 5000) {
        s_i2sStallLogMs = millis();
        LOG_PRINTF("[AOUT] I2S 写耗时异常 %u ms (累计 %u 次, 堆=%u, 水位=%u 帧, 输出任务优先级=%u, 调度间隙=%u ms, 阈值=%u ms)\n",
                   (unsigned)s_i2sLastMs, (unsigned)s_i2sStallCount,
                   (unsigned)ESP.getFreeHeap(), (unsigned)pcmring::bufferedFrames(),
                   (unsigned)(s_i2sTask ? uxTaskPriorityGet(s_i2sTask) : 0u),
                   (unsigned)s_outGapMax, (unsigned)thrMs);
      }
    }

    /* V1.0.34: 写入结果必须处理 —— 没写出去的部分放回环形队首重试 */
    if (written < want) {
      s_i2sFailStreak = s_i2sFailStreak + 1;
      int done = (int)(written / (2 * sizeof(int16_t)));
      int lost = n - done;
      if (lost > 0) {
        if (s_i2sFailStreak <= 5 && pcmring::unread(&s_stageBuf[done * 2], lost)) {
          s_i2sPushback += (uint32_t)lost;
        } else {
          /* 连续失败太多 (I2S 可能坏了): 不再无限重试, 直接计为丢失 */
          s_i2sLostFrames += (uint32_t)lost;
          LOG_PRINTF("[AOUT] I2S 短写 %u 帧无法放回环形, 已丢失 (连续失败 %u 次, 累计丢 %u 帧)\n",
                     (unsigned)lost, (unsigned)s_i2sFailStreak, (unsigned)s_i2sLostFrames);
        }
      }
    } else {
      s_i2sFailStreak = 0;
    }

    s_outStarted = true;   /* V1.0.48: 已经真正写过 I2S -> 起播前不再计欠载 */
    s_playing = true;
    s_progressMs = millis();
    if (s_state != audio::PlayerState::Playing) s_state = audio::PlayerState::Playing;

    if (millis() - lastLogMs >= 10000) {
      lastLogMs = millis();
      uint32_t r = pcmring::rate();
      LOG_PRINTF("[AOUT] 当前=%u 帧 (%.2f 秒) 平均=%u 帧 (%.2f 秒) 峰值=%u 帧 (%.2f 秒) 高水位=%u 帧 (%.2f 秒) 容量=%u 帧 (%.2f 秒) 欠载=%u(播%u) 等待=%u 累计等待=%u ms 丢弃=%u 帧(累计%u) 短写=%u 放回=%u 丢失=%u 冲突=%u 写耗时=%u/%u ms 采样率=%u 采样=%u 次 | 输出: RMS=%u 峰值=%d 限幅=%u/%u\n",
                 (unsigned)pcmring::bufferedFrames(),
                 (double)pcmring::bufferedFrames() / (r ? (double)r : 1.0),
                 (unsigned)pcmring::avgLevelFrames(),
                 (double)pcmring::avgLevelFrames() / (r ? (double)r : 1.0),
                 (unsigned)pcmring::peakLevelFrames(),
                 (double)pcmring::peakLevelFrames() / (r ? (double)r : 1.0),
                 (unsigned)pcmring::hwmFrames(),
                 (double)pcmring::hwmFrames() / (r ? (double)r : 1.0),
                 (unsigned)pcmring::capacityFrames(),
                 (double)pcmring::capacityFrames() / (r ? (double)r : 1.0),
                 (unsigned)pcmring::underruns(), (unsigned)pcmring::underrunsPlay(),
                 (unsigned)pcmring::waits(), (unsigned)pcmring::waitMsTotal(),
                 (unsigned)pcmring::drops(), (unsigned)pcmring::droppedFrames(),
                 (unsigned)s_i2sShortWrite, (unsigned)s_i2sPushback,
                 (unsigned)s_i2sLostFrames, (unsigned)pcmring::producerConflicts(),
                 (unsigned)s_i2sLastMs, (unsigned)s_i2sMaxMs, (unsigned)r,
                 (unsigned)pcmring::levelSamples(),
                 (unsigned)s_outRmsPct, (int)s_outPeakVal,
                 (unsigned)s_outLimHit, (unsigned)s_outSamples);
    }
  }
}

/* V1.0.15: 一次性提示 (播放任务 -> 主循环 toast) */
void post_notice(const char* msg) {
  strncpy(s_noticeText, msg, sizeof(s_noticeText) - 1);
  s_noticeText[sizeof(s_noticeText) - 1] = 0;
  s_noticePending = true;
}

void player_task(void* arg) {
  (void)arg;
  /*
   * 注意: 这些任务本来就没有被订阅进任务看门狗 (CONFIG_ESP_TASK_WDT_INIT
   * 只挂空闲任务), 调 esp_task_wdt_delete(NULL) 会刷
   * "E task_wdt: delete_entry(task not found)" 噪声日志, 所以这里不调。
   * 网络慢路径的兜底交给 audio::service() 里的卡死检测 (15 秒打断 socket)。
   */
  /* V1.0.12: 同台失败重试与退避状态 (用户换台/重播时清零) */
  int  attempt = 0;        /* 本轮选台 MP3 连续失败/重连次数 */
  bool mp3Played = false;  /* V1.0.15: 本轮 MP3 是否播出过 (HLS 播过不算, 防回退后无限重试) */
  bool everPlayed = false; /* 本轮是否播出过 (HLS 或 MP3) */
  /*
   * V1.0.42: 本轮 MP3 是否**真的起播过** (起播门槛达成, 用户听到过声音)。
   * 不能用 mp3Played 当"首次 vs 重连"的判据: mp3Played 在"解出第一个 MP3 帧"
   * 时就置位, 而首次起播要攒满 4 秒预缓冲 —— 这 4 秒里如果源断流, 用户一声都没听到,
   * 却被误判成"重连"而用 0.5 秒短门槛, 首次播放的抖动缓冲就白攒了。
   * 正确判据是输出任务在门槛达成时置的 started 标志。
   * 换台 (s_newReq) / 停播 (s_stopReq) 时清零。
   */
  bool mp3EverStarted = false;
  /* V1.0.15: HLS 状态 */
  bool useHls = false;
  int  hlsFail = 0;        /* HLS 连续失败次数 (播出过清零) */
  int  hlsRetryN = 0;      /* HLS 重试序号 (日志用) */
  bool hlsPlayed = false;  /* 本轮 HLS 是否播出过 (日志 已播过=0/1) */
  auto wait_retry = [](unsigned long ms) -> bool {
    unsigned long t0 = millis();
    while (millis() - t0 < ms && !s_stopReq && !s_playReq) delay(25);
    return (!s_stopReq && !s_playReq);
  };
  for (;;) {
    if (s_stopReq) {
      s_stopReq = false;
      s_playing = false;
      s_state = audio::PlayerState::Idle;
      s_level = 0;
      s_mode = 0;
      attempt = 0;
      everPlayed = false;
      mp3Played = false;
      mp3EverStarted = false;   /* V1.0.42: 停播 -> 下次是首次起播 */
      useHls = false;
      hlsFail = 0;
      hlsRetryN = 0;
      hlsPlayed = false;
      s_stream.close();
      delay(20);
      continue;
    }
    if (!s_playReq) {
      delay(20);
      continue;
    }
    s_playReq = false;
    /* V1.0.34: 音频输出链路不可用 -> 明确报错并停下, 不做无意义的解码与重连 */
    if (!s_audioOutOk) {
      s_state = audio::PlayerState::Error;
      s_failNotice = true;
      post_notice("音频输出不可用");
      LOG_PRINTLN("[AUD] 音频输出不可用 (PCM 环形缓冲或 I2S 输出任务未就绪), 停止播放");
      continue;
    }
    if (s_newReq) {
      s_newReq = false;
      attempt = 0;
      everPlayed = false;
      mp3Played = false;
      mp3EverStarted = false;   /* V1.0.42: 换台 -> 下次是首次起播 */
      hlsFail = 0;
      hlsRetryN = 0;
      hlsPlayed = false;
      s_feedFailedRate = 0;
#if CONFIG_RADIO_HLS
      useHls = (s_hlsUrl.length() > 0);
#else
      useHls = false;
#endif
    }

    /* ===================== V1.0.15: HLS 优先 ===================== */
#if CONFIG_RADIO_HLS
    if (useHls) {
      if (!store::hls_enabled()) {
        LOG_PRINTLN("[HLS] 设置中已关闭 HLS 播放, 直接使用 MP3");
        useHls = false;
        s_playReq = true;
        continue;
      }
      /* V1.0.17: 修「内存不足，已跳过 HLS」误伤。
       * 旧逻辑看的是**瞬时**空闲堆: <= 60KB 就直接放弃 HLS。但实测堆本来就在
       * 19K~63K 之间来回跳 (一次 TLS 重连或一次目录刷新就能压到 30K), 于是纯 HLS
       * 省台被直接误杀, 用户屏幕上弹「内存不足」。现在改成: 低水位先等堆回升再
       * 重试, 连续 6 次 (约 1.8s) 仍不回升才降级 MP3, 提示语也不再说「内存不足」。 */
      {
        const uint32_t kHlsLowHeap = 24576u;   /* 24KB 以下才算真紧张 */
        if ((uint32_t)ESP.getFreeHeap() <= kHlsLowHeap) {
          bool recovered = false;
          for (int w = 0; w < 6; ++w) {
            vTaskDelay(pdMS_TO_TICKS(300));
            if ((uint32_t)ESP.getFreeHeap() > kHlsLowHeap) { recovered = true; break; }
          }
          if (!recovered) {
            LOG_PRINTF("[HLS] 空闲堆持续低于 %u B, 降级 MP3\n", (unsigned)kHlsLowHeap);
            post_notice("内存紧张，HLS 暂不可用");
            useHls = false;
            s_playReq = true;
            continue;
          }
          LOG_PRINTF("[HLS] 内存回升到 %u B, 继续 HLS\n", (unsigned)ESP.getFreeHeap());
        }
      }
      s_mode = 2;
      s_state = audio::PlayerState::Connecting;
      s_progressMs = millis();
      set_stage(4);
      diag::set_step(diag::STEP_OPEN);
      diag::set_note("打开 HLS");
      bool started = hls::start(s_hlsUrl);
      if (!started) {
        LOG_PRINTLN("[HLS] HLS 任务未就绪");
        s_mode = 0;
        hlsFail++;
        hlsRetryN++;
      } else {
        bool aborted = false;
        while (!hls::done()) {
          if (s_stopReq || s_playReq) { hls::abort(); aborted = true; break; }
          vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (aborted) {
          unsigned long t0 = millis();
          while (!hls::done() && millis() - t0 < 3000) vTaskDelay(pdMS_TO_TICKS(20));
          s_mode = 0;
          s_state = audio::PlayerState::Idle;
          continue;
        }
        s_mode = 0;
        if (hls::ok()) {
          hlsPlayed = true;
          everPlayed = true;
          hlsFail = 0;
          unsigned long waitMs = (hlsRetryN <= 0) ? RETRY_WAIT_1_MS : ((hlsRetryN == 1) ? RETRY_WAIT_2_MS : RETRY_WAIT_3_MS);
          hlsRetryN++;
          s_state = audio::PlayerState::Reconnecting;
          diag::set_note("等待重连");
          LOG_PRINTF("[HLS] 重试第 %d 次, %lu ms 后重连 (已播过=%d)\n",
                     hlsRetryN, waitMs, hlsPlayed ? 1 : 0);
          if (!wait_retry(waitMs)) {
            if (s_stopReq) { s_state = audio::PlayerState::Idle; attempt = 0; useHls = false; }
            continue;
          }
          s_playReq = true;
          continue;
        }
        hlsFail++;
        hlsRetryN++;
      }
      if (hlsFail >= 3) {
        LOG_PRINTF("[HLS] 失败 3 次, 回退 MP3 地址\n");
        if (s_url.length()) {
          LOG_PRINTF("[AUD] 回退 MP3: %s\n", s_url.c_str());
          useHls = false;
          hlsFail = 0;
          hlsRetryN = 0;
          mp3Played = false;
          attempt = 0;
          s_playReq = true;
          continue;
        }
        s_state = audio::PlayerState::Error;
        s_failNotice = true;
        LOG_PRINTLN("[HLS] 无 MP3 兜底地址, 停止重试 (请手动换台)");
        useHls = false;
        continue;
      }
      unsigned long waitMs = (hlsFail <= 1) ? RETRY_WAIT_FAST_1_MS : RETRY_WAIT_FAST_2_MS;
      s_state = audio::PlayerState::Reconnecting;
      diag::set_note("等待重连");
      LOG_PRINTF("[HLS] 重试第 %d 次, %lu ms 后重连 (已播过=%d)\n",
                 hlsRetryN, waitMs, hlsPlayed ? 1 : 0);
      if (!wait_retry(waitMs)) {
        if (s_stopReq) { s_state = audio::PlayerState::Idle; attempt = 0; useHls = false; }
        continue;
      }
      s_playReq = true;
      continue;
    }
#endif

    /* 纯 HLS 台 (无 MP3 兜底) 在 HLS 未启用/失败后无法播放 */
    if (s_url.length() == 0) {
      s_state = audio::PlayerState::Error;
      s_failNotice = true;
      LOG_PRINTLN("[AUD] 该台没有可用的 MP3 地址 (HLS 不可用), 停止重试");
      continue;
    }

    s_mode = 1;
    set_stage(5);
    diag::set_step(diag::STEP_OPEN);
    diag::set_note("打开流");
    s_state = audio::PlayerState::Connecting;
    s_progressMs = millis();

    bool opened = s_stream.open(s_url, 12000);
    if (!opened && s_url.startsWith("https://")) {
      /* 很多电台 http / https 都开着: https 慢或证书怪时直接退回 http */
      String alt = "http://" + s_url.substring(8);
      LOG_PRINTF("[AUD] https 打不开, 改用 http: %s\n", alt.c_str());
      diag::set_step(diag::STEP_OPEN);
      opened = s_stream.open(alt, 8000);
    }
    if (!opened) {
      LOG_PRINTF("[AUD] 连接失败 %s (%s)\n", s_url.c_str(), s_stream.error().c_str());
      attempt++;
      if (!mp3Played && attempt > 2) {
        /* V1.0.12: 同台最多重试 2 次仍打不开 -> 停在当前台提示, 不再自动换台 */
        s_state = audio::PlayerState::Error;
        s_failNotice = true;
        LOG_PRINTF("[AUD] 该台连续 %d 次打开失败, 停止重试 (请手动换台)\n", attempt);
        continue;
      }
      unsigned long waitMs;
      if (mp3Played) waitMs = (attempt <= 1) ? RETRY_WAIT_1_MS : ((attempt == 2) ? RETRY_WAIT_2_MS : RETRY_WAIT_3_MS);
      else           waitMs = (attempt <= 1) ? RETRY_WAIT_FAST_1_MS : RETRY_WAIT_FAST_2_MS;
      s_state = audio::PlayerState::Reconnecting;
      diag::set_note("等待重连");
      LOG_PRINTF("[AUD] 同台重试第 %d 次, %lu ms 后重连 (已播过=%d)\n",
                 attempt, waitMs, mp3Played ? 1 : 0);
      if (!wait_retry(waitMs)) {
        if (s_stopReq) { s_state = audio::PlayerState::Idle; attempt = 0; mp3Played = false; }
        continue;
      }
      s_playReq = true;
      continue;
    }
    LOG_PRINTF("[AUD] HTTP %d  type=%s  chunked=%d  icy-metaint=%d\n",
               s_stream.status(), s_stream.contentType().c_str(),
               s_stream.chunked() ? 1 : 0, s_stream.metaint());
    set_stage(6);

    buffer_reset();
    mp3dec_init(&s_dec);
    /* V1.0.33: MP3 也走 PCM 环形
     * V1.0.37: MP3 生产实时, 原来"来了就播"导致环形水位常年 0.00 秒 (没有抖动缓冲),
     *   网络一抖就断音; 现在独立攒 PCM_MP3_PRIME_MS 再开播 (V1.0.40 起 4 秒)。
     * V1.0.41: 区分"首次起播"与"断流重连":
     *   mp3Played 为真 = 本轮这个台已经播出过, 现在是断流后的重连 ->
     *   缓冲早已耗空, 长门槛只会让每次重连后多等几秒, 所以用短门槛快速恢复;
     *   mp3Played 为假 = 还没播出过 (首次, 或连上就没解出帧) -> 用长门槛建立抖动缓冲。
     *   判据直接用现成的 mp3Played, 不新增状态变量。 */
    uint32_t mp3PrimeMs = mp3EverStarted ? PCM_MP3_RECONNECT_PRIME_MS : PCM_MP3_PRIME_MS;
    LOG_PRINTF("[AUD] MP3 起播预缓冲 %u ms (%s)\n", (unsigned)mp3PrimeMs,
               mp3EverStarted ? "断流重连, 快速恢复" : "首次起播, 建立抖动缓冲");
    pcmring::flush();
    s_outStarted = false;   /* V1.0.48: 新一次起播 -> 起播前不计欠载 */
    /* V1.0.43: MP3 路径的容量/软高水位单独设置 (6 秒/6 秒),
     *   4 秒起播门槛才成立 (门槛必须严格小于高水位);
     *   不影响 HLS 的 4 秒/4 秒 与 2 秒门槛。
     * V1.0.44: 三项合并成一次原子设置, 不留"新容量已生效但上一条路径的门槛还在"的中间态。 */
    pcmring::configure(PCM_RING_CAP_SECONDS_MP3, PCM_RING_HWM_SECONDS_MP3, mp3PrimeMs);
    pcmring::setStarted(false);
    /* V1.0.38: MP3 诊断统计 (水位/欠载/等待) 从本次起播重新计数 */
    pcmring::resetLevelStats();
    /* V1.0.34: 登记生产者任务 (MP3), 防止与 HLS 生产者同时写环形 */
    pcmring::setProducerTask(s_playerTask);

    bool played = false;
    bool badStream = false;    /* 连续找不到帧头 -> 判定不是 MP3 流 */
    int  emptyReads = 0;
    int  frames = 0;
    int  resyncBytes = 0;      /* 连续找不到帧头的字节数 */
    bool firstFrame = true;
    bool t2Marked = false;          /* V1.0.45: T2 (首个有效帧) 只记一次 */
    unsigned long lastDataMs = millis();
    unsigned long startMs = millis();
    unsigned long lastBeatMs = startMs;
    /*
     * V1.0.38: MP3 专属诊断 —— 把四类原因分开量:
     *   A 网络到达不连续: 读字节 / 读次数 / 最大单次读 / 两次到货最大间隔
     *   B 解码跟不上    : 本秒解码帧数 / 单帧最大解码耗时
     *   C 环形频繁欠载  : 当前水位 / 最低水位 / 欠载累计 / 播放期欠载 / 环写等待 / 累计等待 ms / 丢弃帧
     *   D I2S 输出异常  : 短写次数 / 最近写耗时 / 最大写耗时
     */
    uint32_t diagReadBytes = 0;   /* 本秒读到的字节 */
    uint32_t diagReadCount = 0;   /* 本秒读到数据的次数 */
    uint32_t diagReadMax = 0;     /* 本秒单次最大读 */
    uint32_t diagGapMax = 0;      /* 本秒两次"读到数据"的最大间隔 (ms) */
    unsigned long diagLastDataMs = 0;
    uint32_t diagDecFrames = 0;   /* 本秒解码帧数 */
    uint32_t diagDecUsMax = 0;    /* 本秒单帧最大解码耗时 (us) */
    uint32_t diagFrameSamples = 1152u; /* V1.0.45: 当前帧长 (供给率分子用) */
    /* V1.0.40: 供给率跟踪 —— 区分"源推送速率不足"与"缓冲/输出端问题" */
    uint32_t diagLowSupply = 0;   /* 连续供给不足秒数 */
    unsigned long diagWarnMs = 0; /* 上次告警时刻 (0 = 未告警过) */

    while (!s_stopReq && !s_playReq) {
      /* 1) 把缓冲区里能解的帧都解掉 */
      bool needMore = false;
      while (s_len >= 4) {
        const uint8_t* p = s_buf + s_head;
        int flen = mp3_frame_len(p, s_len);
        if (flen <= 0) {
          /*
           * 没有合法帧头 -> O(n) 重新同步 (原来是一个字节一个字节地 memmove,
           * 32KB 缓冲能吃掉 CPU 几秒, CPU0 空闲任务饿死 -> 看门狗复位)
           */
          uint8_t* q = (uint8_t*)memchr(p, 0xFF, (size_t)(s_len - 3));
          int skip = q ? (int)(q - p) : (s_len - 3);
          if (skip <= 0) skip = 1;
          s_head += skip;
          s_len -= skip;
          resyncBytes += skip;
          if (resyncBytes > 24576) {
            LOG_PRINTF("[AUD] 连续 %d 字节没有 MP3 帧头 (不是 MP3 流?)\n", resyncBytes);
            badStream = true;
            s_len = 0;
            s_head = 0;
            break;
          }
          continue;
        }
        if (s_len < flen) { needMore = true; break; }

        diag::set_step(diag::STEP_DECODE);
        mp3dec_frame_info_t info = {};
        /* V1.0.38: 单帧解码耗时 (判断是不是"解码速度跟不上") */
        uint32_t decT0 = (uint32_t)micros();
        int samples = mp3dec_decode_frame(&s_dec, p, flen, s_pcm, &info);
        uint32_t decUs = (uint32_t)micros() - decT0;
        if (decUs > diagDecUsMax) diagDecUsMax = decUs;
        diagDecFrames++;
        s_decFramesWin = s_decFramesWin + 1;   /* V1.0.52r3: 共享计数 */
        int consumed = info.frame_bytes > 0 ? info.frame_bytes : flen;

        if (samples > 0) {
          resyncBytes = 0;
          frames++;
          if (firstFrame) {
            firstFrame = false;
            set_stage(7);
            LOG_PRINTF("[AUD] 首个 MP3 帧: %d Hz / %d 声道\n", info.hz, info.channels);
          }
          /* V1.0.45: 帧长 (供给率分子) + T2 = 重新收到第一个有效音频帧 */
          diagFrameSamples = mp3_frame_samples(info.hz);
          s_frameSamples = diagFrameSamples;   /* V1.0.47: 断流空档补行用 */
          if (!t2Marked) {
            t2Marked = true;
            g_rst.t2 = (uint32_t)millis();
            g_rst.t3 = 0; g_rst.t4 = 0;
            g_rst.flags = (uint8_t)((g_rst.flags & 0x11) | 0x02);
          }
          int ch = info.channels > 0 ? info.channels : 1;
          /* V1.0.15: 统一走 feed_pcm (采样率热切换/电平/增益/I2S), 与 HLS 同一入口 */
          audio::feed_pcm(s_pcm, samples, ch, (uint32_t)info.hz);
          played = true;
          mp3Played = true;
          everPlayed = true;
          attempt = 0;
        }

        s_head += consumed;
        s_len -= consumed;
        if (s_head > kBufCap / 2) buffer_compact();
      }
      if (needMore) { /* 继续读数据 */ }
      if (badStream) break;

      /* 2) 读数据 */
      if (s_head + s_len >= kBufCap) buffer_compact();
      if (s_head + s_len >= kBufCap) { s_len = 0; s_head = 0; }

      int n = 0;
      if (s_head + s_len < kBufCap) {
        diag::set_step(diag::STEP_BODY);
        n = s_stream.read(s_buf + s_head + s_len, (size_t)(kBufCap - s_head - s_len));
      }
      s_progressMs = millis();
      if (n > 0) {
        s_len += n;
        lastDataMs = millis();
        emptyReads = 0;
        /* V1.0.38: 读取量 / 到货间隔诊断 (判断是不是"网络数据到达不连续") */
        diagReadBytes += (uint32_t)n;
        diagReadCount++;
        if ((uint32_t)n > diagReadMax) diagReadMax = (uint32_t)n;
        if (diagLastDataMs != 0) {
          uint32_t gap = (uint32_t)(millis() - diagLastDataMs);
          if (gap > diagGapMax) diagGapMax = gap;
        }
        diagLastDataMs = millis();
      } else if (n < 0) {
        LOG_PRINTLN("[AUD] 连接断开");
        rst_mark_t1(lastDataMs, "连接断开");
        break;
      } else {
        emptyReads++;
        if (emptyReads > 100) {       /* ~5s 无数据 */
          LOG_PRINTLN("[AUD] 长时间无数据");
          rst_mark_t1(lastDataMs, "长时间无数据");
          break;
        }
        delay(20);
      }
      if (millis() - lastDataMs > 8000) {
        LOG_PRINTLN("[AUD] 读取超时");
        rst_mark_t1(lastDataMs, "读取超时");
        break;
      }

      /* V1.0.42: 检测起播门槛是否真的达成 (输出任务达成时 setStarted(true)) */
      if (!mp3EverStarted && pcmring::started()) mp3EverStarted = true;

      /* 3) 让出 CPU: 播放任务优先级高, 不让位会把空闲任务饿死 -> 看门狗复位 */
      vTaskDelay(1);

      /* 心跳: 每秒一行, 实机定位"卡在哪一步"全靠它 */
      if (millis() - lastBeatMs >= 1000) {
        /*
         * V1.0.47: 本窗口实际时长。
         *   原来供给率按"一行 = 1 秒"算, 但环形满时读侧背压会把窗口拉长
         *   (实测 1.1197 秒, 最长 1.45 秒), 于是固件打印的供给率虚高 11.5 点
         *   (板测 Q1)。把这个真实时长打出来, 离线就能按实际窗口归一。
         */
        /* V1.0.52r3: 窗口改成距上一行 (实窗口行或补行) 的时长,
           于是各行窗口首尾相接, 不再与补行重复计入同一段时间。
           移植 V1.0.47r3 —— 使 V1.0.52 的 [MP3] 行与 V1.0.47r5 判定轮可比。 */
        const uint32_t nowBeat = (uint32_t)millis();
        uint32_t winMs = s_lastRowMs ? (nowBeat - s_lastRowMs)
                                     : (nowBeat - (uint32_t)lastBeatMs);
        s_lastRowMs = nowBeat;
        lastBeatMs = nowBeat;

        s_mp3BeatMs = lastBeatMs;   /* 断流空档补行任务靠它判断"多久没心跳了" */
        s_bytes = s_stream.total_read();
        s_frames = frames;
        s_resync = resyncBytes;
        LOG_PRINTF("[HB] 读=%lu 帧=%d 缓冲=%d 重同步=%d op=%d 块余=%ld eof=%d 堆=%u\n",
                   (unsigned long)s_bytes, frames, s_len, resyncBytes,
                   s_stream.last_op(), (long)s_stream.chunk_remain(),
                   s_stream.eof() ? 1 : 0, (unsigned)ESP.getFreeHeap());

        /* V1.0.38: MP3 专属诊断行 (每秒一条) */
        {
          uint32_t rr = pcmring::rate();
          uint32_t cur = (uint32_t)pcmring::bufferedFrames();
          uint32_t minf = pcmring::minLevelFrames();
          /*
           * V1.0.40: 供给率 = 本秒解码帧数 / 实时需求帧数。
           *   MPEG1 Layer III 帧长 1152 samples, 所以实时需求帧率 = 采样率 / 1152。
           *   供给率 < 100% 表示这个电台源推送得比实时慢, 缓冲会被持续抽干,
           *   这是"源的问题", 不是固件或输出端的问题。
           */
          /*
           * V1.0.45: 分子按**实际帧长**算 (MPEG-1 Layer III = 1152, MPEG-2 = 576, MPEG-2.5 = 384)。
           *   对当前全部音源 (44.1/48 kHz, MPEG-1) 与旧公式 (115200 = 1152×100) **完全等价**,
           *   只是把"帧长"显式化, 避免 MPEG-2 源把供给率高估 2 倍。
           */
          uint32_t frameSamples = diagFrameSamples ? diagFrameSamples : 1152u;
          /* V1.0.52r3: 用共享计数 (与本行窗口对齐) */
          const uint32_t winFrames = s_decFramesWin;
          uint32_t supplyPct = (rr > 0)
              ? (uint32_t)((uint64_t)winFrames * (uint64_t)frameSamples * 100ULL / (uint64_t)rr)
              : 0;

          /* V1.0.45: 解码单帧预算 = 实时帧周期的一半, 超了就是解码侧异常 (B 类证据) */
          uint32_t decBudgetUs = mp3_dec_budget_us(frameSamples, rr);
          s_decOverBudget = (decBudgetUs > 0 && diagDecUsMax > decBudgetUs);
          s_decUsMaxNow   = diagDecUsMax;
          s_lastSupplyPct = supplyPct;
          if (winFrames > 0 && supplyPct < 95) {
            diagLowSupply++;
          } else {
            diagLowSupply = 0;
          }
          /* 连续供给不足 -> 明确告警, 免得把源的问题误判成固件问题 */
          if (diagLowSupply >= 10 && (diagWarnMs == 0 || millis() - diagWarnMs >= 30000)) {
            diagWarnMs = millis();
            LOG_PRINTF("[MP3] 警告: 该电台源供给率仅 %u%% (连续 %u 秒低于实时), 播放期欠载=%u。缓冲再大也撑不住, 建议更换电台。\n",
                       (unsigned)supplyPct, (unsigned)diagLowSupply,
                       (unsigned)pcmring::underrunsPlay());
          }
          /*
           * V1.0.45: 行首放"算 S 必需的字段" (率/帧长), 后面是诊断字段, 末尾是欠载三分类计数。
           *   字段顺序保持既有相邻关系 (帧= 供给= / 最大= 间隔max= / 当前= 帧( s) / 最低= 帧( s)),
           *   现场解析脚本按后置标签锚定, 全部不受影响。
           */
          LOG_PRINTF("[MP3] 率=%u 帧长=%u 窗口=%u ms | 读: 字节=%u 次数=%u 最大=%u 间隔max=%u ms | 解码: 帧=%u 供给=%u%% 单帧max=%u us 预算=%u us | 环: 当前=%u 帧(%.2f s) 最低=%u 帧(%.2f s) 本秒最低=%u 帧 欠载=%u(播%u) 等待=%u 累计等待=%u ms 丢弃=%u 帧 | I2S: 短写=%u 写耗时=%u/%u ms | 欠载三分类: 源侧=%u 播放器=%u 恢复期=%u | 输出: RMS=%u 峰值=%d 限幅=%u/%u | 欠载判定: 类型=%u 供给=%u%% 证据=%u 次=%u\n",
                     (unsigned)rr, (unsigned)frameSamples, (unsigned)winMs,
                     (unsigned)diagReadBytes, (unsigned)diagReadCount,
                     (unsigned)diagReadMax, (unsigned)diagGapMax,
                     (unsigned)winFrames, (unsigned)supplyPct, (unsigned)diagDecUsMax,
                     (unsigned)decBudgetUs,
                     (unsigned)cur, (double)cur / (rr ? (double)rr : 1.0),
                     (unsigned)minf, (double)minf / (rr ? (double)rr : 1.0),
                     (unsigned)s_outMinPub,
                     (unsigned)pcmring::underruns(), (unsigned)pcmring::underrunsPlay(),
                     (unsigned)pcmring::waits(), (unsigned)pcmring::waitMsTotal(),
                     (unsigned)pcmring::droppedFrames(),
                     (unsigned)s_i2sShortWrite, (unsigned)s_i2sLastMs,
                     (unsigned)s_i2sMaxMs,
                     (unsigned)s_underSrc, (unsigned)s_underPlayer, (unsigned)s_underRecover,
                     (unsigned)s_outRmsPct, (int)s_outPeakVal,
                     (unsigned)s_outLimHit, (unsigned)s_outSamples,
                     (unsigned)s_clsType, (unsigned)s_clsSupply,
                     (unsigned)s_clsEvidence, (unsigned)s_clsCount);
          diagReadBytes = 0; diagReadCount = 0; diagReadMax = 0; diagGapMax = 0;
          diagDecFrames = 0; diagDecUsMax = 0;
          s_decFramesWin = 0;   /* V1.0.52r3: 清共享计数 */
        }
      }
    }

    s_stream.close();
    s_playing = false;
    s_level = 0;
    s_mode = 0;

    if (s_stopReq || s_playReq) {
      s_state = audio::PlayerState::Idle;
      s_inRecovery = false;   /* V1.0.45: 停播/换台 -> 恢复窗口关闭 */
      continue;
    }
    /* V1.0.12 不再自动换台:
     *   - 没播出过 (不是 MP3 / 没解出帧): 同台最多重试 2 次, 仍失败停在当前台并提示;
     *   - 播出过 (断流/卡死/重连后又失败): 永远留在当前台, 按 1.5s -> 3s -> 5s 退避重连。 */
    if (badStream || !played) {
      LOG_PRINTF("[AUD] %s\n", badStream ? "音频流不是 MP3" : "打开后没解出任何 MP3 帧");
      if (!mp3Played) {
        attempt++;
        if (attempt > 2) {
          s_state = audio::PlayerState::Error;
          s_failNotice = true;
          LOG_PRINTF("[AUD] 该台连续 %d 次无法播放, 停止重试 (请手动换台)\n", attempt);
          continue;
        }
        unsigned long waitMs = (attempt == 1) ? RETRY_WAIT_FAST_1_MS : RETRY_WAIT_FAST_2_MS;
        s_state = audio::PlayerState::Reconnecting;
        LOG_PRINTF("[AUD] 同台重试第 %d 次, %lu ms 后重连\n", attempt, waitMs);
        if (!wait_retry(waitMs)) {
          if (s_stopReq) { s_state = audio::PlayerState::Idle; attempt = 0; mp3Played = false; }
          continue;
        }
        s_playReq = true;
        continue;
      }
    }
    {
      /* 保持当前台退避重连 (mp3Played=true 永不放弃; 初次失败走到这里仅当已播过) */
      if (!mp3Played) { s_state = audio::PlayerState::Idle; continue; }
      unsigned long waitMs = (attempt <= 0) ? RETRY_WAIT_1_MS : ((attempt == 1) ? RETRY_WAIT_2_MS : RETRY_WAIT_3_MS);
      attempt++;
      s_state = audio::PlayerState::Reconnecting;
      set_stage(11);
      LOG_PRINTF("[AUD] 保持当前台重连, %lu ms 后重试 (第 %d 次)\n", waitMs, attempt);
      if (!wait_retry(waitMs)) {
        if (s_stopReq) { s_state = audio::PlayerState::Idle; attempt = 0; mp3Played = false; }
        continue;
      }
      s_playReq = true;
    }
  }
}

} // namespace

namespace audio {

bool begin() {
  set_stage(1);

  /* V1.0.21: 频谱采集模块初始化 (预计算 Hann 窗 + 清空环形缓冲) */
  scope::begin();

  /*
   * 不再调用 Wire.begin(): 触摸 (lcd.begin) 已经在同一个 I2C0 上初始化过,
   * 这里只复用 lgfx::i2c 的端口; 万一触摸还没初始化, 才由 LovyanGFX 初始化一次。
   */
  if (!lgfx::i2c::isInitialized(kCodecI2cPort)) {
    auto r = lgfx::i2c::init(kCodecI2cPort, PIN_TP_SDA, PIN_TP_SCL);
    LOG_PRINTF("[AUD] I2C0 初始化 (lgfx) %s\n", r.has_value() ? "OK" : "失败");
  } else {
    LOG_PRINTLN("[AUD] I2C0 已由触摸初始化, 复用同一总线");
  }

  if (!s_i2sLock) s_i2sLock = xSemaphoreCreateMutex();

  /* 探测 ES8311 (触摸也在同一条 I2C 上, 地址 0x38) */
  uint8_t id1 = 0, id2 = 0, id3 = 0;
  bool ok = codec_read(ES8311_CHIPID1_REGFD, id1) &&
            codec_read(ES8311_CHIPID2_REGFE, id2) &&
            codec_read(0xFF, id3);
  s_codecIdH = id1;
  s_codecIdL = id2;
  s_codecOk = ok && (id1 != 0x00 || id2 != 0x00);
  LOG_PRINTF("[AUD] ES8311 芯片 ID = %02X %02X (version %02X) %s\n",
             id1, id2, id3, s_codecOk ? "OK" : "未检测到");

  update_gain_q12(s_vol);   /* V1.0.48: 先算好数字增益系数 */
  /* V1.0.52: 把重试阶梯与建连超时打印出来, 便于实机确认参数生效 */
  LOG_PRINTF("[AUD] 重试间隔阶梯 %u/%u/%u ms (未播过 %u/%u ms), 建连超时 %d ms\n",
             (unsigned)RETRY_WAIT_1_MS, (unsigned)RETRY_WAIT_2_MS,
             (unsigned)RETRY_WAIT_3_MS, (unsigned)RETRY_WAIT_FAST_1_MS,
             (unsigned)RETRY_WAIT_FAST_2_MS, http::kConnectTimeoutMs);
  if (s_codecOk) {
    codec_open();
    codec_set_rate(44100);
    dac_volume(s_vol);
  }

  if (!i2s_setup(44100)) {
    LOG_PRINTLN("[AUD] I2S 初始化失败");
  }
  s_appliedRate = 44100;

  if (!s_buf) {
    s_buf = (uint8_t*)heap_caps_malloc(kBufCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) s_buf = (uint8_t*)malloc(kBufCap);
  }

  pa_enable(false);

#if CONFIG_RADIO_HLS
  if (!hls::begin()) LOG_PRINTLN("[HLS] 初始化失败, HLS 不可用");
#endif

  /*
   * 栈必须 >= 24KB:
   * mp3dec_decode_frame() 里有一个 mp3dec_scratch_t 局部变量, 它本身就有
   *   grbuf[2][576] + scf[40] + syn[33][64] = 13.2KB (float 部分)
   *   + maindata[2815] + gr_info[4] + ist_pos = 约 16.3KB
   * V1.0.4 用 12KB 栈 -> 一进解码就 "Stack canary watchpoint triggered
   * (radio_play)" (addr2line: mp3dec_decode_frame -> player_task)。
   * 给到 32KB, 留出解码器调用链与 String 局部变量的余量。
   */
  BaseType_t okTask = xTaskCreate(player_task, "radio_play", 32768, nullptr, 5, &s_playerTask);
  LOG_PRINTF("[AUD] 播放任务 %s\n", okTask == pdPASS ? "已启动" : "启动失败");

  /*
   * V1.0.33: PCM 环形缓冲 (PSRAM) + 唯一 I2S 输出任务
   *   两条解码路径 (HLS/AAC 与 MP3) 只往环形里塞 PCM, 输出由 radio_i2s 任务统一写 I2S;
   *   网络抖动与 M3U8 刷新空窗由环形里的数据顶着, 不再出现规律性静音。
   */
  /*
   * V1.0.34: 环形缓冲或输出任务起不来 -> 明确标记"音频不可用",
   * 播放侧会直接报错停下, 不会假装在播 (界面上显示播放中却没声音)。
   */
  /* V1.0.35: 物理分配按"最高采样率 x 容量秒数"算, 逻辑容量随实际采样率走 */
  s_audioOutOk = pcmring::begin(PCM_RING_MAX_RATE * PCM_RING_PHYS_SECONDS);
  if (!s_audioOutOk) {
    LOG_PRINTLN("[PCM] 环形缓冲初始化失败 -> 音频输出不可用, 不启动 I2S 输出任务");
  } else {
    BaseType_t okOut = xTaskCreate(i2s_out_task, "radio_i2s", 4096, nullptr, 6, &s_i2sTask);
    /*
     * V1.0.52r3: 诊断任务栈改放 PSRAM —— 恢复 V1.0.47r2 的修复 (这条线上丢了)。
     *   板测 V1.0.51 实测: 历史最低堆 = 22,332 B, 低于冻结 5.8 的 24,576 B 门槛;
     *   V1.0.47r5 同场景是 45,616 B。
     *   原因: 这两个诊断任务各占 4 KB 内部堆 (xTaskCreate 从内部堆分配栈),
     *   开机与 HLS 解码器初始化阶段本来就紧, 再被抽走 8 KB 就跌破门槛。
     *   改法: heap_caps_malloc(..., MALLOC_CAP_SPIRAM) 在 PSRAM 上开栈,
     *   再用 xTaskCreateStatic 建任务 -> 内部堆一字节不动。
     *   PSRAM 分配失败时退回内部堆 (2048/1536 字节小栈), 诊断功能不丢。
     */
    {
      const size_t kDiagStack = 4096;
      StackType_t* ftsStack = (StackType_t*)heap_caps_malloc(kDiagStack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      StackType_t* hbStack  = (StackType_t*)heap_caps_malloc(kDiagStack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      bool ok = false;
      if (ftsStack && hbStack) {
        /* IDF 5.x: xTaskCreateStatic(func, name, stackDepth, arg, prio, stack, tcb)
           返回 TaskHandle_t (指针), 非空即成功。 */
        TaskHandle_t hFts = xTaskCreateStatic(fts_task, "radio_fts", kDiagStack, nullptr, 4, ftsStack, &s_ftsTcb);
        ok = (hFts != nullptr);
        if (ok) {
          s_ftsTask = hFts;
          TaskHandle_t hHb = xTaskCreateStatic(hb_task, "radio_hb", kDiagStack, nullptr, 4, hbStack, &s_hbTcb);
          ok = (hHb != nullptr);
          s_hbTaskOk = ok;
        }
      }
      if (!ok) {
        /* 退回内部堆: 用小栈, 宁可少拿一点现场, 也不能把内部堆压到门槛以下 */
        if (ftsStack) { heap_caps_free(ftsStack); ftsStack = nullptr; }
        if (hbStack)  { heap_caps_free(hbStack);  hbStack  = nullptr; }
        s_ftsTask = nullptr;
        s_hbTaskOk = false;
        if (xTaskCreate(fts_task, "radio_fts", 2048, nullptr, 4, &s_ftsTask) != pdPASS) {
          s_ftsTask = nullptr;
          LOG_PRINTLN("[STALL] 取证任务启动失败 (停顿现场将不打印)");
        }
        if (xTaskCreate(hb_task, "radio_hb", 1536, nullptr, 4, nullptr) != pdPASS) {
          s_hbTaskOk = false;
          LOG_PRINTLN("[MP3] 断流补行任务启动失败 (断流秒不会计入统计分母)");
        }
      }
    }
    /*
     * V1.0.44: 打印音频任务优先级。
     *   IDF 的 WiFi 任务 (CONFIG_ESP_WIFI_TASK_PRIORITY) 与 lwIP TCP/IP 任务的优先级远高于我们 (5/6),
     *   网络栈一忙就会抢占解码与 I2S 输出 —— 这是 60 ms 级停顿的最可能来源,
     *   待 V1.0.44 实测确认后再决定是否调高音频任务优先级。
     */
    {
      /*
       * V1.0.45: 原来这里读 CONFIG_ESP_WIFI_TASK_PRIORITY, 但 Arduino 的 sdkconfig.h 里
       *   **根本没有这个宏** (只有 CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0 和
       *   CONFIG_LWIP_TCPIP_TASK_PRIO=18), 所以 #ifdef 走空 -> 一直打印 "WiFi 任务=0"。
       * 现在改成按任务名运行时取真实优先级, 取不到才记 0。
       */
      unsigned wifiPrio = 0, tcpipPrio = 0;
#if defined(INCLUDE_xTaskGetHandle) && INCLUDE_xTaskGetHandle
      TaskHandle_t wt = xTaskGetHandle("wifi_task");
      if (!wt) wt = xTaskGetHandle("wifiTsk");
      if (wt) wifiPrio = (unsigned)uxTaskPriorityGet(wt);
      TaskHandle_t tt = xTaskGetHandle("tcpip_thread");
      if (tt) tcpipPrio = (unsigned)uxTaskPriorityGet(tt);
#endif
      LOG_PRINTF("[PCM] 任务优先级 播放=%u 输出=%u | 网络栈 wifi=%u tcpip=%u (取不到记 0, 越高的越会抢占音频) | 输出任务调度间隙 max=%u ms\n",
                 s_playerTask ? (unsigned)uxTaskPriorityGet(s_playerTask) : 0u,
                 s_i2sTask ? (unsigned)uxTaskPriorityGet(s_i2sTask) : 0u,
                 wifiPrio, tcpipPrio, (unsigned)s_outGapMax);
    }
    if (okOut != pdPASS) {
      s_audioOutOk = false;
      LOG_PRINTLN("[AOUT] I2S 输出任务启动失败 -> 音频输出不可用");
    } else {
      LOG_PRINTLN("[AOUT] I2S 输出任务已启动 (栈=4096 优先级=6)");
    }
  }
  return s_codecOk;
}

uint32_t prev_stage() { return g_stage; }

Stats stats() {
  Stats s;
  s.bytes = s_bytes;
  s.frames = s_frames;
  s.buffered = s_len;
  s.resync = s_resync;
  s.op = s_stream.last_op();
  s.chunk = s_stream.chunk_remain();
  s.eof = s_stream.eof();
  return s;
}

void service() {
  /*
   * 阶段面包屑落盘: NVS 写入比较慢, 放主线程做, 播放任务只改标志位。
   * (RTC_NOINIT 在看门狗复位后不一定保留, 所以以 NVS 为准)
   */
  if (s_stagePending != s_stageSaved) {
    s_stageSaved = s_stagePending;
    store::set_stage(s_stageSaved);
  }

  /* V1.0.15: 每 30 秒打一行内存/栈余量 (HLS 稳定性观测) */
  {
    static unsigned long s_memLastMs = 0;
    unsigned long nowMs = millis();
    if (s_memLastMs == 0) s_memLastMs = nowMs;
    if (nowMs - s_memLastMs >= 30000UL) {
      s_memLastMs = nowMs;
      multi_heap_info_t info;
      heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      unsigned frag = 0;
      if (info.total_free_bytes > 0) {
        frag = 100u - (unsigned)(((uint64_t)info.largest_free_block * 100ULL) / info.total_free_bytes);
      }
      LOG_PRINTF("[MEM] 当前堆=%u 最低堆=%u 内部碎片=%u\n",
                 (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), frag);
      unsigned hlsStack = 0, playStack = 0, outStack = 0;
#if CONFIG_RADIO_HLS
      if (hls::task_handle()) hlsStack = (unsigned)uxTaskGetStackHighWaterMark(hls::task_handle());
#endif
      if (s_playerTask) playStack = (unsigned)uxTaskGetStackHighWaterMark(s_playerTask);
      if (s_i2sTask) outStack = (unsigned)uxTaskGetStackHighWaterMark(s_i2sTask);
      uint32_t rr = pcmring::rate();
      LOG_PRINTF("[MEM] HLS任务栈剩余=%u 播放任务栈剩余=%u 输出任务栈剩余=%u PCM环=%u 帧(%.2f秒)\n",
                 hlsStack, playStack, outStack, (unsigned)pcmring::bufferedFrames(),
                 (double)pcmring::bufferedFrames() / (rr ? (double)rr : 1.0));
    }
  }

  /*
   * 卡死检测 (V1.0.4):
   * 播放任务卡在 socket 读里时, 它自己醒不过来 (读是阻塞的)。
   * 这里由主线程把 socket 打断 (只 shutdown, 不释放对象, 不会野指针),
   * 让它自己返回错误并重连。
   * 比让任务看门狗把整机打死要好得多: 设备活着, 还能自动换台。
   */
  {
    unsigned long now = millis();
    unsigned long last = s_stream.lastActivity();
    /* V1.0.33: 环形已满说明是输出端在限速(缓冲充足), 这时网络没动静是正常的, 不打断 */
    if (s_mode == 1 && last != 0 && (now - last) > 15000 &&
        (s_state == audio::PlayerState::Playing ||
         s_state == audio::PlayerState::Connecting) &&
        pcmring::freeFrames() > 0) {
      LOG_PRINTF("[AUD] 网络 %lu 秒没动静, 打断连接\n", (unsigned long)((now - last) / 1000));
      diag::set_note("网络卡住, 打断");
      s_stream.abort();
    }
  }

  /*
   * DAC 与功放的开关也放在主线程: ES8311 的 I2C 与触摸共用 I2C0,
   * 播放任务碰 I2C 会和触摸抢总线。
   */
  PlayerState st = s_state;
  if (!s_dacOn && (st == PlayerState::Connecting || st == PlayerState::Playing)) {
    if (s_codecOk) {
      dac_start();
      dac_volume(s_vol);
      dac_mute(false);
    }
    pa_enable(true);
    s_dacOn = true;
  } else if (s_dacOn && (st == PlayerState::Idle || st == PlayerState::Error)) {
    if (s_codecOk) {
      dac_mute(true);
      dac_stop();
    }
    pa_enable(false);
    s_dacOn = false;
  }

  uint32_t want = s_pendingRate;
  if (want == 0) return;
  if (want == s_appliedRate) {
    s_pendingRate = 0;
    return;
  }
  if (!s_codecOk) {
    s_appliedRate = want;
    s_pendingRate = 0;
    return;
  }

  set_stage(9);
  LOG_PRINTF("[AUD] 切换采样率 -> %lu Hz\n", (unsigned long)want);
  /*
   * 先切 I2S 时钟, 成功后再改 codec 系数 (V1.0.6):
   * 原来先改 codec 再切 I2S, 一旦 I2S 切换失败, codec 系数就和新/旧采样率
   * 都不匹配; 现在失败时把 codec 恢复成原采样率, 旧通道继续播。
   */
  /*
   * V1.0.34: 可靠的输出暂停/恢复握手 (采样率切换期间绝不放旧 PCM)。
   *   1) 置 s_rateSwitching: 输出任务看到就停止取新 PCM, 并回一个 ack;
   *   2) 等输出任务确认暂停 (最多 200ms);
   *   3) 拿 s_i2sLock: 输出任务正持有它说明正在写最后一块, 等它写完;
   *   4) 清空环形 (旧采样率数据作废) + 改 I2S/codec;
   *   5) 清 s_rateSwitching: 输出任务恢复取数。
   * 加锁顺序固定为 i2sLock -> ringLock (消费侧不持 ringLock 去拿 i2sLock, 无死锁环)。
   */
  s_rateSwitching = true;
  uint32_t ack0 = s_outPauseAck;
  unsigned long tPause = millis();
  while (s_outPauseAck == ack0 && millis() - tPause < 200) delay(2);
  bool ok = false;
  if (s_i2sLock) {
    if (xSemaphoreTake(s_i2sLock, pdMS_TO_TICKS(1000)) == pdTRUE) {
      pcmring::flush();
      pcmring::setRate(want);
      ok = i2s_setup(want);
      xSemaphoreGive(s_i2sLock);
    }
  } else {
    pcmring::flush();
    pcmring::setRate(want);
    ok = i2s_setup(want);
  }
  s_rateSwitching = false;
  if (ok) {
    codec_set_rate(want);
    s_appliedRate = want;
  } else {
    codec_set_rate((uint32_t)s_appliedRate);
    LOG_PRINTF("[AUD] 采样率切换失败, 保持 %lu Hz\n", (unsigned long)s_appliedRate);
  }
  /* 最后清标志: 播放任务看到 0 才认为切换完成 */
  s_pendingRate = 0;
}

bool codec_present() { return s_codecOk; }
bool output_ready() { return s_audioOutOk; }
uint8_t codec_id_h()  { return s_codecIdH; }
uint8_t codec_id_l()  { return s_codecIdL; }

void set_volume(int percent) {
  if (percent < AUDIO_VOL_MIN) percent = AUDIO_VOL_MIN;
  if (percent > AUDIO_VOL_MAX) percent = AUDIO_VOL_MAX;
  s_vol = percent;
  update_gain_q12(percent);              /* V1.0.48: 数字曲线跟着音量走 */
  if (s_codecOk) dac_volume(percent);
}

int volume() { return s_vol; }

uint32_t sample_rate() { return (uint32_t)s_appliedRate; }


/*
 * V1.0.15: PCM 统一输出入口 (MP3 与 HLS 共用)
 *   - 采样率热切换 (主线程 service() 执行, 超时保持原采样率)
 *   - RMS 电平 / 单声道复制立体声 / 软件增益 / I2S 写入
 * pcm: frames 帧 x channels 声道 (channels=2 时交错 LRLR...)
 */
void feed_pcm(const int16_t* pcm, int frames, int channels, uint32_t rate) {
  if (!pcm || frames <= 0) return;
  /* V1.0.21: 频谱采集 (只拷贝 PCM 给 UI 做 FFT, 不改解码/混音/增益/输出逻辑) */
  scope::feed(pcm, frames, channels);
  if (frames > MINIMP3_MAX_SAMPLES_PER_FRAME) frames = MINIMP3_MAX_SAMPLES_PER_FRAME;
  if (channels < 1) channels = 1;
  if (channels > 2) channels = 2;

  /* V1.0.33: 采样率切换改成握手 (等主线程切完), 期间输出任务照常播环形里的旧数据 */
  if (rate >= 8000 && rate != s_appliedRate && rate != s_feedFailedRate) {
    set_stage(9);
    if (!request_rate(rate)) {
      s_feedFailedRate = rate;
      LOG_PRINTF("[AUD] 切换采样率 %lu Hz 失败, 保持 %lu Hz\n",
                 (unsigned long)rate, (unsigned long)s_appliedRate);
    } else {
      s_feedFailedRate = 0;
    }
  }
  if (rate >= 8000) pcmring::setRate(rate);

  /* V1.0.34: 音频输出不可用时明确不播 —— 不假装在放音 (界面在播却没声音) */
  if (!pcmring::ready()) {
    return;
  }
  /* V1.0.33: 只入队, 不直接写 I2S —— 输出统一交给唯一的 I2S 输出任务 */
  uint32_t dropBefore = pcmring::droppedFrames();
  if (!pcmring::write(pcm, frames, channels, PCM_RING_WRITE_WAIT_MS)) {
    /* 丢弃现场 (水位/采样率/等待耗时/累计丢帧) 由 pcm_ring 打日志, 这里补一条来源 */
    uint32_t dropNow = pcmring::droppedFrames();
    if (dropNow > dropBefore) {
      LOG_PRINTF("[AUD] PCM 环形写满, 本次丢弃 %d 帧 (累计丢弃 %u 帧)\n",
                 frames, (unsigned)dropNow);
    } else {
      /* 不是丢弃: 生产者冲突或环形未就绪, 帧没入队 (不计入丢弃统计) */
      LOG_PRINTF("[AUD] PCM 环形写入被拒, 本次 %d 帧未入队 (生产者冲突累计 %u 次)\n",
                 frames, (unsigned)pcmring::producerConflicts());
    }
  }

  /* 电平 (RMS -> 0..100), 用解码原始值 (与 V1.0.32 行为一致) */
  double sum = 0;
  for (int i = 0; i < frames; ++i) {
    double v = pcm[i] / 32768.0;
    sum += v * v;
  }
  double rms = sqrt(sum / (frames ? frames : 1));
  int lvl = (int)(rms * 400.0);
  if (lvl > 100) lvl = 100;
  s_level = (uint8_t)lvl;

  s_playing = true;
  s_progressMs = millis();
}

void play(const String& url, const String& name) {
  play(url, name, String());
}

void play(const String& url, const String& name, const String& hlsUrl) {
  s_url = url;
  s_name = name;
  s_outStarted = false;   /* V1.0.48: 切台 -> 起播前不计欠载 */
  s_hlsUrl = hlsUrl;
  s_stopReq = false;
  s_newReq = true;        /* V1.0.12: 清零同台重试计数 */
  s_failNotice = false;
  s_playReq = true;
}

void stop() {
  s_stopReq = true;
  s_playReq = false;
  s_newReq = false;
  /* V1.0.33: 停播立刻清空环形, 否则上一台的尾巴会串到下一台 */
  pcmring::flush();
  pcmring::setStarted(false);
  pcmring::setPrimeSeconds(0);
  /* V1.0.36: 延迟统计按"一次播放会话"算, 切台时清零 */
  pcmring::resetLevelStats();
#if CONFIG_RADIO_HLS
  hls::abort();
#endif
}

bool take_notice(String& msg) {
  if (!s_noticePending) return false;
  s_noticePending = false;
  msg = s_noticeText;
  return true;
}

PlayerState state() { return s_state; }

const char* state_text() {
  switch (s_state) {
    case PlayerState::Idle:        return "待播放";
    case PlayerState::Connecting:  return "正在连接";
    case PlayerState::Playing:     return "播放中";
    case PlayerState::Reconnecting:return "信号中断, 重连中";
    case PlayerState::Error:       return "无法播放";
  }
  return "";
}

uint8_t level() { return s_level; }

bool take_next_request() {
  /* V1.0.12: 不再自动换台, 恒返回 false */
  s_nextReq = false;
  return false;
}

bool take_fail_notice() {
  if (!s_failNotice) return false;
  s_failNotice = false;
  return true;
}

} // namespace audio
