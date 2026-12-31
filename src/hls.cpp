#include "hls.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aac_dec.h"
#include "audio.h"
#include "http_stream.h"
#include "log.h"
#include "pcm_ring.h"
#include "radio_config.h"

namespace {

/* ---------------- 常量 ---------------- */
const int    kMaxSegs           = 32;
const int    kSegUrlLen         = 320;
const size_t kPlaylistCap       = 65536;   /* playlist 文本上限 64KB */
const size_t kSegCap            = 262144;  /* V1.0.16: 单个分段上限 256KB (TS 分段实测 77~85KB) */
const int    kAdtsCap           = 16384;   /* ADTS 帧汇编缓冲 */
const int    kKeyUrlLen         = 256;
const int    kKeyCap            = 1024;
const unsigned long kPlaylistTimeoutMs = 8000;
const unsigned long kSegmentTimeoutMs  = 9000;
const unsigned long kPlaylistPollMs     = 300;   /* V1.0.33: 窗口播完后轮询刷新 M3U8 的间隔 */
const int    kPcmCap            = 2048;    /* 1024 帧 x 2 声道 */

/* ---------------- 播放列表 ---------------- */
struct Seg {
  char url[kSegUrlLen];
  int  seq;
};

struct Playlist {
  bool    master;
  bool    endList;
  int     targetDuration;
  int     mediaSequence;
  bool    hasKey;
  bool    keyHasIv;
  uint8_t keyIv[16];
  char    keyUri[kKeyUrlLen];
  int     count;
  Seg     segs[kMaxSegs];
};

struct DemuxState {
  int     pmtPid;
  bool    hasPmt;
  int     audioPid;
  bool    hasAudio;
  uint8_t streamType;
  int     pesSkip;
};

/* ---------------- 静态状态 ---------------- */
http::Stream      s_net;
TaskHandle_t      s_task = nullptr;
SemaphoreHandle_t s_sem = nullptr;
volatile int      s_state = 0;          /* 0=空闲 1=运行中 2=已结束 */
volatile bool     s_abort = false;
volatile bool     s_ok = false;
String            s_reqUrl;
char              s_error[96] = "";

char*    s_playlistBuf = nullptr;
uint8_t* s_segBuf = nullptr;
uint8_t* s_segPlain = nullptr;
uint8_t* s_adts = nullptr;
char     s_keyBuf[kKeyCap];
int16_t  s_pcm[kPcmCap];

Playlist s_pl;
Playlist s_plTmp;
DemuxState s_demux;

int      s_adtsLen = 0;
int      s_adtsRate = 0;
int      s_adtsCh = 0;
bool     s_played = false;
int      s_frames = 0;
int      s_decFail = 0;
bool     s_loggedPlaylist = false;
int      s_mediaSegCount = 0;
uint32_t s_playlistFetches = 0;   /* V1.0.34: playlist 刷新次数 (统计 HTTP 请求量) */
char     s_cachedKeyUri[kKeyUrlLen] = "";
uint8_t  s_cachedKey[16];

/* ---------------- 工具 ---------------- */
void set_fail(const char* why) {
  if (!s_error[0]) {
    strncpy(s_error, why, sizeof(s_error) - 1);
    s_error[sizeof(s_error) - 1] = 0;
  }
  LOG_PRINTF("[HLS] 失败原因=%s\n", why);
}

bool ends_with_ci(const String& s, const char* suffix) {
  size_t sl = s.length();
  size_t fl = strlen(suffix);
  if (sl < fl) return false;
  for (size_t i = 0; i < fl; ++i) {
    char a = (char)tolower((unsigned char)s[sl - fl + i]);
    char b = (char)tolower((unsigned char)suffix[i]);
    if (a != b) return false;
  }
  return true;
}

/* 相对/协议相对 URL 解析 */
String resolve_url(const String& base, const String& refIn) {
  String ref = refIn;
  ref.trim();
  if (!ref.length()) return String();
  if (ref.startsWith("http://") || ref.startsWith("https://")) return ref;
  if (ref.startsWith("//")) {
    bool https = base.startsWith("https://");
    return String(https ? "https:" : "http:") + ref;
  }
  int p = base.indexOf("://");
  if (p < 0) return ref;
  int slash = base.indexOf('/', p + 3);
  String origin = (slash < 0) ? base : base.substring(0, slash);
  String path = (slash < 0) ? String("/") : base.substring(slash);
  int q = path.indexOf('?');
  String pathOnly = (q >= 0) ? path.substring(0, q) : path;
  if (ref.startsWith("?")) return origin + pathOnly + ref;
  if (ref.startsWith("/")) return origin + ref;
  int last = pathOnly.lastIndexOf('/');
  String dir = (last >= 0) ? pathOnly.substring(0, last + 1) : String("/");
  return origin + dir + ref;
}

/* ---------------- HTTP 抓取 (有界) ---------------- */
enum FetchRes { kFetchOk, kFetchTimeout, kFetchTooLarge, kFetchError, kFetchAborted };

FetchRes fetch_url(const String& url, char* buf, size_t limit, size_t& outLen, unsigned long timeoutMs) {
  outLen = 0;
  if (s_abort) return kFetchAborted;
  if (!url.length()) return kFetchError;
  unsigned long t0 = millis();
  int openTimeout = (int)(timeoutMs > 8000 ? 8000 : timeoutMs);
  if (!s_net.open(url, openTimeout)) {
    if (s_abort) return kFetchAborted;
    if (millis() - t0 >= timeoutMs) return kFetchTimeout;
    return kFetchError;
  }
  bool tooLarge = false;
  for (;;) {
    if (s_abort) { s_net.close(); return kFetchAborted; }
    if (millis() - t0 >= timeoutMs) { s_net.close(); return kFetchTimeout; }
    size_t room = limit - outLen;
    if (room == 0) {
      /* V1.0.16: 先确认还有第 limit+1 字节才算超长; 超长后继续读到结束并累计实际字节数 (只计数不保存) */
      uint8_t b = 0;
      int n = s_net.read(&b, 1);
      if (n > 0) {
        tooLarge = true;
        outLen += 1;
        uint8_t dump[256];
        for (;;) {
          if (s_abort) { s_net.close(); return kFetchAborted; }
          if (millis() - t0 >= timeoutMs) break;
          int k = s_net.read(dump, sizeof(dump));
          if (k > 0) { outLen += (size_t)k; continue; }
          if (k < 0 || s_net.eof()) break;
          vTaskDelay(1);
        }
        break;
      }
      if (n < 0 || s_net.eof()) break;
      vTaskDelay(1);
      continue;
    }
    int n = s_net.read((uint8_t*)buf + outLen, room);
    if (n > 0) { outLen += (size_t)n; continue; }
    if (n < 0 || s_net.eof()) break;
    vTaskDelay(1);
  }
  s_net.close();
  if (tooLarge) return kFetchTooLarge;
  if (outLen == 0) return kFetchError;
  return kFetchOk;
}

/* ---------------- M3U8 解析 ---------------- */
bool attr_string(const String& line, const char* key, String& out) {
  String up = line;
  up.toUpperCase();
  String k = String(key);
  k.toUpperCase();
  int pos = up.indexOf(k + "=\"");
  if (pos < 0) return false;
  int start = pos + k.length() + 2;
  int end = line.indexOf('"', start);
  if (end < 0) return false;
  out = line.substring(start, end);
  return true;
}

bool parse_key(const String& attrs, Playlist& pl, String& err) {
  String method;
  if (!attr_string(attrs, "METHOD", method)) { err = "EXT-X-KEY 无 METHOD"; return false; }
  method.toUpperCase();
  if (method == "NONE") { pl.hasKey = false; pl.keyUri[0] = 0; pl.keyHasIv = false; return true; }
  if (method != "AES-128") { err = "不支持的加密方式 " + method; return false; }
  String uri;
  if (!attr_string(attrs, "URI", uri) || !uri.length()) { err = "EXT-X-KEY 无 URI"; return false; }
  if (uri.length() >= kKeyUrlLen) { err = "密钥 URI 过长"; return false; }
  strlcpy(pl.keyUri, uri.c_str(), kKeyUrlLen);
  pl.hasKey = true;
  pl.keyHasIv = false;
  String up = attrs;
  up.toUpperCase();
  int ivp = up.indexOf("IV=0X");
  if (ivp >= 0) {
    int start = ivp + 5;
    int end = start;
    while (end < attrs.length() && end - start < 32) {
      char c = attrs[end];
      if (!isxdigit((unsigned char)c)) break;
      ++end;
    }
    if (end - start >= 2) {
      memset(pl.keyIv, 0, 16);
      int nib = end - start;
      int byteIdx = 16 - (nib + 1) / 2;
      int i = start;
      if ((nib & 1) && byteIdx >= 0) {
        int v = 0;
        sscanf(attrs.c_str() + i, "%1x", &v);
        pl.keyIv[byteIdx++] = (uint8_t)v;
        ++i;
      }
      for (; i + 1 < end && byteIdx < 16; i += 2) {
        int v = 0;
        sscanf(attrs.c_str() + i, "%2x", &v);
        pl.keyIv[byteIdx++] = (uint8_t)v;
      }
      pl.keyHasIv = true;
    }
  }
  return true;
}

/* 返回 false 时 s_error 已写入原因 */
bool parse_playlist(char* text, Playlist& pl, const String& baseUrl) {
  pl.master = false;
  pl.endList = false;
  pl.targetDuration = 10;
  pl.mediaSequence = 0;
  pl.hasKey = false;
  pl.keyHasIv = false;
  pl.keyUri[0] = 0;
  pl.count = 0;
  String variant;
  bool wantVariant = false;
  bool sawHeader = false;
  int mediaIndex = 0;

  char* p = text;
  while (*p) {
    char* lineStart = p;
    char* nl = strchr(p, '\n');
    if (nl) { *nl = 0; p = nl + 1; } else { p += strlen(p); }
    size_t ll = strlen(lineStart);
    while (ll > 0 && (lineStart[ll - 1] == '\r' || lineStart[ll - 1] == ' ' || lineStart[ll - 1] == '\t')) lineStart[--ll] = 0;
    while (*lineStart == ' ' || *lineStart == '\t') ++lineStart;
    if (!*lineStart) continue;

    if (strncmp(lineStart, "#EXTM3U", 7) == 0) { sawHeader = true; continue; }
    if (strncmp(lineStart, "#", 1) == 0) {
      String line(lineStart);
      if (line.startsWith("#EXT-X-STREAM-INF")) {
        pl.master = true;
        wantVariant = true;
        LOG_PRINTF("[HLS] playlist 模式=master 段数=0 采样率=0 声道=0\n");
      } else if (line.startsWith("#EXT-X-TARGETDURATION:")) {
        pl.targetDuration = line.substring(22).toInt();
        if (pl.targetDuration <= 0) pl.targetDuration = 10;
      } else if (line.startsWith("#EXT-X-MEDIA-SEQUENCE:")) {
        pl.mediaSequence = line.substring(22).toInt();
      } else if (line.startsWith("#EXT-X-KEY:")) {
        String attrs = line.substring(11);
        String err;
        if (!parse_key(attrs, pl, err)) { set_fail(err.c_str()); return false; }
      } else if (line.startsWith("#EXT-X-MAP:")) {
        set_fail("EXT-X-MAP 不支持");
        return false;
      } else if (line.startsWith("#EXT-X-BYTERANGE:")) {
        set_fail("EXT-X-BYTERANGE 不支持");
        return false;
      } else if (line.startsWith("#EXT-X-ENDLIST")) {
        pl.endList = true;
      }
      continue;
    }

    /* 非注释行 = URI */
    if (pl.master) {
      if (wantVariant && !variant.length()) {
        variant = resolve_url(baseUrl, String(lineStart));
        wantVariant = false;
      }
      continue;
    }
    int seq = pl.mediaSequence + mediaIndex;
    ++mediaIndex;
    if (pl.count >= kMaxSegs) {
      memmove(&pl.segs[0], &pl.segs[1], sizeof(Seg) * (kMaxSegs - 1));
      pl.count = kMaxSegs - 1;
    }
    String full = resolve_url(baseUrl, String(lineStart));
    if ((int)full.length() >= kSegUrlLen) {
      set_fail("分段 URL 过长");
      return false;
    }
    Seg& sg = pl.segs[pl.count++];
    strlcpy(sg.url, full.c_str(), kSegUrlLen);
    sg.seq = seq;
  }

  if (!sawHeader) { set_fail("不是 M3U8 播放列表"); return false; }
  if (pl.master) {
    if (!variant.length()) { set_fail("master 播放列表无变体"); return false; }
    /* 把变体地址暂存在 segs[0] 里带给调用方? 用 s_plTmp 的 variant 单独处理更清晰,
     * 这里放到 keyUri 字段会混淆; 改为通过 mediaSequence 特殊约定不优雅。
     * 由调用方先取 s_plTmp 再用 resolve 前先读 variant: 见 session(). */
    pl.mediaSequence = 0;
    if ((int)variant.length() >= kSegUrlLen) { set_fail("变体 URL 过长"); return false; }
    pl.count = 1;
    strlcpy(pl.segs[0].url, variant.c_str(), kSegUrlLen);
    pl.segs[0].seq = -1;
    return true;
  }
  if (pl.count <= 0) { set_fail("播放列表无分段"); return false; }
  return true;
}

/*
 * V1.0.15: 内置 AES-128-CBC 解密 (FIPS-197, 纯静态小表, 不依赖 mbedtls 头文件/堆分配)
 * 工程使用的新版 Arduino 核心没有暴露 mbedtls/aes.h, 这里自带一份, 只用于 HLS 分段解密。
 */
uint8_t s_sbox[256];
uint8_t s_invsbox[256];
bool     s_aesReady = false;

uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1) p ^= a;
    bool hi = (a & 0x80) != 0;
    a = (uint8_t)(a << 1);
    if (hi) a ^= 0x1b;
    b >>= 1;
  }
  return p;
}

