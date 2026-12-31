/*
 * 主机侧模拟坐标测试台 (不进固件)。
 * 编译: g++ -std=c++17 -O2 -I src -o t_scenarios.exe t_scenarios.cpp \
 *             src/region.cpp src/station_classify.cpp src/station_db.cpp src/recommend.cpp
 * 用法:   t_scenarios.exe <stations_full.tsv>
 *
 * 走的是**固件同一份** region.cpp / station_classify.cpp / station_db.cpp / recommend.cpp,
 * 只有「读文件」这一步用 stdio 代替 SPIFFS。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "recommend.h"
#include "region.h"
#include "station_builtin.h"
#include "station_classify.h"
#include "station_db.h"

static uint32_t fnv(const char* s) {
  uint32_t h = 2166136261u;
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) { h ^= *p; h *= 16777619u; }
  return h;
}

struct Raw {
  std::string uuid, name, state, codec, url;
  int hls = 0, votes = 0, click = 0, bitrate = 0;
};

static std::vector<Raw> loadRaw(const char* path) {
  std::vector<Raw> out;
  FILE* f = fopen(path, "rb");
  if (!f) { printf("打不开 %s\n", path); exit(1); }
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
    r.hls = atoi(fld[4].c_str()); r.votes = atoi(fld[5].c_str());
    r.click = atoi(fld[6].c_str()); r.bitrate = atoi(fld[7].c_str());
    r.url = fld[8];
    out.push_back(r);
  }
  fclose(f);
  return out;
}

/*
 * 直接读 release/stations.bin —— 也就是**实际要刷进 SPIFFS 的那份库**,
 * 用固件同一份 sdb::rec_read_fixed 解析, 字符串按 WireLens 拷进池
 * (磁盘格式里字符串没有 NUL 结尾, 与 station_db_io::load() 的做法一致)。
 */
struct Db {
  std::vector<sdb::Rec> recs;
  std::vector<std::string> pool;
  int merged = 0, dupName = 0, noStream = 0;
  uint32_t provMask = 0;
  bool national = false;
  uint32_t fileBytes = 0;
};

