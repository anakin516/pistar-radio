/*
 * 主机侧工具: 从 Radio Browser 目录导出生成 SPIFFS 用的 stations.bin。
 *
 * 【不进固件】用 g++ 原生编译, 复用固件同一份
 *   region.cpp / station_classify.cpp / station_db.cpp,
 *   所以分类结果与设备端**逐字节一致**, 不会因为 Python 重写一遍而走样。
 *
 * 编译:
 *   g++ -std=c++17 -O2 -I src -o gen_station_db.exe \
 *       tools/host/gen_station_db.cpp \
 *       src/region.cpp src/station_classify.cpp src/station_db.cpp
 *
 * 用法:
 *   gen_station_db.exe <stations_full.tsv> <输出 stations.bin>
 *
 * stations_full.tsv 每行 9 列 (Tab 分隔):
 *   uuid \t name \t state \t codec \t hls \t votes \t clickcount \t bitrate \t url_resolved
 * 可用 tools/host/fetch_stations.py 从 Radio Browser 导出。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "region.h"
#include "station_classify.h"
#include "station_db.h"

static uint32_t fnv(const char* s) {
  uint32_t h = 2166136261u;
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) { h ^= *p; h *= 16777619u; }
  return h;
}

struct Raw {
  std::string uuid, name, state, codec, url;
  int hls = 0, votes = 0, click = 0;
};

int main(int argc, char** argv) {
  if (argc < 3) {
    printf("用法: %s <stations_full.tsv> <输出 stations.bin>\n", argv[0]);
    return 1;
  }
  FILE* f = fopen(argv[1], "rb");
  if (!f) { printf("打不开 %s\n", argv[1]); return 1; }

  std::vector<Raw> raws;
  char line[4096];
  while (fgets(line, sizeof line, f)) {
    size_t L = strlen(line);
    while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
    std::vector<std::string> fld;
    std::string cur;
    for (char* p = line; *p; ++p) {
      if (*p == '\t') { fld.push_back(cur); cur.clear(); }
      else cur += *p;
    }
    fld.push_back(cur);
    while (fld.size() < 9) fld.push_back("");
    Raw r;
    r.uuid = fld[0]; r.name = fld[1]; r.state = fld[2]; r.codec = fld[3];
    r.hls = atoi(fld[4].c_str());
    r.votes = atoi(fld[5].c_str());
    r.click = atoi(fld[6].c_str());
    r.url = fld[8];
    raws.push_back(r);
  }
  fclose(f);

  std::vector<sdb::Rec> recs;
  std::vector<std::string> pool;
  pool.reserve(raws.size() * 3 + 16);

  int tv = 0, empty = 0, noStream = 0, dead = 0, unknown = 0, merged = 0, dupName = 0, overflow = 0;
  uint32_t provMask = 0;
  bool national = false;

  for (const Raw& x : raws) {
    if (x.name.empty()) { ++empty; continue; }
    const int sp = region::prov_by_state(x.state.c_str());
    const scl::Result c = scl::classify(x.name.c_str(), sp);
    if (c.flags & scl::kFlagTvAudio) { ++tv; continue; }
    if (c.flags & scl::kFlagEmptyName) { ++empty; continue; }
    if (c.level == scl::kLevelUnknown) { ++unknown; continue; }

    std::string low = x.url;
    for (char& ch : low) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
    const bool isHls = (x.hls != 0) || low.find(".m3u") != std::string::npos;
    const bool isMp3 = !isHls && (low.find(".mp3") != std::string::npos ||
                                  x.codec.find("MP3") != std::string::npos ||
                                  x.codec.find("mp3") != std::string::npos ||
                                  x.codec.find("MPEG") != std::string::npos);
    if (!isHls && !isMp3) { ++noStream; continue; }

    const uint32_t core = scl::core_name_hash(x.name.c_str());
    bool hit = false;
    for (auto& d : recs) {
      if (d.coreHash != core) continue;
      if (isHls && d.streamType == sdb::kStreamMp3) {
        pool.push_back(x.url); d.hlsUrl = pool.back().c_str();
        d.streamType = sdb::kStreamBoth; ++merged;
      } else if (isMp3 && d.streamType == sdb::kStreamHls) {
        pool.push_back(x.url); d.url = pool.back().c_str();
        d.streamType = sdb::kStreamBoth; ++merged;
      } else {
        ++dupName;
      }
      if (x.votes > d.votes) d.votes = (int16_t)(x.votes > 32767 ? 32767 : x.votes);
      if (x.click > d.click) d.click = (uint16_t)(x.click > 65535 ? 65535 : x.click);
      hit = true;
      break;
    }
    if (hit) continue;

    if (recs.size() >= 2600) { ++overflow; continue; }
    sdb::Rec r{};
    r.idHash = fnv(x.uuid.c_str());
    r.nameHash = scl::name_hash(x.name.c_str());
    r.coreHash = core;
    r.votes = (int16_t)(x.votes > 32767 ? 32767 : x.votes);
    r.click = (uint16_t)(x.click > 65535 ? 65535 : x.click);
    r.city = (c.city >= 0) ? (uint16_t)c.city : sdb::kNoCity;
    r.prov = (c.prov >= 0) ? (uint8_t)c.prov : sdb::kNoProv;
    r.level = c.level;
    r.flags = c.flags;
    r.streamType = isHls ? sdb::kStreamHls : sdb::kStreamMp3;
    r.verified = sdb::kVerifyLastOk;
    /* 覆盖范围只按台名/state 明确声明的服务区域填, 不假设 */
    if (c.level == scl::kLevelProvince) r.coverage = sdb::kCoverProvince;
    else if (c.level == scl::kLevelCity) r.coverage = sdb::kCoverCity;
    else r.coverage = sdb::kCoverNone;
    r.source = sdb::kSourceRadioBrowser;
    pool.push_back(x.name); r.name = pool.back().c_str();
    pool.push_back(x.url);
    if (isHls) r.hlsUrl = pool.back().c_str(); else r.url = pool.back().c_str();
    pool.push_back("");
    if (isHls) r.url = pool.back().c_str(); else r.hlsUrl = pool.back().c_str();
    recs.push_back(r);
    if (c.prov >= 0 && c.prov < 32) provMask |= (1u << c.prov);
    if (c.level == scl::kLevelNational) national = true;
  }

  /* 序列化 */
  const size_t need = sdb::estimate_wire_size(recs.data(), (int)recs.size());
  std::vector<uint8_t> buf(need);
  uint8_t* p = buf.data();
  auto put16 = [&](uint16_t v) { *p++ = (uint8_t)(v & 0xFF); *p++ = (uint8_t)(v >> 8); };
  auto put32 = [&](uint32_t v) {
    *p++ = (uint8_t)(v & 0xFF); *p++ = (uint8_t)((v >> 8) & 0xFF);
    *p++ = (uint8_t)((v >> 16) & 0xFF); *p++ = (uint8_t)((v >> 24) & 0xFF);
  };
  put32(sdb::kMagic);
  put16(sdb::kVersion);
  put16((uint16_t)recs.size());
  put32(provMask);
  put32(0);                                  /* timestamp: 由设备落盘时覆盖 */
  put32(national ? 1u : 0u);                 /* reserved bit0 = 国家级已入库 */
  for (const auto& r : recs) {
    const size_t used = sdb::rec_write(r, p, (size_t)(buf.data() + need - p));
    if (!used) { printf("序列化失败\n"); return 1; }
    p += used;
  }

  FILE* o = fopen(argv[2], "wb");
  if (!o) { printf("打不开输出 %s\n", argv[2]); return 1; }
  fwrite(buf.data(), 1, (size_t)(p - buf.data()), o);
  fclose(o);

  /* 回读校验: 用固件同一份 rec_read_fixed 解析一遍, 确认条数与字段对得上 */
  int okN = 0;
  size_t off = sdb::kHeaderSize;
  const size_t total = (size_t)(p - buf.data());
  for (size_t i = 0; i < recs.size() && off < total; ++i) {
    sdb::Rec back;
    sdb::WireLens wl;
    const size_t used = sdb::rec_read_fixed(buf.data() + off, total - off, &back, &wl);
    if (!used) break;
    if (back.coreHash != recs[i].coreHash || wl.name != strlen(recs[i].name)) {
      printf("回读校验失败 @%zu\n", i);
      return 1;
    }
    off += used;
    ++okN;
  }

  int lv[5] = {0, 0, 0, 0, 0};
  int py = 0, mm = 0, cl = 0;
  for (const auto& r : recs) {
    ++lv[r.level];
    if (r.flags & scl::kFlagPinyinName) ++py;
    if (r.flags & scl::kFlagStateMismatch) ++mm;
    if (r.flags & scl::kFlagCentralLocal) ++cl;
  }
  printf("输入 %zu 条 -> 库内 %zu 条 (回读校验 %d 条通过)\n", raws.size(), recs.size(), okN);
  printf("剔除: 电视伴音 %d / 空台名 %d / 无可播地址 %d / 无属地 %d / 库满 %d\n",
         tv, empty, noStream, unknown, overflow);
  printf("合并: 同台 MP3+HLS %d / 纯重复 %d\n", merged, dupName);
  printf("层级: 全国 %d / 省 %d / 市 %d / 区域 %d / 未知 %d\n", lv[0], lv[1], lv[2], lv[3], lv[4]);
  printf("标记: 拼音台名 %d / state冲突 %d / 中央台落地 %d\n", py, mm, cl);
  printf("省掩码 0x%08X (已覆盖 %d 个省级行政区), 国家级=%d\n",
         (unsigned)provMask, __builtin_popcount(provMask), (int)national);
  printf("输出 %s: %zu B (%.1f KB)\n", argv[2], total, total / 1024.0);
  return 0;
}