uint8_t gf_inv(uint8_t a) {
  if (a == 0) return 0;
  uint8_t r = 1, base = a;
  int e = 254;
  while (e) {
    if (e & 1) r = gf_mul(r, base);
    base = gf_mul(base, base);
    e >>= 1;
  }
  return r;
}

inline uint8_t rotl8(uint8_t x, int n) { return (uint8_t)((x << n) | (x >> (8 - n))); }

void aes_init_tables() {
  if (s_aesReady) return;
  for (int i = 0; i < 256; ++i) {
    uint8_t inv = gf_inv((uint8_t)i);
    uint8_t s = (uint8_t)(inv ^ rotl8(inv, 1) ^ rotl8(inv, 2) ^ rotl8(inv, 3) ^ rotl8(inv, 4) ^ 0x63);
    s_sbox[i] = s;
    s_invsbox[s] = (uint8_t)i;
  }
  s_aesReady = true;
}

void aes128_expand(const uint8_t key[16], uint8_t rk[176]) {
  memcpy(rk, key, 16);
  uint8_t rcon = 1;
  for (int i = 4; i < 44; ++i) {
    uint8_t t[4];
    memcpy(t, rk + (i - 1) * 4, 4);
    if ((i & 3) == 0) {
      uint8_t tmp = t[0]; t[0] = t[1]; t[1] = t[2]; t[2] = t[3]; t[3] = tmp;
      for (int k = 0; k < 4; ++k) t[k] = s_sbox[t[k]];
      t[0] ^= rcon;
      rcon = gf_mul(rcon, 2);
    }
    for (int k = 0; k < 4; ++k) rk[i * 4 + k] = (uint8_t)(rk[(i - 4) * 4 + k] ^ t[k]);
  }
}

