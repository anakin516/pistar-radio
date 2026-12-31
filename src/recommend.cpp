#include "recommend.h"

#include <string.h>

#include <algorithm>

#include "station_builtin.h"
#include "station_classify.h"

namespace rec {
namespace {

struct Cand {
  uint16_t idx;        /* 库记录下标 (RADIO_DB_MAX_RECS = 2600 < 65536) */
  uint8_t  tier;
  uint8_t  coverage;
  uint8_t  verified;
  uint8_t  mp3;
  uint8_t  specific;   /* 1 = 明确到省/市; 0 = 只知道属地 (认不出城市) */
  int16_t  votes;
  uint16_t click;
  float    km;
};   /* 16 B */

bool better(const Cand& a, const Cand& b) {
  /*
   * 同层内部排序:
   *   先要「认得出省/市」的 (周边层里相邻地级市排在「只知道属地」前面),
   *   再按 覆盖范围声明 > 数据可信度 > 地址有效性 > 距离。
   */
  if (a.specific != b.specific) return a.specific > b.specific;
  if (a.coverage != b.coverage) return a.coverage > b.coverage;
  if (a.verified != b.verified) return a.verified > b.verified;
  if (a.votes != b.votes) return a.votes > b.votes;
  if (a.click != b.click) return a.click > b.click;
  if (a.mp3 != b.mp3) return a.mp3 > b.mp3;
  if (a.km != b.km) return a.km < b.km;
  return a.idx < b.idx;
}

/* 到「电台所属地级行政驻地」的距离; 认不出城市时退到该省首府 */
float dist_of(const sdb::Rec& r, const region::Info& here) {
  if (here.city < 0) return -1.0f;
  int c = (r.city != sdb::kNoCity) ? (int)r.city : -1;
  if (c < 0 && r.prov != sdb::kNoProv) c = region::prov_capital((int)r.prov);
  if (c < 0 || c == here.city) return 0.0f;
  return region::city_distance_km(here.city, c);
}

}  // namespace

const char* tier_name(uint8_t tier) {
  switch (tier) {
    case kTierCity:     return "本市";
    case kTierProv:     return "本省";
    case kTierNear:     return "周边";
    case kTierNational: return "全国";
    default:            return "-";
  }
}

int build(const sdb::Rec* recs, int n, const region::Info& here, const Limits& lim,
          uint8_t tierMask, int* outIdx, uint8_t* outTier, float* outKm, int cap, Plan* plan) {
  Plan pl;
  if (plan) *plan = pl;
  if (!recs || n <= 0 || !here.ok) return 0;
  if (!outIdx || !outTier || cap <= 0) return 0;
  /*
   * here.prov < 0 = 不知道省 (国家级菜单 / 行政区划完全识别不出来): 只允许出全国级。
   * 其余各层都要拿省去比, 没有省就一层都不出, 不会把别的省的台混进来。
   */
  const bool noProv = (here.prov < 0);
  if (noProv && (tierMask & ~kMaskNational)) return 0;

  pl.ok = true;
  pl.prov = here.prov;
  pl.city = here.city;
  pl.municipality = !noProv && region::is_single_city_prov(here.prov);

  /*
   * L3 的「相邻地级」: 本省内按行政驻地距离取最近的几个 (不含本市)。
   * here.city < 0 表示「只知道省, 不知道市」(例如菜单里的「本省市台」,
   * 或者 IP 定位给了一个行政区划表里没有的城市), 这时本省所有地级都算周边。
   */
  {
    struct NC { float km; int city; };
    NC buf[64];
    int m = 0;
    if (!noProv) {
      for (int c = 0; c < region::city_count() && m < 64; ++c) {
        if (region::city_prov(c) != here.prov || c == here.city) continue;
        const float km = (here.city >= 0) ? region::city_distance_km(here.city, c) : 0.0f;
        if (km < 0) continue;
        buf[m].km = km;
        buf[m].city = c;
        ++m;
      }
    }
    std::sort(buf, buf + m, [](const NC& a, const NC& b) {
      if (a.km != b.km) return a.km < b.km;
      return a.city < b.city;
    });
    const int want = (lim.nearCities < 0) ? 0 : (lim.nearCities > 4 ? 4 : lim.nearCities);
    for (int i = 0; i < m && i < want; ++i) pl.nearCity[i] = buf[i].city;
    pl.nearCityCount = (m < want) ? m : want;
  }

  /* 第一遍: 过滤 + 定层 */
  /* 候选池放静态区: 实测最大候选数 = 最大省记录数 (山东 193) + 全国级 18 = 211, 320 留足余量 */
  static Cand s_cand[320];
  int candN = 0;
  for (int i = 0; i < n; ++i) {
    const sdb::Rec& r = recs[i];
    if (r.flags & scl::kFlagTvAudio)    { ++pl.tvDropped;      continue; }
    if (r.flags & scl::kFlagStopped)    { ++pl.stoppedDropped; continue; }
    if (r.flags & scl::kFlagEmptyName)  { ++pl.badNameDropped; continue; }
    if (r.verified == sdb::kVerifyDead) { ++pl.deadDropped;    continue; }
    if (r.streamType == sdb::kStreamNone) { ++pl.noStreamDropped; continue; }
    if (r.streamType != sdb::kStreamMp3 && r.streamType != sdb::kStreamHls &&
        r.streamType != sdb::kStreamBoth) { ++pl.noStreamDropped; continue; }

    uint8_t tier = kTierNone;
    const int rprov = (r.prov == sdb::kNoProv) ? -1 : (int)r.prov;
    const int rcity = (r.city == sdb::kNoCity) ? -1 : (int)r.city;

    if (r.level == scl::kLevelNational) {
      tier = kTierNational;
    } else if (noProv) {
      tier = kTierNone;   /* 不知道省: 除全国级外一层都不出 */
    } else if (r.level == scl::kLevelProvince && rprov == here.prov) {
      /* 省级台: 只看 province, 不看发射台距离 */
      tier = pl.municipality ? kTierCity : kTierProv;
    } else if (here.city >= 0 && r.level == scl::kLevelCity && rcity == here.city) {
      tier = kTierCity;
    } else if (rprov == here.prov && r.level == scl::kLevelCity) {
      /* 本省其它地级: 只有落在「相邻地级」白名单里才算周边 */
      for (int k = 0; k < pl.nearCityCount; ++k) {
        if (pl.nearCity[k] == rcity) { tier = kTierNear; break; }
      }
    } else if (rprov == here.prov && r.level == scl::kLevelRegion) {
      /* 属地明确 (state 命中本省) 但认不出城市 -> 本省其它, 归周边 */
      tier = kTierNear;
    } else if (r.coverage == sdb::kCoverCross && rprov >= 0) {
      /* 已核实的跨区覆盖才允许跨省进周边; 未经核实一律不假设覆盖范围 */
      tier = kTierNear;
    }
    if (tier == kTierNone) continue;
    if (!(tierMask & (1 << tier))) continue;

    ++pl.hit[tier];
    if (candN >= (int)(sizeof(s_cand) / sizeof(s_cand[0]))) { pl.candTruncated = true; break; }
    Cand c;
    c.idx = (uint16_t)i;
    c.tier = tier;
    c.km = dist_of(r, here);
    c.coverage = r.coverage;
    c.verified = r.verified;
    c.votes = r.votes;
    c.click = r.click;
    c.mp3 = (r.streamType == sdb::kStreamMp3 || r.streamType == sdb::kStreamBoth) ? 1 : 0;
    c.specific = (r.level == scl::kLevelCity || r.level == scl::kLevelProvince) ? 1 : 0;
    s_cand[candN++] = c;
  }

  /* 第二遍: 层内排序 */
  std::sort(s_cand, s_cand + candN, [](const Cand& a, const Cand& b) {
    if (a.tier != b.tier) return a.tier < b.tier;
    return better(a, b);
  });

  /* 第三遍: 全局去重 (coreHash) + 各层上限 + 输出 */
  int outN = 0;
  /*
   * 0 = 不限: L1 本市台与 L2 省级台必须全部纳入, 不因距离或条数被过滤。
   * 只出全国级 (国家级菜单 / 行政区划完全识别不出来) 时 L4 也不设上限:
   * 列表里全是全国级, 不存在「全国台挤占本地台」的问题, 库里的全国级一条不丢。
   */
  const bool natOnly = ((tierMask & ~kMaskNational) == 0);
  const int tierCap[5] = {0, lim.maxCity, lim.maxProv, lim.maxNear, natOnly ? 0 : lim.maxNat};
  int emittedPerTier[5] = {0, 0, 0, 0, 0};
  for (int i = 0; i < candN; ++i) {
    const Cand& c = s_cand[i];
    const sdb::Rec& r = recs[c.idx];
    if (tierCap[c.tier] > 0 && emittedPerTier[c.tier] >= tierCap[c.tier]) continue;
    if (outN >= cap) { ++pl.trimmed[c.tier]; continue; }

    /* 去重直接查已输出的条目 (不另开固定长度数组, 列表多长都能全覆盖) */
    bool dup = false;
    for (int k = 0; k < outN; ++k) {
      if (recs[outIdx[k]].coreHash == r.coreHash) { dup = true; break; }
    }
    if (dup) { ++pl.dedupDropped; continue; }

    outIdx[outN] = (int)c.idx;
    outTier[outN] = c.tier;
    outKm[outN] = c.km;
    ++outN;
    ++pl.kept[c.tier];
    ++emittedPerTier[c.tier];
  }

  pl.total = outN;
  if (plan) *plan = pl;
  return outN;
}

int builtin_supplement(const sdb::Rec* recs, const int* emittedIdx, int emittedN, int* outIdx, int cap) {
  if (!outIdx || cap <= 0) return 0;
  if (!recs || !emittedIdx) emittedN = 0;
  int n = 0;
  for (int i = 0; i < sbuiltin::kFallbackNum && n < cap; ++i) {
    const uint32_t h = scl::core_name_hash(sbuiltin::kFallback[i].name);
    bool dup = false;
    for (int k = 0; k < emittedN && !dup; ++k) {
      if (recs[emittedIdx[k]].coreHash == h) dup = true;
    }
    for (int k = 0; k < n && !dup; ++k) {
      if (scl::core_name_hash(sbuiltin::kFallback[outIdx[k]].name) == h) dup = true;
    }
    if (!dup) outIdx[n++] = i;
  }
  return n;
}

}  // namespace rec
