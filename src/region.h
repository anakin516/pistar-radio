#pragma once

/*
 * 全国行政区划识别 (纯 C++, 不依赖 Arduino, 可在主机上原生编译做模拟坐标测试)
 *
 * 数据表: src/admin_tables.inc (由 tools/gen_admin_tables.py 从 GeoNames cities500 生成)
 *   kAdminProvs[34]   省/自治区/直辖市/特别行政区
 *   kAdminCities[361] 地级行政区 (含省直辖县级行政区; 直辖市/港澳台各 1 个, 与省同名)
 *   kAdminPoints[2374] 行政驻地点 (WGS-84)
 *   kProvAliases / kCityAliases / kDistrictAliases  旧式拼音与区县级别名
 *
 * 坐标系: 全链路 WGS-84。
 *   GPS NMEA 输出 = WGS-84; city_coords.inc = WGS-84; 本表 = WGS-84。
 *   不使用 GCJ-02, 因此不存在 500 m 量级的系统性偏差。
 *
 * 判定方法: 最近行政驻地点 (Voronoi) + 次近异市点的距离比做边界置信度。
 *   直辖市/特别行政区天然「省 = 市」, 不需要特殊分支。
 */

#include <stdint.h>

namespace region {

/* ---- 边界防抖参数 (与 radio_config.h 的 REGION_* 保持一致, 这里是纯逻辑默认值) ---- */
constexpr float    kBorderRatio      = 1.15f;   /* 次近异市距离 / 最近距离 < 该值 => 边界附近 */
constexpr float    kSwitchAdvantageKm = 3.0f;   /* 候选市必须比当前市近这么多公里 */
constexpr uint32_t kSwitchHoldMs     = 15000;   /* 候选市必须连续稳定这么久才切换 */

struct Info {
  bool  ok = false;
  int   prov = -1;        /* 0..33, 见 kAdminProvs */
  int   city = -1;        /* 0..360, 见 kAdminCities */
  int   point = -1;       /* 最近行政驻地点索引 */
  float km = -1.0f;       /* 到最近点 (km) */
  float kmOther = -1.0f;  /* 到最近的「另一个地级」的点 (km) */
  float ratio = 0.0f;     /* kmOther / km */
  bool  borderNear = false;
  const char* provShort() const;
  const char* cityCn() const;
  const char* cityEn() const;
};

/* 单次定位: 不带状态, 纯函数 */
Info locate(float lat, float lon);

/* ---- 表访问 ---- */
int         prov_count();
const char* prov_short(int prov);
const char* prov_full(int prov);
const char* prov_state(int prov);      /* Radio Browser 的 state 字段值 */
int         city_count();
const char* city_cn(int city);        /* 可能为空串 (取不到可靠中文名时) */
const char* city_en(int city);
int         city_prov(int city);
int         point_count();
/* 该省/自治区/直辖市/特别行政区的首府所在地级索引, 无 -1 */
int         prov_capital(int prov);
/* 该省级行政区是否只有 1 个地级 (直辖市 / 特别行政区): 此时省 = 市 */
bool        is_single_city_prov(int prov);
/* 该省下辖的地级个数 */
int         cities_in_prov(int prov);

/* 省名/拼音别名 -> 省索引, 找不到 -1 */
int prov_by_name(const char* name);
/* Radio Browser 的 state 字段 -> 省索引, 找不到 -1 */
int prov_by_state(const char* state);
/* 地级中文名/拼音 -> 地级索引, 找不到 -1 */
int city_by_name(const char* name);
/* 旧式拼音/区县别名 -> 地级索引, 找不到 -1 */
int city_by_alias(const char* alias);

/* 该地级的行政驻地点索引 (该地级下第一个点), 无 -1 */
int   city_seat_point(int city);
/* 两个地级行政驻地之间的直线距离 (km); 任一无效返回 -1 */
float city_distance_km(int cityA, int cityB);

/*
 * 带滞回的状态机: 只有「候选市明显更近 + 不是边界附近 + 连续稳定 kSwitchHoldMs」
 * 才认为发生了切换。返回 true 表示省或地级发生了变化 (out 给出新的 Info)。
 */
class Tracker {
 public:
  void reset();
  /* nowMs 单调递增的毫秒时钟 */
  bool update(float lat, float lon, uint32_t nowMs, Info* out);
  bool hasFix() const { return has_; }
  const Info& current() const { return cur_; }
  /* 手动指定一个行政区 (GPS 无定位时用), 立即生效 */
  void forceCity(int city, Info* out);

 private:
  Info     cur_;
  bool     has_ = false;
  int      pendingCity_ = -1;
  uint32_t pendingSince_ = 0;
};

}  // namespace region