void aes128_decrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16], t[16];
  memcpy(s, in, 16);
  for (int i = 0; i < 16; ++i) s[i] ^= rk[160 + i];
  for (int round = 9; round >= 0; --round) {
    /* InvShiftRows: 第 r 行右移 r */
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        t[r + 4 * ((c + r) & 3)] = s[r + 4 * c];
      }
    }
    for (int i = 0; i < 16; ++i) s[i] = s_invsbox[t[i]];
    for (int i = 0; i < 16; ++i) s[i] ^= rk[round * 16 + i];
    if (round > 0) {
      for (int c = 0; c < 4; ++c) {
        uint8_t a0 = s[4 * c], a1 = s[4 * c + 1], a2 = s[4 * c + 2], a3 = s[4 * c + 3];
        s[4 * c + 0] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
        s[4 * c + 1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
        s[4 * c + 2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
        s[4 * c + 3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14));
      }
    }
  }
  memcpy(out, s, 16);
}

bool aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in,
                        size_t len, uint8_t* out) {
  if (len == 0 || (len & 15) != 0) return false;
  aes_init_tables();
  uint8_t rk[176];
  aes128_expand(key, rk);
  uint8_t prev[16];
  memcpy(prev, iv, 16);
  for (size_t off = 0; off < len; off += 16) {
    uint8_t dec[16];
    aes128_decrypt_block(rk, in + off, dec);
    for (int i = 0; i < 16; ++i) out[off + i] = (uint8_t)(dec[i] ^ prev[i]);
    memcpy(prev, in + off, 16);
  }
  return true;
}

