#include "aac_dec.h"

#include "log.h"

extern "C" {
#include "helix/aaccommon.h"
#include "helix/coder.h"
}

namespace {

/*
 * 静态解码器状态池:
 * AllocateBuffersPre() 依次放入 AACDecInfo 与 PSInfoBase (均 8 字节对齐),
 * 不在堆上分配任何字节, 也不会被 FreeBuffers() 释放。
 */
constexpr size_t kHelixNeed =
    ((sizeof(AACDecInfo) + 7) & ~(size_t)7) +
    ((sizeof(PSInfoBase) + 7) & ~(size_t)7);

uint8_t      s_pool[kHelixNeed] __attribute__((aligned(8)));
HAACDecoder  s_dec = nullptr;

} // namespace

namespace aacdec {

uint32_t state_bytes() { return (uint32_t)kHelixNeed; }

bool begin() {
  if (s_dec) return true;
  memset(s_pool, 0, sizeof(s_pool));
  void* ptr = s_pool;
  int   sz  = (int)sizeof(s_pool);
  s_dec = AACInitDecoderPre(ptr, sz);
  if (!s_dec) {
    LOG_PRINTF("[HLS] AAC 解码器初始化失败 (静态缓冲 %u B)\n", (unsigned)kHelixNeed);
    return false;
  }
  AACSetFormat(s_dec, AAC_FF_ADTS);
  LOG_PRINTF("[HLS] AAC 解码器就绪: Helix AAC-LC 定点 (SBR 关闭), 静态状态 %u B, ADTS/int16, 24k/44.1k/48k\n",
             (unsigned)kHelixNeed);
  return true;
}

void reset() {
  if (!s_dec) {
    begin();
    return;
  }
  /* 完整复位: 清空状态池并重新放入解码器结构, 避免上一条流残留 overlap/header 状态 */
  memset(s_pool, 0, sizeof(s_pool));
  void* ptr = s_pool;
  int   sz  = (int)sizeof(s_pool);
  HAACDecoder d = AACInitDecoderPre(ptr, sz);
  if (!d) {
    s_dec = nullptr;
    return;
  }
  s_dec = d;
  AACSetFormat(s_dec, AAC_FF_ADTS);
}

int decode_frame(const uint8_t* frame, int len, int16_t* pcm, int pcmCapSamples,
                 int& outChannels, int& outSampleRate) {
  if (!s_dec) return ERR_AAC_NULL_POINTER;
  if (!frame || len <= 0 || !pcm) return ERR_AAC_NULL_POINTER;

  unsigned char* in = (unsigned char*)frame;
  int left = len;
  int err = AACDecode(s_dec, &in, &left, (short*)pcm);
  if (err != ERR_AAC_NONE) return err;

  AACFrameInfo fi;
  AACGetLastFrameInfo(s_dec, &fi);
  int ch = fi.nChans > 0 ? fi.nChans : 1;
  int perCh = fi.outputSamps / ch;
  if (perCh <= 0) return ERR_AAC_INVALID_FRAME;
  if (perCh * ch > pcmCapSamples) return ERR_AAC_INVALID_FRAME;

  outChannels = ch;
  outSampleRate = fi.sampRateOut > 0 ? fi.sampRateOut : fi.sampRateCore;
  return perCh;
}

} // namespace aacdec
