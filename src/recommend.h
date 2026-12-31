#pragma once

/*
 * 四层智能推荐 (纯 C++, 不依赖 Arduino / SPIFFS, 可在主机上原生编译做模拟坐标测试)
 *
 * 默认顺序:
 *   L1 本城市级台  ->  L2 本省省级台  ->  L3 实际覆盖当前位置的周边  ->  L4 全国级
 * 同级内部排序:
 *   覆盖范围声明 > 数据可信度(votes/click) > 地址有效性(verified) > 距离
 *
 * 硬性口径:
 *   - 省级台只看 province, 不因发射台远而排除, 也不要求发射台在当前城市;
 *   - 距离一律用「电台所属市/县的行政驻地坐标」(region::kAdminPoints),
 *     不用 Radio Browser 的台站坐标 (覆盖率审计证实不可用);
 *   - 距离只参与同级内部排序, 坐标缺失不等于不可推荐;
 *   - coverage == kCoverNone 时不做任何覆盖范围假设;
 *   - 同一电台不得因命中多个条件而重复出现 (nameHash 全局去重, 保留最先命中的层);
 *   - 不把相邻省份的电台整片塞进推荐: L3 只收本省相邻地级 + 本省属地明确但认不出城市的台,
 *     并且硬上限 maxNear;
 *   - 推荐优先级 != 射频信号强度, 依据是服务区域。
 *   - here.prov < 0 (国家级菜单 / 行政区划完全识别不出来): 只出全国级, 其余各层一层都不出;
 *     识别不出来时再由 builtin_supplement() 补内置兜底台, 不会返回空列表。
 */

#include <stdint.h>

#include "region.h"
#include "station_db.h"

namespace rec {

enum Tier : uint8_t {
  kTierNone     = 0,
  kTierCity     = 1,   /* 本城市级 */
  kTierProv     = 2,   /* 本省省级 */
  kTierNear     = 3,   /* 实际覆盖当前位置的周边 */
  kTierNational = 4,   /* 全国级 (独立分类, 不混进本地台) */
};

struct Limits {
  int maxCity = 0;       /* L1 上限; 0 = 不限 (本市台全部纳入) */
  int maxProv = 0;       /* L2 上限; 0 = 不限 (省级台必须全部纳入, 不因距离过滤) */
  int maxNear = 6;       /* L3 上限 (防止把一堆台塞进来) */
  int maxNat  = 6;       /* L4 上限 */
  int nearCities = 2;    /* L3 只取本省内最近的这几个相邻地级 */
};

struct Plan {
  bool ok = false;
  int  prov = -1;
  int  city = -1;
  bool municipality = false;      /* 直辖市/特别行政区: 省 = 市, L1/L2 合并 */
  int  hit[5]  = {0, 0, 0, 0, 0}; /* 各层原始命中数 (去重前) */
  int  kept[5] = {0, 0, 0, 0, 0}; /* 各层最终保留数 */
  int  trimmed[5] = {0, 0, 0, 0, 0}; /* 各层因「列表总条数上限」被截掉的条数 */
  int  total = 0;
  int  dedupDropped = 0;
  int  tvDropped = 0;             /* 电视伴音被剔除 */
  int  stoppedDropped = 0;        /* 台名自带「停播」被剔除 (lastcheckok 不等于真在播) */
  int  badNameDropped = 0;        /* 空台名被剔除 */
  int  deadDropped = 0;           /* 已知失效被剔除 */
  int  noStreamDropped = 0;       /* 没有可播地址被剔除 */
  int  nearCity[4] = {-1, -1, -1, -1};
  int  nearCityCount = 0;
  bool candTruncated = false;      /* 候选池写满被截断 (正常不会发生) */
};

const char* tier_name(uint8_t tier);

/* tierMask: 允许输出的层 (位掩码, 用 Tier 值当位)
 *   kMaskCity = 1<<1, kMaskProv = 1<<2, kMaskNear = 1<<3, kMaskNational = 1<<4 */
constexpr uint8_t kMaskCity     = 1 << kTierCity;
constexpr uint8_t kMaskProv     = 1 << kTierProv;
constexpr uint8_t kMaskNear     = 1 << kTierNear;
constexpr uint8_t kMaskNational = 1 << kTierNational;
constexpr uint8_t kMaskAll      = kMaskCity | kMaskProv | kMaskNear | kMaskNational;
constexpr uint8_t kMaskLocal    = kMaskCity | kMaskProv;    /* 手动选城市: 本市 + 本省 */

/*
 * 输入: 库记录数组 recs[0..n)
 * 输出: outIdx / outTier / outKm 三个并行数组, 按最终顺序填好, 返回条数 (<= cap)
 *       plan 给出各层命中/保留数与各类剔除统计, 供串口日志核对
 */
int build(const sdb::Rec* recs, int n, const region::Info& here, const Limits& lim,
          uint8_t tierMask, int* outIdx, uint8_t* outTier, float* outKm, int cap, Plan* plan);

/*
 * 行政区划完全识别不出来时: 在已选出的全国级台后面追加内置兜底台。
 *   - 按核心台名哈希去重: 与已选台同名的内置台不重复出现, 内置台之间也不重复;
 *   - outIdx 填 sbuiltin::kFallback 的下标 (见 station_builtin.h);
 *   - 返回条数 (<= cap); cap <= 0 或 outIdx 为空返回 0。
 * 纯逻辑, 不依赖 Arduino; 固件与主机测试台走同一份。
 */
int builtin_supplement(const sdb::Rec* recs, const int* emittedIdx, int emittedN, int* outIdx, int cap);

}  // namespace rec