bool aes_decrypt(const uint8_t* in, size_t len, const uint8_t* key, const uint8_t* ivIn,
                 uint8_t* out, size_t& outLen) {
  if (!aes128_cbc_decrypt(key, ivIn, in, len, out)) return false;
  size_t n = len;
  if (n > 0) {
    uint8_t pad = out[n - 1];
    if (pad >= 1 && pad <= 16 && pad <= n) {
      bool ok = true;
      for (size_t i = 0; i < pad; ++i) {
        if (out[n - 1 - i] != pad) { ok = false; break; }
      }
      if (ok) n -= pad;
    }
  }
  outLen = n;
  return true;
}

bool ensure_key(const String& playlistUrl, const Playlist& pl, uint8_t keyOut[16]) {
  if (!pl.hasKey) return true;
  if (s_cachedKeyUri[0] && strcmp(s_cachedKeyUri, pl.keyUri) == 0) {
    memcpy(keyOut, s_cachedKey, 16);
    return true;
  }
  String ku = resolve_url(playlistUrl, String(pl.keyUri));
  size_t n = 0;
  FetchRes fr = fetch_url(ku, s_keyBuf, kKeyCap - 1, n, kPlaylistTimeoutMs);
  if (fr == kFetchAborted) { set_fail("用户中止"); return false; }
  if (fr != kFetchOk || n < 16) { set_fail("密钥获取失败"); return false; }
  memcpy(s_cachedKey, s_keyBuf, 16);
  strlcpy(s_cachedKeyUri, pl.keyUri, sizeof(s_cachedKeyUri));
  memcpy(keyOut, s_cachedKey, 16);
  return true;
}

/* ---------------- ADTS / AAC 解码 ---------------- */
int adts_rate_from_index(int idx) {
  static const int rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
  if (idx < 0 || idx >= 13) return 0;
  return rates[idx];
}

const char* aac_err_name(int rc) {
  switch (rc) {
    case 0:     return "NONE";
    case -1:    return "INDATA_UNDERFLOW";
    case -2:    return "INDATA_HEADER_UNDERFLOW";
    case -3:    return "NULL_POINTER";
    case -4:    return "INVALID_HEADER";
    case -5:    return "INVALID_FRAME";
    case -6:    return "MPEG4_UNSUPPORTED";
    case -7:    return "CHANNEL_MAP";
    case -8:    return "SYNTAX_ELEMENT";
    case -9:    return "DEQUANT";
    case -10:   return "STEREO_PROCESS";
    case -11:   return "PNS";
    case -12:   return "SHORT_BLOCK_DEINT";
    case -13:   return "TNS";
    case -14:   return "IMDCT";
    case -15:   return "NCHANS_TOO_HIGH";
    case -16:   return "SBR_INIT";
    case -17:   return "SBR_BITSTREAM";
    case -18:   return "SBR_DATA";
    case -19:   return "SBR_PCM_FORMAT";
    case -20:   return "SBR_NCHANS_TOO_HIGH";
    case -21:   return "SBR_SINGLERATE_UNSUPPORTED";
    case -22:   return "RAWBLOCK_PARAMS";
    case -23:   return "NO_SYNCWORD";
    case -9999: return "UNKNOWN";
    default:    return "?";
  }
}

void adts_process() {
  int off = 0;
  while (s_adtsLen - off >= 7) {
    if (s_abort) return;
    const uint8_t* p = s_adts + off;
    if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0 || (p[1] & 0x06) != 0) {
      int k = 1;
      while (off + k < s_adtsLen && s_adts[off + k] != 0xFF) ++k;
      off += k;
      continue;
    }
    int profile = (p[2] >> 6) & 0x03;
    int sri = (p[2] >> 2) & 0x0F;
    int chcfg = ((p[2] & 0x01) << 2) | ((p[3] >> 6) & 0x03);
    int flen = ((p[3] & 0x03) << 11) | (p[4] << 3) | ((p[5] >> 5) & 0x07);
    int hdr = (p[1] & 1) ? 7 : 9;
    int nrdb = p[6] & 0x03;
    if (profile != 1 || sri >= 13 || chcfg < 1 || chcfg > 2 || flen < hdr + 4 || flen > 2048) {
      ++off;
      continue;
    }
    if (s_adtsLen - off < flen) break;

    int rate = adts_rate_from_index(sri);
    if (!s_adtsRate) {
      s_adtsRate = rate;
      s_adtsCh = chcfg;
      if (!s_loggedPlaylist) {
        s_loggedPlaylist = true;
        LOG_PRINTF("[HLS] playlist 模式=media 段数=%d 采样率=%d 声道=%d\n",
                   s_mediaSegCount, s_adtsRate, s_adtsCh);
      }
    }

    int outCh = 1, outRate = 0;
    int samples = aacdec::decode_frame(p, flen, s_pcm, kPcmCap, outCh, outRate);
    if (samples > 0) {
      ++s_frames;
      if (s_frames == 1 || (s_frames % 100) == 0) {
        LOG_PRINTF("[HLS] AAC 帧 %d 字节 %d\n", s_frames, flen);
        LOG_PRINTF("[HLS] 解码 PCM 帧 %d\n", samples);
      }
      int ch = (outCh == 1) ? 1 : 2;
      uint32_t sr = (uint32_t)(outRate > 0 ? outRate : rate);
      audio::feed_pcm(s_pcm, samples, ch, sr);
      s_played = true;
    } else {
      if (s_decFail < 5) {
        int attempt = s_frames + 1 + s_decFail;
        int avail = s_adtsLen - off;
        LOG_PRINTF("[HLS] AAC 解码失败 rc=%d (%s) 帧 %d ADTS(profile=%d sri=%d chcfg=%d flen=%d hdr=%d nrdb=%d) 实际字节=%d 缓冲余量=%d\n",
                   samples, aac_err_name(samples), attempt, profile, sri, chcfg, flen, hdr, nrdb, flen, avail);
      }
      ++s_decFail;
    }
    off += flen;
  }
  if (off > 0) {
    if (off < s_adtsLen) memmove(s_adts, s_adts + off, (size_t)(s_adtsLen - off));
    s_adtsLen -= off;
  }
  if (s_adtsLen >= kAdtsCap - 16) {
    /* 缓冲被垃圾塞满: 丢掉前面, 保留末尾一点继续找同步 */
    memmove(s_adts, s_adts + s_adtsLen - 1024, 1024);
    s_adtsLen = 1024;
  }
}