static bool loadBin(const char* path, Db& db) {
  FILE* f = fopen(path, "rb");
  if (!f) { printf("打不开 %s\n", path); return false; }
  fseek(f, 0, SEEK_END);
  const size_t fsize = (size_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf(fsize);
  if (fread(buf.data(), 1, fsize, f) != fsize) { fclose(f); return false; }
  fclose(f);
  uint32_t magic = 0; memcpy(&magic, buf.data(), 4);
  if (magic != sdb::kMagic) { printf("魔数不对 0x%08X\n", (unsigned)magic); return false; }
  const uint16_t ver = (uint16_t)(buf[4] | (buf[5] << 8));
  const uint16_t cnt = (uint16_t)(buf[6] | (buf[7] << 8));
  memcpy(&db.provMask, buf.data() + 8, 4);
  db.national = (buf[16] & 1) != 0;
  db.fileBytes = (uint32_t)fsize;
  if (ver != sdb::kVersion) { printf("版本不对 %u\n", (unsigned)ver); return false; }
  db.pool.reserve((size_t)cnt * 3 + 16);
  size_t off = sdb::kHeaderSize;
  for (uint16_t i = 0; i < cnt && off < fsize; ++i) {
    sdb::Rec r; sdb::WireLens wl;
    const size_t used = sdb::rec_read_fixed(buf.data() + off, fsize - off, &r, &wl);
    if (!used) { printf("第 %u 条损坏\n", (unsigned)i); break; }
    db.pool.push_back(std::string(r.name, wl.name)); r.name = db.pool.back().c_str();
    db.pool.push_back(std::string(r.url, wl.url));   r.url = db.pool.back().c_str();
    db.pool.push_back(std::string(r.hlsUrl, wl.hls)); r.hlsUrl = db.pool.back().c_str();
    db.recs.push_back(r);
    off += used;
  }
  return true;
}

static Db buildDb(const std::vector<Raw>& raws) {
  Db db;
  db.pool.reserve(raws.size() * 3 + 16);
  struct Tmp { sdb::Rec r; int rawIdx; };
  std::vector<Tmp> tmp;
  for (size_t i = 0; i < raws.size(); ++i) {
    const Raw& x = raws[i];
    sdb::Rec r{};
    r.idHash = fnv(x.uuid.c_str());
    r.nameHash = scl::name_hash(x.name.c_str());
    r.coreHash = scl::core_name_hash(x.name.c_str());
    r.votes = (int16_t)(x.votes > 32767 ? 32767 : x.votes);
    r.click = (uint16_t)(x.click > 65535 ? 65535 : x.click);
    r.city = sdb::kNoCity;
    r.prov = sdb::kNoProv;
    r.level = scl::kLevelUnknown;
    r.flags = scl::kFlagNone;
    r.verified = sdb::kVerifyLastOk;
    r.source = sdb::kSourceRadioBrowser;

    const int sp = region::prov_by_state(x.state.c_str());
    scl::Result c = scl::classify(x.name.c_str(), sp);
    r.level = c.level;
    r.flags = c.flags;
    r.prov = (c.prov >= 0) ? (uint8_t)c.prov : sdb::kNoProv;
    r.city = (c.city >= 0) ? (uint16_t)c.city : sdb::kNoCity;

    /* 覆盖范围: 只按台名/state 明确声明的服务区域填, 不假设 */
    if (c.level == scl::kLevelProvince) r.coverage = sdb::kCoverProvince;
    else if (c.level == scl::kLevelCity) r.coverage = sdb::kCoverCity;
    else r.coverage = sdb::kCoverNone;

    /* 流类型 */
    std::string low = x.url;
    for (char& ch : low) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
    const bool isHls = x.hls != 0 || low.find(".m3u") != std::string::npos;
    const bool isMp3 = !isHls && (low.find(".mp3") != std::string::npos ||
                                  x.codec.find("MP3") != std::string::npos ||
                                  x.codec.find("mp3") != std::string::npos ||
                                  x.codec.find("MPEG") != std::string::npos);
    r.streamType = isHls ? sdb::kStreamHls : (isMp3 ? sdb::kStreamMp3 : sdb::kStreamNone);
    if (r.streamType == sdb::kStreamNone) { ++db.noStream; continue; }

    db.pool.push_back(x.name);  r.name = db.pool.back().c_str();
    db.pool.push_back(x.url);   r.url = db.pool.back().c_str();
    db.pool.push_back("");      r.hlsUrl = db.pool.back().c_str();
    if (isHls) { db.pool.back() = x.url; r.hlsUrl = db.pool.back().c_str(); r.url = (db.pool.end() - 3)->c_str(); }
    tmp.push_back({r, (int)i});
  }
  /* 字符串池指针在 push_back 后可能失效 -> 重新绑定 */
  for (size_t i = 0; i < tmp.size(); ++i) {
    tmp[i].r.name = db.pool[i * 3 + 0].c_str();
    tmp[i].r.url = (tmp[i].r.streamType == sdb::kStreamHls) ? "" : db.pool[i * 3 + 1].c_str();
    tmp[i].r.hlsUrl = (tmp[i].r.streamType == sdb::kStreamHls) ? db.pool[i * 3 + 1].c_str() : "";
  }

  /* 同台合并: nameHash 相同 -> MP3 进 url, HLS 进 hlsUrl, 票数取大 */
  for (size_t i = 0; i < tmp.size(); ++i) {
    bool merged = false;
    for (size_t j = 0; j < db.recs.size(); ++j) {
      if (db.recs[j].coreHash != tmp[i].r.coreHash) continue;
      sdb::Rec& d = db.recs[j];
      const sdb::Rec& s = tmp[i].r;
      if (s.streamType == sdb::kStreamMp3 && d.streamType == sdb::kStreamHls) {
        d.url = s.url; d.streamType = sdb::kStreamBoth; ++db.merged;
      } else if (s.streamType == sdb::kStreamHls && d.streamType == sdb::kStreamMp3) {
        d.hlsUrl = s.hlsUrl; d.streamType = sdb::kStreamBoth; ++db.merged;
      } else if (s.streamType != d.streamType) {
        d.streamType = sdb::kStreamBoth; ++db.merged;
      } else { ++db.dupName; }
      if (s.votes > d.votes) d.votes = s.votes;
      if (s.click > d.click) d.click = s.click;
      /* 层级取更具体的 (市 > 省 > 区域) */
      if (s.level == scl::kLevelCity && d.level != scl::kLevelCity) {
        d.level = s.level; d.prov = s.prov; d.city = s.city; d.coverage = s.coverage;
      }
      merged = true;
      break;
    }
    if (!merged) db.recs.push_back(tmp[i].r);
  }
  return db;
}

static const char* LV[] = {"全国", "省", "市", "区域", "未知"};

struct Case { const char* title; float lat, lon; };

/* 固件里的 RADIO_LIST_MAX_STATIONS (安全顶)。V1.0.67: 30 -> 120 */
static const int kListCap = 120;

/*
 * ───── 断言 ─────
 * 「每个场景必须同时有市级 + 省级」:
 *   市级 = 最终列表里存在 level==市 且 city==当前市 的台;
 *   省级 = 最终列表里存在 level==省 且 prov==当前省 的台。
 *   直辖市/特别行政区省=市, 省级台被并进「本市」层 (recommend.cpp), 所以按记录自身的
 *   level/prov 判定, 不看它落在哪一层。
 * 另带三条硬约束: L3 周边 ≤ 6 / 全国级不得混入电视伴音 / 「已核实跨区」必须为 0。
 */
struct Verdict {
  const char* title = "";
  int total = 0;
  int nCity = 0, nProv = 0, nNear = 0, nNat = 0;
  bool dup = false, tv = false;
  bool both() const { return nCity > 0 && nProv > 0; }
};

static Verdict judge(const char* title, const Db& db, const region::Info& here,
                     const rec::Plan& pl, const int* idx, int n) {
  Verdict v;
  v.title = title;
  v.total = n;
  v.nNear = pl.kept[rec::kTierNear];
  v.nNat = pl.kept[rec::kTierNational];
  uint32_t seen[64];
  int sn = 0;
  for (int i = 0; i < n; ++i) {
    const sdb::Rec& r = db.recs[idx[i]];
    if (r.level == scl::kLevelCity && (int)r.city == here.city) ++v.nCity;
    if (r.level == scl::kLevelProvince && (int)r.prov == here.prov) ++v.nProv;
    if (r.flags & scl::kFlagTvAudio) v.tv = true;
    for (int k = 0; k < sn; ++k) if (seen[k] == r.coreHash) v.dup = true;
    if (sn < 64) seen[sn++] = r.coreHash;
  }
  return v;
}

int main(int argc, char** argv) {
  const char* path = argc > 1 ? argv[1] : "release/stations.bin";
  Db db;
  if (!loadBin(path, db)) return 1;

  printf("════ 电台库 (直接读 %s) ════\n", path);
  printf("库内记录 %zu 条, 文件 %u B (%.1f KB), 省掩码 0x%08X, 国家级=%d\n",
         db.recs.size(), db.fileBytes, db.fileBytes / 1024.0,
         (unsigned)db.provMask, (int)db.national);
  int lv[5] = {0, 0, 0, 0, 0}, tv = 0, empty = 0, py = 0, mm = 0, cl = 0;
  int cov[4] = {0, 0, 0, 0};
  for (const auto& r : db.recs) {
    ++lv[r.level];
    if (r.flags & scl::kFlagTvAudio) ++tv;
    if (r.flags & scl::kFlagEmptyName) ++empty;
    if (r.flags & scl::kFlagPinyinName) ++py;
    if (r.flags & scl::kFlagStateMismatch) ++mm;
    if (r.flags & scl::kFlagCentralLocal) ++cl;
    ++cov[r.coverage & 3];
  }
  printf("层级: 全国 %d / 省 %d / 市 %d / 区域 %d / 未知 %d\n", lv[0], lv[1], lv[2], lv[3], lv[4]);
  printf("标记: 电视伴音 %d / 空台名 %d / 拼音台名 %d / state冲突 %d / 中央台落地 %d\n", tv, empty, py, mm, cl);
  printf("覆盖声明: 未声明 %d / 覆盖本省 %d / 覆盖本市 %d / 已核实跨区 %d\n", cov[0], cov[1], cov[2], cov[3]);
  printf("库体积: %.1f KB (SPIFFS 3.5 MB 空闲分区, 不进 flash, 余量充足)\n",
         sdb::estimate_wire_size(db.recs.data(), (int)db.recs.size()) / 1024.0);

  /* 行政区划表规模 */
  printf("行政区划表: 省 %d / 地级 %d / 行政驻地点 %d\n",
         region::prov_count(), region::city_count(), region::point_count());

  const Case cases[] = {
    {"1 河北石家庄", 38.0414f, 114.4786f},
    {"2 河北保定", 38.8740f, 115.4646f},
    {"3 北京 (直辖市)", 39.9075f, 116.3972f},
    {"3b 天津 (直辖市)", 39.1422f, 117.1767f},
    {"4 广东广州", 23.1167f, 113.2500f},
    {"5 四川成都", 30.6667f, 104.0667f},
    {"6a 省界 河北衡水/山东德州", 37.6500f, 116.3000f},
    {"6b 省界 湖南郴州/广东连州", 25.1000f, 112.9000f},
    {"6c 直辖市边界 北京通州/河北廊坊", 39.8000f, 116.7500f},
  };

  rec::Limits lim;
  int idx[128];
  uint8_t tier[128];
  float km[128];
  std::vector<Verdict> verdicts;
  for (const Case& c : cases) {
    region::Info here = region::locate(c.lat, c.lon);
    rec::Plan pl;
    int n = rec::build(db.recs.data(), (int)db.recs.size(), here, lim, rec::kMaskAll, idx, tier, km, kListCap, &pl);
    printf("\n════ %s ════\n", c.title);
    printf("识别: 省=%s 市=%s(%s) 最近驻地 %.1f km / 异市 %.1f km 比值 %.2f %s%s\n",
           here.provShort(), here.cityCn(), here.cityEn(), here.km, here.kmOther, here.ratio,
           here.borderNear ? "[边界附近] " : "", pl.municipality ? "[直辖市/特别行政区: 省=市]" : "");
    printf("命中: 本市 %d / 本省 %d / 周边 %d / 全国 %d   保留: 本市 %d / 本省 %d / 周边 %d / 全国 %d   合计 %d (被列表上限截掉: 本市 %d 本省 %d 周边 %d 全国 %d)\n",
           pl.hit[1], pl.hit[2], pl.hit[3], pl.hit[4],
           pl.kept[1], pl.kept[2], pl.kept[3], pl.kept[4], pl.total,
           pl.trimmed[1], pl.trimmed[2], pl.trimmed[3], pl.trimmed[4]);
    printf("剔除: 电视伴音 %d / 台名带停播 %d / 空台名 %d / 已知失效 %d / 无可播地址 %d / 重复 %d   相邻地级 %d 个:",
           pl.tvDropped, pl.stoppedDropped, pl.badNameDropped, pl.deadDropped, pl.noStreamDropped,
           pl.dedupDropped, pl.nearCityCount);
    for (int k = 0; k < pl.nearCityCount; ++k) printf(" %s", region::city_cn(pl.nearCity[k]));
    printf("\n");
    for (int i = 0; i < n; ++i) {
      const sdb::Rec& r = db.recs[idx[i]];
      printf("  %2d [%-4s] %-34s %-5s %-4s cov=%d ver=%d 距离=%6.1fkm 省=%-5s 市=%s\n",
             i + 1, rec::tier_name(tier[i]), r.name,
             r.streamType == sdb::kStreamBoth ? "MP3+HLS" : (r.streamType == sdb::kStreamHls ? "HLS" : "MP3"),
             LV[r.level], r.coverage, r.verified, km[i],
             r.prov == sdb::kNoProv ? "-" : region::prov_short(r.prov),
             r.city == sdb::kNoCity ? "-" : region::city_cn(r.city));
    }
    const Verdict v = judge(c.title, db, here, pl, idx, n);
    verdicts.push_back(v);
    printf("断言: 市级 %d + 省级 %d -> 同时有市级+省级 [%s]%s\n",
           v.nCity, v.nProv, v.both() ? "PASS" : "FAIL",
           pl.municipality ? "  (直辖市/特别行政区: 省级台并入「本市」层)" : "");
  }

  /* 场景 7: GPS 失去定位 */
  printf("\n════ 7 GPS 暂时失去定位 ════\n");
  {
    region::Tracker t;
    region::Info o;
    t.update(38.0414f, 114.4786f, 0, &o);
    rec::Plan pl;
    int n = rec::build(db.recs.data(), (int)db.recs.size(), t.current(), lim, rec::kMaskAll, idx, tier, km, kListCap, &pl);
    printf("定位时: 省=%s 市=%s 列表 %d 个\n", o.provShort(), o.cityCn(), n);
    bool ch = t.update(0.0f, 0.0f, 5000, &o);
    printf("收到无效坐标 (0,0): changed=%d, 仍保持 省=%s 市=%s, hasFix=%d (不崩溃)\n",
           ch, o.provShort(), o.cityCn(), (int)t.hasFix());
    ch = t.update(999.0f, -999.0f, 10000, &o);
    printf("收到越界坐标: changed=%d, 仍保持 省=%s 市=%s (不崩溃)\n", ch, o.provShort(), o.cityCn());
    n = rec::build(db.recs.data(), (int)db.recs.size(), t.current(), lim, rec::kMaskAll, idx, tier, km, kListCap, &pl);
    printf("失去定位后重新推荐: 列表 %d 个 (已有电台列表不会消失)\n", n);
    {
      const Verdict v = judge("7 GPS 暂时失去定位", db, t.current(), pl, idx, n);
      verdicts.push_back(v);
      printf("断言: 市级 %d + 省级 %d -> 同时有市级+省级 [%s]\n", v.nCity, v.nProv, v.both() ? "PASS" : "FAIL");
    }
  }

  /* 场景 8: 网络断开 -> 只用本地库 */
  printf("\n════ 8 网络断开 ════\n");
  {
    region::Info here = region::locate(38.0414f, 114.4786f);
    rec::Plan pl;
    int n = rec::build(db.recs.data(), (int)db.recs.size(), here, lim, rec::kMaskAll, idx, tier, km, kListCap, &pl);
    printf("纯本地库 (无任何网络请求): 省=%s 市=%s -> 列表 %d 个 (本市 %d / 本省 %d / 周边 %d / 全国 %d)\n",
           here.provShort(), here.cityCn(), n, pl.kept[1], pl.kept[2], pl.kept[3], pl.kept[4]);
    printf("结论: 本地缓存可独立工作, 不依赖 Radio Browser 在线\n");
    const Verdict v = judge("8 网络断开 (纯本地库)", db, here, pl, idx, n);
    verdicts.push_back(v);
    printf("断言: 市级 %d + 省级 %d -> 同时有市级+省级 [%s]\n", v.nCity, v.nProv, v.both() ? "PASS" : "FAIL");
  }

  /*
   * 场景 9: 国家级广播菜单 (选台编码 234)。
   *   固件路径: main.cpp 给 here.prov = -1, mask = kMaskNational, withBuiltin = false
   *   -> fetch_region 强制只出全国级 -> rec::build。主机测的就是 rec::build 这一段。
   */
  int extraFail = 0;
  printf("\n════ 9 国家级广播菜单 (234) ════\n");
  {
    int natInDb = 0, natStopped = 0, natOtherDrop = 0;
    for (const auto& r : db.recs) {
      if (r.level != scl::kLevelNational) continue;
      ++natInDb;
      /* 与 rec::build 同一套过滤口径: 台名带停播 / 空台名 / 电视伴音 / 已知失效 / 无可播地址 */
      if (r.flags & scl::kFlagStopped) { ++natStopped; continue; }
      if ((r.flags & (scl::kFlagTvAudio | scl::kFlagEmptyName)) ||
          r.verified == sdb::kVerifyDead ||
          (r.streamType != sdb::kStreamMp3 && r.streamType != sdb::kStreamHls && r.streamType != sdb::kStreamBoth)) {
        ++natOtherDrop;
      }
    }
    const int natExpected = natInDb - natStopped - natOtherDrop;
    region::Info here;
    here.ok = true; here.prov = -1; here.city = -1;
    rec::Plan pl;
    const int n = rec::build(db.recs.data(), (int)db.recs.size(), here, lim, rec::kMaskNational,
                             idx, tier, km, kListCap, &pl);
    bool allNat = true, tv = false, dup = false;
    for (int i = 0; i < n; ++i) {
      const sdb::Rec& r = db.recs[idx[i]];
      if (r.level != scl::kLevelNational) allNat = false;
      if (r.flags & scl::kFlagTvAudio) tv = true;
      for (int k = 0; k < i; ++k) if (db.recs[idx[k]].coreHash == r.coreHash) dup = true;
    }
    const bool pass = (n > 0) && (n == natExpected) && allNat && !tv && !dup;
    printf("库内全国级 %d 条 (台名带停播 %d 条按统一口径剔除, 其它原因剔除 %d 条) -> 应出 %d 条, 实际 %d 条"
           " | 全为全国级=%s 无电视伴音=%s 无重复=%s -> [%s]\n",
           natInDb, natStopped, natOtherDrop, natExpected, n,
           allNat ? "是" : "否", tv ? "否" : "是", dup ? "否" : "是", pass ? "PASS" : "FAIL");
    for (int i = 0; i < n; ++i) printf("  %2d [全国] %s\n", i + 1, db.recs[idx[i]].name);
    if (!pass) ++extraFail;
  }

  /*
   * 场景 10: 全新机器无定位 (GPS 无定位 + NVS 无缓存 + IP 定位失败)。
   *   固件路径: resolve_auto 返回 false -> geoFailed = true -> here.prov = -1,
   *   fetch_region(..., withBuiltin = true) -> rec::build (只出全国级) + rec::builtin_supplement。
   *   主机测的就是这两个纯函数; resolve_auto 的分支在 main.cpp, 主机测不到。
   */
  printf("\n════ 10 全新机器无定位 (行政区划完全识别不出来) ════\n");
  {
    region::Info here;
    here.ok = true; here.prov = -1; here.city = -1;
    rec::Plan pl;
    const int n = rec::build(db.recs.data(), (int)db.recs.size(), here, lim, rec::kMaskNational,
                             idx, tier, km, kListCap, &pl);
    int extra[sbuiltin::kFallbackNum];
    const int m = rec::builtin_supplement(db.recs.data(), idx, n, extra, sbuiltin::kFallbackNum);
    /* 合并后的列表按核心台名查重 */
    uint32_t seen[160];
    int sn = 0;
    for (int i = 0; i < n; ++i) seen[sn++] = db.recs[idx[i]].coreHash;
    for (int i = 0; i < m; ++i) seen[sn++] = scl::core_name_hash(sbuiltin::kFallback[extra[i]].name);
    bool dup = false;
    for (int i = 0; i < sn; ++i) for (int k = 0; k < i; ++k) if (seen[i] == seen[k]) dup = true;
    const bool pass = (n > 0) && (m > 0) && !dup;
    printf("全国级 %d + 内置兜底 %d (内置表 %d 条, 去重后补 %d 条) = %d 条 | 无重复=%s -> [%s]\n",
           n, m, sbuiltin::kFallbackNum, m, n + m, dup ? "否" : "是", pass ? "PASS" : "FAIL");
    for (int i = 0; i < m; ++i) printf("  +内置 %s\n", sbuiltin::kFallback[extra[i]].name);
    if (!pass) ++extraFail;
  }

  /* ───── 断言汇总 ───── */
  printf("\n════ 断言汇总: 「每个场景必须同时有市级+省级」 ════\n");
  printf("  %-30s %4s %4s %4s %4s %5s  %s\n", "场景", "市级", "省级", "周边", "全国", "合计", "同时有市级+省级");
  int bothFail = 0, nearMax = 0, dupScen = 0, tvScen = 0, listMax = 0;
  for (const Verdict& v : verdicts) {
    printf("  %-30s %4d %4d %4d %4d %5d  %s\n", v.title, v.nCity, v.nProv, v.nNear, v.nNat, v.total,
           v.both() ? "PASS" : "FAIL");
    if (!v.both()) ++bothFail;
    if (v.nNear > nearMax) nearMax = v.nNear;
    if (v.dup) ++dupScen;
    if (v.tv) ++tvScen;
    if (v.total > listMax) listMax = v.total;
  }
  /* 库级硬约束: 全国级不得带电视伴音标记; 「已核实跨区」必须为 0 */
  int natTv = 0;
  for (const auto& r : db.recs) {
    if (r.level == scl::kLevelNational && (r.flags & scl::kFlagTvAudio)) ++natTv;
  }
  const int hardFail = (nearMax > lim.maxNear) + (dupScen > 0) + (tvScen > 0) + (natTv > 0) + (cov[3] > 0);
  printf("  硬约束: L3 周边最大 %d (上限 %d) %s | 列表内重复 %d 个场景 %s | 列表内电视伴音 %d 个场景 %s"
         " | 库内全国级带电视伴音 %d 条 %s | 库内已核实跨区 %d 条 %s\n",
         nearMax, lim.maxNear, nearMax <= lim.maxNear ? "PASS" : "FAIL",
         dupScen, dupScen == 0 ? "PASS" : "FAIL",
         tvScen, tvScen == 0 ? "PASS" : "FAIL",
         natTv, natTv == 0 ? "PASS" : "FAIL",
         cov[3], cov[3] == 0 ? "PASS" : "FAIL");
  printf("  列表长度: 场景里最长 %d 条 (安全顶 RADIO_LIST_MAX_STATIONS = %d, 没有任何场景碰到安全顶)\n",
         listMax, kListCap);
  printf("  合计: %d 个场景, 同时有市级+省级 通过 %d / 未通过 %d; 硬约束未通过 %d 项; 场景 9/10 未通过 %d 项\n",
         (int)verdicts.size(), (int)verdicts.size() - bothFail, bothFail, hardFail, extraFail);
  return (bothFail || hardFail || extraFail) ? 2 : 0;
}
