#include "station_db_io.h"

#include <SPIFFS.h>
#include <stdio.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "catalog.h"
#include "log.h"
#include "radio_config.h"
#include "region.h"
#include "station_classify.h"

namespace sdbio {
namespace {

constexpr size_t kPoolCap = 512 * 1024;   /* 字符串池 (PSRAM); 实测 1788 条约需 253 KB */
constexpr size_t kNatBodyCap = 120000;   /* 国家级 name=CNR/CRI 的正文上限 */

/* 与 catalog.cpp 里的 url_encode 同规则 (那边在匿名命名空间, 这里自己实现一份) */
String url_encode_local(const String& in) {
  String out;
  out.reserve(in.length() * 3);
  for (size_t i = 0; i < in.length(); ++i) {
    char c = in[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else if (c == ' ') {
      out += "%20";
    } else {
      char b[4];
      snprintf(b, sizeof(b), "%%%02X", (unsigned char)c);
      out += b;
    }
  }
  return out;
}

sdb::Rec* s_recs = nullptr;
int       s_recN = 0;
char*     s_pool = nullptr;
size_t    s_poolUsed = 0;
uint32_t  s_provMask = 0;
bool      s_national = false;
bool      s_mounted = false;
bool      s_loaded = false;
bool      s_dirty = false;
Stats     s_stats;

uint32_t fnv1a(const char* s) {
  uint32_t h = 2166136261u;
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) { h ^= *p; h *= 16777619u; }
  return h;
}

char* pool_dup(const char* s, size_t len) {
  if (!s_pool) return nullptr;
  if (s_poolUsed + len + 1 > kPoolCap) return nullptr;
  char* dst = s_pool + s_poolUsed;
  if (len) memcpy(dst, s, len);
  dst[len] = 0;
  s_poolUsed += len + 1;
  return dst;
}

bool ensureMem() {
  if (!s_recs) {
    s_recs = (sdb::Rec*)heap_caps_malloc(sizeof(sdb::Rec) * RADIO_DB_MAX_RECS,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_recs) {
      LOG_PRINTF("[DB] 记录表申请失败 (%u B)\n", (unsigned)(sizeof(sdb::Rec) * RADIO_DB_MAX_RECS));
      return false;
    }
  }
  if (!s_pool) {
    s_pool = (char*)heap_caps_malloc(kPoolCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pool) {
      LOG_PRINTF("[DB] 字符串池申请失败 (%u B)\n", (unsigned)kPoolCap);
      return false;
    }
  }
  return true;
}

/* 流类型判定: 与主机侧测试台保持一致 */
uint8_t stream_type_of(const char* url, const char* codec, int hlsField) {
  if (!url || !*url) return sdb::kStreamNone;
  char low[256];
  size_t n = strlen(url);
  if (n >= sizeof(low)) n = sizeof(low) - 1;
  for (size_t i = 0; i < n; ++i) {
    char c = url[i];
    low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
  }
  low[n] = 0;
  const bool isHls = (hlsField != 0) || strstr(low, ".m3u") != nullptr;
  if (isHls) return sdb::kStreamHls;
  if (strstr(low, ".mp3")) return sdb::kStreamMp3;
  if (codec) {
    char cl[32];
    size_t m = strlen(codec);
    if (m >= sizeof(cl)) m = sizeof(cl) - 1;
    for (size_t i = 0; i < m; ++i) {
      char c = codec[i];
      cl[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    cl[m] = 0;
    if (strstr(cl, "mp3") || strstr(cl, "mpeg")) return sdb::kStreamMp3;
  }
  return sdb::kStreamNone;
}

struct IngestCtx {
  int  forceProv;      /* >=0 = state 为空时按这个省算; -1 = 只信 state */
  int  added;
};

void ingest_cb(const catalog::DirEntry& e, void* user) {
  IngestCtx* ctx = (IngestCtx*)user;
  if (!e.name || !e.name[0]) { ++s_stats.emptyName; return; }
  if (e.lastcheckok == 0) { ++s_stats.dead; return; }
  if (!e.url || !e.url[0]) { ++s_stats.noStream; return; }

  int sp = region::prov_by_state(e.state);
  if (sp < 0 && ctx->forceProv >= 0) sp = ctx->forceProv;
  const scl::Result c = scl::classify(e.name, sp);
  if (c.flags & scl::kFlagTvAudio) { ++s_stats.tv; return; }
  if (c.flags & scl::kFlagEmptyName) { ++s_stats.emptyName; return; }
  /* 只存「认得出省/市」的台; 纯网络台 (无属地) 不入库 */
  if (c.level == scl::kLevelUnknown) return;

  const uint8_t st = stream_type_of(e.url, e.codec, e.hls);
  if (st == sdb::kStreamNone) { ++s_stats.noStream; return; }

  const uint32_t core = scl::core_name_hash(e.name);
  for (int i = 0; i < s_recN; ++i) {
    sdb::Rec& d = s_recs[i];
    if (d.coreHash != core) continue;
    /* 同台合并: MP3 进 url, HLS 进 hlsUrl */
    if (st == sdb::kStreamHls && d.streamType == sdb::kStreamMp3) {
      char* p = pool_dup(e.url, strlen(e.url));
      if (p) { d.hlsUrl = p; d.streamType = sdb::kStreamBoth; ++s_stats.merged; ++ctx->added; }
    } else if (st == sdb::kStreamMp3 && d.streamType == sdb::kStreamHls) {
      char* p = pool_dup(e.url, strlen(e.url));
      if (p) { d.url = p; d.streamType = sdb::kStreamBoth; ++s_stats.merged; ++ctx->added; }
    } else {
      ++s_stats.dupName;
    }
    if (e.votes > d.votes) d.votes = (int16_t)(e.votes > 32767 ? 32767 : e.votes);
    if (e.click > d.click) d.click = (uint16_t)(e.click > 65535 ? 65535 : e.click);
    return;
  }

  if (s_recN >= RADIO_DB_MAX_RECS) { ++s_stats.overflow; return; }
  const size_t nl = strlen(e.name);
  const size_t ul = strlen(e.url);
  if (s_poolUsed + nl + 1 + ul + 1 + 1 > kPoolCap) { ++s_stats.overflow; return; }

  sdb::Rec r;
  r.idHash = fnv1a(e.uuid ? e.uuid : e.name);
  r.nameHash = scl::name_hash(e.name);
  r.coreHash = core;
  r.votes = (int16_t)(e.votes > 32767 ? 32767 : e.votes);
  r.click = (uint16_t)(e.click > 65535 ? 65535 : e.click);
  r.city = (c.city >= 0) ? (uint16_t)c.city : sdb::kNoCity;
  r.prov = (c.prov >= 0) ? (uint8_t)c.prov : sdb::kNoProv;
  r.level = c.level;
  r.flags = c.flags;
  r.streamType = st;
  r.verified = sdb::kVerifyLastOk;
  /* 覆盖范围只按台名/state 明确声明的服务区域填, 不假设 */
  if (c.level == scl::kLevelProvince) r.coverage = sdb::kCoverProvince;
  else if (c.level == scl::kLevelCity) r.coverage = sdb::kCoverCity;
  else r.coverage = sdb::kCoverNone;
  r.source = sdb::kSourceRadioBrowser;
  r.name = pool_dup(e.name, nl);
  if (st == sdb::kStreamHls) {
    r.hlsUrl = pool_dup(e.url, ul);
    r.url = pool_dup("", 0);
  } else {
    r.url = pool_dup(e.url, ul);
    r.hlsUrl = pool_dup("", 0);
  }
  if (!r.name || !r.url || !r.hlsUrl) { ++s_stats.overflow; return; }
  s_recs[s_recN++] = r;
  ++ctx->added;
}

/* 依次尝试各镜像拉一段目录 JSON; 成功返回正文 (PSRAM, 调用方 free) */
char* fetch_dir(const String& query, size_t cap, size_t* outLen) {
  struct Mirror { const char* base; uint32_t timeoutMs; };
  const Mirror mirrors[3] = {
    { RADIO_DIR_MIRROR,  RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MIRROR2, RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MAIN,    RADIO_HTTP_TIMEOUT_MS_SHORT },
  };
  for (int i = 0; i < 3; ++i) {
    const String full = String(mirrors[i].base) + query;
    LOG_PRINTF("[DB] 拉取: %s\n", full.c_str());
    char* body = catalog::http_get_body(full, (int)mirrors[i].timeoutMs, cap, outLen);
    if (body && outLen && *outLen >= 2) return body;
    if (body) heap_caps_free(body);
    LOG_PRINTLN("[DB] 该镜像无有效响应");
  }
  return nullptr;
}

}  // namespace

bool begin() {
  if (s_mounted) return true;
  if (!SPIFFS.begin(false)) {
    LOG_PRINTLN("[DB] SPIFFS 挂载失败, 尝试格式化 (该分区 V1.0.66 之前未使用)");
    if (!SPIFFS.begin(true)) {
      LOG_PRINTLN("[DB] SPIFFS 仍不可用, 本地库功能关闭 (不影响播放)");
      return false;
    }
    LOG_PRINTLN("[DB] SPIFFS 已格式化");
  }
  s_mounted = true;
  LOG_PRINTF("[DB] SPIFFS 已挂载: 总 %u B / 已用 %u B\n",
             (unsigned)SPIFFS.totalBytes(), (unsigned)SPIFFS.usedBytes());
  return true;
}

bool mounted() { return s_mounted; }
bool loaded() { return s_loaded; }

void clear() {
  s_recN = 0;
  s_poolUsed = 0;
  s_provMask = 0;
  s_national = false;
  s_loaded = true;
  s_dirty = false;
  s_stats = Stats();
}

void markDirty() { s_dirty = true; }

int count() { return s_recN; }
const sdb::Rec* recs() { return s_recs; }
uint32_t provMask() { return s_provMask; }
bool hasProv(int prov) {
  if (prov < 0 || prov >= 32) return false;
  return (s_provMask & (1u << prov)) != 0;
}
bool hasNational() { return s_national; }
const Stats& stats() { return s_stats; }

bool load() {
  if (!s_mounted) { s_loaded = true; return false; }
  if (!ensureMem()) { s_loaded = true; return false; }
  s_recN = 0;
  s_poolUsed = 0;
  s_provMask = 0;
  s_national = false;
  s_stats = Stats();

  File f = SPIFFS.open(RADIO_DB_PATH, FILE_READ);
  if (!f) {
    LOG_PRINTLN("[DB] 本地库不存在 (首次开机), 走网络补齐");
    s_loaded = true;
    return false;
  }
  const size_t fsize = f.size();
  if (fsize < sdb::kHeaderSize) {
    LOG_PRINTF("[DB] 本地库过短 (%u B), 忽略\n", (unsigned)fsize);
    f.close();
    s_loaded = true;
    return false;
  }
  uint8_t* buf = (uint8_t*)heap_caps_malloc(fsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) {
    LOG_PRINTF("[DB] 读库缓冲申请失败 (%u B)\n", (unsigned)fsize);
    f.close();
    s_loaded = true;
    return false;
  }
  const size_t got = f.read(buf, fsize);
  f.close();
  if (got != fsize) {
    LOG_PRINTF("[DB] 读库不完整 (%u/%u)\n", (unsigned)got, (unsigned)fsize);
    heap_caps_free(buf);
    s_loaded = true;
    return false;
  }

  uint32_t magic = 0;
  memcpy(&magic, buf, 4);
  if (magic != sdb::kMagic) {
    LOG_PRINTF("[DB] 本地库魔数不对 (0x%08X), 忽略\n", (unsigned)magic);
    heap_caps_free(buf);
    s_loaded = true;
    return false;
  }
  const uint16_t ver = (uint16_t)(buf[4] | (buf[5] << 8));
  const uint16_t cnt = (uint16_t)(buf[6] | (buf[7] << 8));
  memcpy(&s_provMask, buf + 8, 4);
  s_national = (buf[16] & 1) != 0;
  if (ver != sdb::kVersion) {
    LOG_PRINTF("[DB] 本地库版本 %u != %u, 忽略\n", (unsigned)ver, (unsigned)sdb::kVersion);
    heap_caps_free(buf);
    s_loaded = true;
    return false;
  }

  size_t off = sdb::kHeaderSize;
  int ok = 0;
  for (uint16_t i = 0; i < cnt && off < fsize; ++i) {
    sdb::Rec r;
    sdb::WireLens wl;
    const size_t used = sdb::rec_read_fixed(buf + off, fsize - off, &r, &wl);
    if (!used) { LOG_PRINTF("[DB] 第 %u 条记录损坏, 停止解析\n", (unsigned)i); break; }
    /* 磁盘格式里字符串没有 NUL 结尾, 必须按 WireLens 给的长度拷进字符串池 */
    char nm[256], ur[512], hl[512];
    const size_t nl = wl.name;
    const size_t ul = wl.url;
    const size_t hll = wl.hls;
    if (nl >= sizeof(nm) || ul >= sizeof(ur) || hll >= sizeof(hl)) { off += used; continue; }
    memcpy(nm, r.name, nl); nm[nl] = 0;
    memcpy(ur, r.url, ul); ur[ul] = 0;
    memcpy(hl, r.hlsUrl, hll); hl[hll] = 0;
    r.name = pool_dup(nm, nl);
    r.url = pool_dup(ur, ul);
    r.hlsUrl = pool_dup(hl, hll);
    if (!r.name || !r.url || !r.hlsUrl) { LOG_PRINTLN("[DB] 字符串池不足, 停止解析"); break; }
    if (s_recN >= RADIO_DB_MAX_RECS) break;
    s_recs[s_recN++] = r;
    ++ok;
    off += used;
  }
  heap_caps_free(buf);
  s_stats.total = s_recN;
  s_stats.provMask = s_provMask;
  s_stats.national = s_national;
  s_stats.fileBytes = (uint32_t)fsize;
  s_stats.poolBytes = (uint32_t)s_poolUsed;
  s_loaded = true;
  LOG_PRINTF("[DB] 本地库已加载: %d 条 (文件 %u B, 字符串池 %u B, 省掩码 0x%08X, 国家级=%d)\n",
             ok, (unsigned)fsize, (unsigned)s_poolUsed, (unsigned)s_provMask, (int)s_national);
  return ok > 0;
}

bool save() {
  if (!s_mounted || !s_dirty) return true;
  if (!s_recs || s_recN <= 0) return true;
  const size_t need = sdb::estimate_wire_size(s_recs, s_recN);
  uint8_t* buf = (uint8_t*)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) {
    LOG_PRINTF("[DB] 写库缓冲申请失败 (%u B)\n", (unsigned)need);
    return false;
  }
  uint8_t* p = buf;
  memcpy(p, &sdb::kMagic, 4); p += 4;
  const uint16_t ver = sdb::kVersion;
  const uint16_t cnt = (uint16_t)s_recN;
  memcpy(p, &ver, 2); p += 2;
  memcpy(p, &cnt, 2); p += 2;
  memcpy(p, &s_provMask, 4); p += 4;
  const uint32_t ts = (uint32_t)millis();
  memcpy(p, &ts, 4); p += 4;
  const uint32_t reserved = s_national ? 1u : 0u;
  memcpy(p, &reserved, 4); p += 4;

  for (int i = 0; i < s_recN; ++i) {
    const size_t used = sdb::rec_write(s_recs[i], p, (size_t)(buf + need - p));
    if (!used) { LOG_PRINTF("[DB] 第 %d 条序列化失败\n", i); heap_caps_free(buf); return false; }
    p += used;
  }

  File f = SPIFFS.open(RADIO_DB_PATH, FILE_WRITE);
  if (!f) {
    LOG_PRINTLN("[DB] 打开本地库写入失败");
    heap_caps_free(buf);
    return false;
  }
  const size_t wrote = f.write(buf, (size_t)(p - buf));
  f.close();
  heap_caps_free(buf);
  if (wrote != (size_t)(p - buf)) {
    LOG_PRINTF("[DB] 写库不完整 (%u/%u)\n", (unsigned)wrote, (unsigned)(p - buf));
    return false;
  }
  s_dirty = false;
  s_stats.fileBytes = (uint32_t)wrote;
  LOG_PRINTF("[DB] 本地库已落盘: %d 条 / %u B (SPIFFS 余 %u B)\n",
             s_recN, (unsigned)wrote, (unsigned)(SPIFFS.totalBytes() - SPIFFS.usedBytes()));
  return true;
}

int ingestProvince(int prov) {
  if (prov < 0 || prov >= region::prov_count()) return -1;
  if (!ensureMem()) return -1;
  const char* state = region::prov_state(prov);
  if (!state || !*state) return -1;
  String q = String("?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=") +
             String(RADIO_DB_FETCH_LIMIT) + String("&state=") + url_encode_local(String(state));
  size_t blen = 0;
  char* body = fetch_dir(q, RADIO_DB_BODY_CAP, &blen);
  if (!body) return -1;

  IngestCtx ctx;
  ctx.forceProv = prov;
  ctx.added = 0;
  const int parsed = catalog::parse_directory(body, blen, ingest_cb, &ctx);
  heap_caps_free(body);
  if (parsed < 0) { ++s_stats.badJson; return -1; }

  s_provMask |= (1u << prov);
  s_dirty = true;
  s_stats.total = s_recN;
  s_stats.provMask = s_provMask;
  s_stats.poolBytes = (uint32_t)s_poolUsed;
  LOG_PRINTF("[DB] 省 %s: 目录 %d 条 -> 新增/合并 %d, 库内 %d 条 (电视伴音 %d / 空台名 %d / 无地址 %d / 失效 %d)\n",
             region::prov_short(prov), parsed, ctx.added, s_recN,
             s_stats.tv, s_stats.emptyName, s_stats.noStream, s_stats.dead);
  return ctx.added;
}

int ingestNational() {
  if (!ensureMem()) return -1;
  IngestCtx ctx;
  ctx.forceProv = -1;
  ctx.added = 0;
  static const char* kQueries[] = { "&name=CNR", "&name=CRI" };
  int parsedTotal = 0;
  for (size_t i = 0; i < sizeof(kQueries) / sizeof(kQueries[0]); ++i) {
    String q = String("?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=200") +
               String(kQueries[i]);
    size_t blen = 0;
    char* body = fetch_dir(q, kNatBodyCap, &blen);
    if (!body) continue;
    const int parsed = catalog::parse_directory(body, blen, ingest_cb, &ctx);
    heap_caps_free(body);
    if (parsed > 0) parsedTotal += parsed;
  }
  if (parsedTotal == 0) return -1;
  s_national = true;
  s_dirty = true;
  s_stats.total = s_recN;
  s_stats.national = true;
  s_stats.poolBytes = (uint32_t)s_poolUsed;
  LOG_PRINTF("[DB] 国家级: 目录 %d 条 -> 新增/合并 %d, 库内 %d 条\n", parsedTotal, ctx.added, s_recN);
  return ctx.added;
}

}  // namespace sdbio