void adts_append(const uint8_t* data, size_t n) {
  if (!n) return;
  /*
   * V1.0.16: 整段流式喂入, 不再在 kAdtsCap 处截断。
   * 旧实现单次最多收 kAdtsCap(16KB) 字节: 57KB 的 ADTS 分段每段只解码前约 45 帧,
   * 截断处拼出的半帧触发 rc=-9999/-5 (每约 45 帧丢一帧), 且丢掉后面约 70% 音频。
   */
  const uint8_t* p = data;
  size_t left = n;
  while (left > 0) {
    if (s_abort) return;
    if (s_adtsLen >= kAdtsCap - 8) {
      adts_process();
      if (s_adtsLen >= kAdtsCap - 8) {
        /* 缓冲里都是无法同步的垃圾: 丢前部, 保留末尾 1KB 继续找同步 */
        memmove(s_adts, s_adts + s_adtsLen - 1024, 1024);
        s_adtsLen = 1024;
      }
    }
    size_t room = (size_t)(kAdtsCap - s_adtsLen);
    size_t chunk = left < room ? left : room;
    memcpy(s_adts + s_adtsLen, p, chunk);
    s_adtsLen += (int)chunk;
    p += chunk;
    left -= chunk;
    adts_process();
  }
}

/* ---------------- MPEG-TS 解包 ---------------- */
void demux_reset() {
  memset(&s_demux, 0, sizeof(s_demux));
  s_demux.pmtPid = -1;
  s_demux.audioPid = -1;
  s_adtsLen = 0;
}

void parse_pat(const uint8_t* pay, int plen) {
  if (plen < 4) return;
  int ptr = pay[0];
  int avail = plen - 1 - ptr;
  if (avail < 12) return;
  const uint8_t* s = pay + 1 + ptr;
  if (s[0] != 0x00) return;
  int secLen = ((s[1] & 0x0F) << 8) | s[2];
  int total = 3 + secLen;
  if (total > avail || total < 12) return;
  int pos = 8;
  int end = total - 4;
  while (pos + 4 <= end) {
    int prog = (s[pos] << 8) | s[pos + 1];
    int pid = ((s[pos + 2] & 0x1F) << 8) | s[pos + 3];
    pos += 4;
    if (prog != 0) {
      s_demux.pmtPid = pid;
      s_demux.hasPmt = true;
      return;
    }
  }
}

void parse_pmt(const uint8_t* pay, int plen) {
  if (plen < 4) return;
  int ptr = pay[0];
  int avail = plen - 1 - ptr;
  if (avail < 16) return;
  const uint8_t* s = pay + 1 + ptr;
  if (s[0] != 0x02) return;
  int secLen = ((s[1] & 0x0F) << 8) | s[2];
  int total = 3 + secLen;
  if (total > avail || total < 16) return;
  int progInfoLen = ((s[10] & 0x0F) << 8) | s[11];
  int pos = 12 + progInfoLen;
  int end = total - 4;
  bool haveAac = false;
  int aacPid = -1;
  int latmPid = -1;
  while (pos + 5 <= end) {
    uint8_t stype = s[pos];
    int epid = ((s[pos + 1] & 0x1F) << 8) | s[pos + 2];
    int esLen = ((s[pos + 3] & 0x0F) << 8) | s[pos + 4];
    pos += 5 + esLen;
    if (stype == 0x0F) { haveAac = true; aacPid = epid; }
    else if (stype == 0x11 && latmPid < 0) { latmPid = epid; }
  }
  if (!s_demux.hasAudio) {
    if (haveAac) {
      s_demux.audioPid = aacPid;
      s_demux.streamType = 0x0F;
      s_demux.hasAudio = true;
      LOG_PRINTF("[HLS] TS 音频 PID=%d 类型=0x0F (AAC-ADTS)\n", aacPid);
    } else if (latmPid >= 0) {
      s_demux.audioPid = latmPid;
      s_demux.streamType = 0x11;
      s_demux.hasAudio = true;
      LOG_PRINTF("[HLS] TS 音频 PID=%d 类型=0x11 (LATM)\n", latmPid);
    }
  }
}

void ts_payload(const uint8_t* data, size_t n) {
  size_t off = 0;
  if (n >= 376 && data[0] != 0x47) {
    for (size_t k = 1; k + 188 < n && k < 188; ++k) {
      if (data[k] == 0x47 && data[k + 188] == 0x47) { off = k; break; }
    }
  }
  for (; off + 188 <= n; off += 188) {
    const uint8_t* p = data + off;
    if (p[0] != 0x47) continue;
    bool pusi = (p[1] & 0x40) != 0;
    int pid = ((p[1] & 0x1F) << 8) | p[2];
    int afc = (p[3] >> 4) & 0x03;
    if (afc == 0 || afc == 2) continue;
    int po = 4;
    if (afc == 3) {
      int afl = p[4];
      po = 5 + afl;
      if (po >= 188) continue;
    }
    const uint8_t* pay = p + po;
    int plen = 188 - po;

    if (pid == 0) { parse_pat(pay, plen); continue; }
    if (s_demux.hasPmt && pid == s_demux.pmtPid) { parse_pmt(pay, plen); continue; }
    if (!s_demux.hasAudio || pid != s_demux.audioPid) continue;

    if (pusi) {
      if (plen < 9 || pay[0] != 0x00 || pay[1] != 0x00 || pay[2] != 0x01) {
        s_demux.pesSkip = 0;
        continue;
      }
      int skip = 9 + pay[8];
      s_demux.pesSkip = 0;
      if (skip >= plen) { s_demux.pesSkip = skip - plen; continue; }
      if (s_demux.streamType == 0x0F) adts_append(pay + skip, (size_t)(plen - skip));
    } else {
      int skip = s_demux.pesSkip;
      if (skip > 0) {
        if (skip >= plen) { s_demux.pesSkip = skip - plen; continue; }
        s_demux.pesSkip = 0;
        pay += skip;
        plen -= skip;
      }
      if (s_demux.streamType == 0x0F) adts_append(pay, (size_t)plen);
    }
  }
}

bool process_segment(const uint8_t* data, size_t n) {
  if (n < 4) { set_fail("分段过短"); return false; }
  bool isTs = (n >= 376 && data[0] == 0x47 && data[188] == 0x47);
  if (!isTs && n >= 376) {
    for (size_t k = 1; k < 188 && k + 188 < n; ++k) {
      if (data[k] == 0x47 && data[k + 188] == 0x47) { isTs = true; break; }
    }
  }
  if (isTs) {
    ts_payload(data, n);
    if (!s_demux.hasAudio) { set_fail("未找到音频流 (PAT/PMT)"); return false; }
    if (s_demux.streamType != 0x0F) { set_fail("TS 音频不是 AAC-ADTS (LATM 不支持)"); return false; }
    return true;
  }
  if (data[0] == 0xFF && (data[1] & 0xF0) == 0xF0 && (data[1] & 0x06) == 0) {
    adts_append(data, n);
    return true;
  }
  set_fail("未知分段格式");
  return false;
}

/* ---------------- 会话 ---------------- */
bool sleep_abort(unsigned long ms) {
  unsigned long t0 = millis();
  while (millis() - t0 < ms) {
    if (s_abort) return false;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !s_abort;
}

/* 拉一个 media playlist 到 s_pl; playlistUrl 入参为入口地址, 成功后更新为最终 media 地址 */
bool load_media_playlist(String& playlistUrl) {
  for (int hop = 0; hop < 2; ++hop) {
    size_t n = 0;
    unsigned long t0 = millis();
    FetchRes fr = fetch_url(playlistUrl, s_playlistBuf, kPlaylistCap, n, kPlaylistTimeoutMs);
    unsigned long dt = millis() - t0;
    if (fr == kFetchAborted) { set_fail("用户中止"); return false; }
    if (fr != kFetchOk) {
      if (fr == kFetchTimeout) {
        String detail = s_net.error();
        if (detail.length())
          LOG_PRINTF("[HLS] playlist 超时 耗时=%lu ms (上限 %lu ms, 详情=%s)\n", dt, kPlaylistTimeoutMs, detail.c_str());
        else
          LOG_PRINTF("[HLS] playlist 超时 耗时=%lu ms (上限 %lu ms)\n", dt, kPlaylistTimeoutMs);
        set_fail("playlist 超时");
      } else if (fr == kFetchTooLarge) {
        LOG_PRINTF("[HLS] playlist 失败 收到 %u 字节 超过上限 %u 字节\n", (unsigned)n, (unsigned)kPlaylistCap);
        set_fail("playlist 超过 64KB");
      } else {
        String detail = s_net.error();
        if (!detail.length()) detail = "未知错误";
        LOG_PRINTF("[HLS] playlist 下载失败 (%s) 耗时=%lu ms\n", detail.c_str(), dt);
        String why = String("playlist 下载失败: ") + detail;
        set_fail(why.c_str());
      }
      return false;
    }
    s_playlistBuf[n] = 0;
    if (!parse_playlist(s_playlistBuf, s_plTmp, playlistUrl)) return false;
    if (s_plTmp.master) {
      String variant = String(s_plTmp.segs[0].url);
      LOG_PRINTF("[HLS] master 变体 -> %s\n", variant.c_str());
      playlistUrl = variant;
      continue;
    }
    memcpy(&s_pl, &s_plTmp, sizeof(Playlist));
    return true;
  }
  set_fail("master 嵌套过深");
  return false;
}

bool run_session(const String& url) {
  s_error[0] = 0;
  s_played = false;
  s_frames = 0;
  s_decFail = 0;
  s_adtsRate = 0;
  s_adtsCh = 0;
  s_loggedPlaylist = false;
  s_mediaSegCount = 0;
  s_cachedKeyUri[0] = 0;
  s_net.close();
  demux_reset();
  aacdec::reset();

  LOG_PRINTF("[HLS] 打开 %s\n", url.c_str());
  String playlistUrl = url;
  if (!load_media_playlist(playlistUrl)) return false;
  s_mediaSegCount = s_pl.count;
  /* 记录实际 media playlist 地址 (master 时是变体地址) —— 重新拉取时沿用:
   * load_media_playlist 只在入口解析 URL; 为简化, master 场景的分段 URL 已在解析时
   * 按变体地址补全为绝对地址, 刷新时重新走原始 url 也能再拿到变体. */
  int lastSeq = -1;

  for (;;) {
    if (s_abort) { set_fail("用户中止"); return s_played; }
    for (int i = 0; i < s_pl.count; ++i) {
      if (s_pl.segs[i].seq <= lastSeq) continue;
      if (s_abort) { set_fail("用户中止"); return s_played; }
      int seq = s_pl.segs[i].seq;
      String segUrl(s_pl.segs[i].url);
      size_t n = 0;
      unsigned long t0 = millis();
      FetchRes fr = fetch_url(segUrl, (char*)s_segBuf, kSegCap, n, kSegmentTimeoutMs);
      unsigned long dt = millis() - t0;
      if (fr == kFetchAborted) { set_fail("用户中止"); return s_played; }
      if (fr == kFetchTimeout) {
        String detail = s_net.error();
        if (detail.length())
          LOG_PRINTF("[HLS] 分段超时 seq=%d 耗时=%lu ms (%s)\n", seq, dt, detail.c_str());
        else
          LOG_PRINTF("[HLS] 分段超时 seq=%d 耗时=%lu ms\n", seq, dt);
        set_fail("分段超时");
        return s_played;
      }
      if (fr == kFetchTooLarge) {
        LOG_PRINTF("[HLS] 分段失败 seq=%d 收到 %u 字节 超过上限 %u 字节\n", seq, (unsigned)n, (unsigned)kSegCap);
        char why[64];
        snprintf(why, sizeof(why), "分段超过 %u KB", (unsigned)(kSegCap / 1024));
        set_fail(why);
        return s_played;
      }
      if (fr != kFetchOk) {
        String detail = s_net.error();
        if (!detail.length()) detail = "未知错误";
        LOG_PRINTF("[HLS] 分段失败 seq=%d (%s) 耗时=%lu ms\n", seq, detail.c_str(), dt);
        String why = String("分段下载失败: ") + detail;
        set_fail(why.c_str());
        return s_played;
      }
      LOG_PRINTF("[HLS] 分段 ok seq=%d 字节=%d 耗时=%lu\n", seq, (int)n, dt);

      const uint8_t* payload = s_segBuf;
      size_t payloadLen = n;
      if (s_pl.hasKey) {
        uint8_t key[16];
        if (!ensure_key(playlistUrl, s_pl, key)) return s_played;
        uint8_t iv[16];
        if (s_pl.keyHasIv) {
          memcpy(iv, s_pl.keyIv, 16);
        } else {
          memset(iv, 0, 16);
          iv[12] = (uint8_t)((seq >> 24) & 0xFF);
          iv[13] = (uint8_t)((seq >> 16) & 0xFF);
          iv[14] = (uint8_t)((seq >> 8) & 0xFF);
          iv[15] = (uint8_t)(seq & 0xFF);
        }
        size_t plainLen = 0;
        if (!aes_decrypt(s_segBuf, n, key, iv, s_segPlain, plainLen)) {
          set_fail("AES 解密失败");
          return s_played;
        }
        payload = s_segPlain;
        payloadLen = plainLen;
      }

      if (!process_segment(payload, payloadLen)) return s_played;
      lastSeq = seq;
    }

    /*
     * V1.0.33: 窗口播完后**轮询**刷新 playlist, 不再"死等 0.5~3 秒"。
     * 旧逻辑先 sleep(targetDuration*500) 再刷新: 这段时间不产出任何 PCM, 直播台
     * targetDuration=4~6s 就是 2~3 秒静音 (规律性静音的根因)。
     * 新逻辑每 kPlaylistPollMs 刷新一次, 出现 seq > lastSeq 的新分段立刻处理;
     * 等待期间 I2S 输出任务照常从 PCM 环形取数播 -> 空窗被缓冲覆盖, 听不出来。
     * 分片序号检查保持不变: seq <= lastSeq 跳过(不重复播), seq > lastSeq 才播(不跳分片)。
     */
    bool found = false;
    unsigned long winMs = (unsigned long)s_pl.targetDuration * 1000UL;
    if (winMs < 3000UL) winMs = 3000UL;
    unsigned long deadline = millis() + winMs;
    /*
     * V1.0.34: 轮询间隔按 targetDuration 自适应, 避免固定 300ms 打出过多 HTTP 请求。
     *   直播台的 playlist 本来就每 targetDuration 秒才更新一次, 轮询比它快没有意义;
     *   等不到的空窗由 PCM 环形顶住 (不产生静音), 所以宁可轮询慢一点、少请求。
     *   targetDuration=4s -> 1000ms, 6s -> 1500ms, 2s -> 500ms, 1s -> 300ms。
     */
    unsigned long pollMs = (unsigned long)s_pl.targetDuration * 1000UL / 4;
    if (pollMs < kPlaylistPollMs) pollMs = kPlaylistPollMs;
    if (pollMs > 1500UL) pollMs = 1500UL;
    uint32_t fetch0 = s_playlistFetches;
    LOG_PRINTF("[HLS] 等待新分段: 轮询间隔=%lu ms (targetDuration=%d)\n", pollMs, s_pl.targetDuration);
    while (!found) {
      if (s_abort) { set_fail("用户中止"); return s_played; }
      if (millis() > deadline) break;
      if (!sleep_abort((unsigned)pollMs)) { set_fail("用户中止"); return s_played; }
      size_t n = 0;
      /* V1.0.34: 计入**每一次** HTTP 请求 (成功/超时/失败都算), 用来回答"请求量有多大" */
      s_playlistFetches++;
      FetchRes fr = fetch_url(playlistUrl, s_playlistBuf, kPlaylistCap, n, kPlaylistTimeoutMs);
      if (fr == kFetchAborted) { set_fail("用户中止"); return s_played; }
      if (fr != kFetchOk) {
        if (fr == kFetchTimeout) LOG_PRINTF("[HLS] playlist 刷新超时\n");
        else if (fr == kFetchTooLarge) LOG_PRINTF("[HLS] playlist 刷新失败 收到 %u 字节 超过上限 %u 字节\n", (unsigned)n, (unsigned)kPlaylistCap);
        else LOG_PRINTF("[HLS] playlist 刷新失败 (%s)\n", s_net.error().c_str());
        continue;
      }
      s_playlistBuf[n] = 0;
      if (!parse_playlist(s_playlistBuf, s_plTmp, playlistUrl)) continue;
      if (s_plTmp.master) continue;
      memcpy(&s_pl, &s_plTmp, sizeof(Playlist));
      for (int i = 0; i < s_pl.count; ++i) {
        if (s_pl.segs[i].seq > lastSeq) {
          /* 直播窗口已经滚过去了: 漏掉分片 (只记日志, 不改播放策略) */
          if (i == 0 && s_pl.segs[0].seq > lastSeq + 1) {
            LOG_PRINTF("[HLS] 漏分片 lastSeq=%d 首个可用 seq=%d\n", lastSeq, s_pl.segs[0].seq);
          }
          found = true;
          LOG_PRINTF("[HLS] 新分段 seq=%d (本次等待请求 playlist %u 次)\n", s_pl.segs[i].seq, s_playlistFetches - fetch0);
          break;
        }
      }
      if (found) break;
      if (s_pl.endList) { set_fail("播放列表结束"); return s_played; }
    }
    if (!found) { set_fail("等待新分段超时"); return s_played; }
  }
}

void hls_task(void* arg) {
  (void)arg;
  for (;;) {
    if (xSemaphoreTake(s_sem, portMAX_DELAY) != pdTRUE) continue;
    String url = s_reqUrl;
    s_abort = false;
    s_state = 1;
    bool played = run_session(url);
    /* V1.0.33: 会话结束 (正常结束 / 出错 / 被中止) 立刻清空环形,
     * 否则上一台的音频会拖到下一次会话才停 —— 切台时尤其明显。 */
    pcmring::flush();
    pcmring::setStarted(false);
    s_ok = played;
    if (!played && !s_error[0]) set_fail("未播出任何音频");
    if (!s_loggedPlaylist) {
      /* 这次连 ADTS 头都没解到, 也要把 playlist 行按格式打出来 */
      LOG_PRINTF("[HLS] playlist 模式=media 段数=%d 采样率=0 声道=0\n", s_mediaSegCount);
      s_loggedPlaylist = true;
    }
    s_state = 2;
  }
}

} // namespace

namespace hls {

bool begin() {
  if (s_task) return true;
  if (!s_playlistBuf) s_playlistBuf = (char*)heap_caps_malloc(kPlaylistCap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_segBuf) s_segBuf = (uint8_t*)heap_caps_malloc(kSegCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_segPlain) s_segPlain = (uint8_t*)heap_caps_malloc(kSegCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_adts) s_adts = (uint8_t*)heap_caps_malloc(kAdtsCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_playlistBuf || !s_segBuf || !s_segPlain || !s_adts) {
    LOG_PRINTLN("[HLS] PSRAM 缓冲分配失败");
    return false;
  }
  LOG_PRINTF("[HLS] 缓冲上限: playlist=%u KB 分段=%u KB x2 adts=%u KB, PSRAM 余量=%u KB\n",
             (unsigned)(kPlaylistCap / 1024), (unsigned)(kSegCap / 1024), (unsigned)(kAdtsCap / 1024),
             (unsigned)(ESP.getFreePsram() / 1024));
  if (!s_sem) s_sem = xSemaphoreCreateBinary();
  if (!s_sem) {
    LOG_PRINTLN("[HLS] 信号量创建失败");
    return false;
  }
  if (!aacdec::begin()) {
    LOG_PRINTLN("[HLS] AAC 解码器初始化失败");
    return false;
  }
  BaseType_t ok = xTaskCreate(hls_task, "radio_hls", 8192, nullptr, 3, &s_task);
  LOG_PRINTF("[HLS] HLS 任务 %s (栈=8192 优先级=3)\n", ok == pdPASS ? "已启动" : "启动失败");
  if (ok != pdPASS) { s_task = nullptr; return false; }
  return true;
}

TaskHandle_t task_handle() { return s_task; }

bool start(const String& url) {
  if (!s_task) return false;
  if (s_state == 1) return false;
  if (!url.length()) return false;
  /* V1.0.33: 起播前清空环形, 并要求先攒够几秒再放音 (避免起播断流)
   * V1.0.43: 起播预缓冲 2 秒 (PCM_HLS_PRIME_MS), 与稳态延迟无关 */
  pcmring::flush();
  /* V1.0.43: HLS 用实测定稿的 B 档 (容量 4 秒 / 软高水位 4 秒)
   * V1.0.44: 容量/高水位/门槛一次性原子设置 (免中间态) */
  pcmring::configure(PCM_RING_CAP_SECONDS_HLS, PCM_RING_HWM_SECONDS_HLS, PCM_HLS_PRIME_MS);
  pcmring::setStarted(false);
  /* V1.0.36: 延迟统计按一次播放会话算 */
  pcmring::resetLevelStats();
  /* V1.0.34: 登记生产者任务 (HLS), 防止与 MP3 生产者同时写环形 */
  pcmring::setProducerTask(s_task);
  s_reqUrl = url;
  s_abort = false;
  s_ok = false;
  s_state = 1;
  xSemaphoreGive(s_sem);
  return true;
}

void abort() {
  s_abort = true;
  s_net.abort();
}

bool done() { return s_state == 2; }

bool ok() { return s_ok; }

const char* last_error() { return s_error; }

} // namespace hls
