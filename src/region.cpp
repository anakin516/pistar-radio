#include "region.h"

#include <math.h>
#include <string.h>

#include "admin_tables.inc"

namespace region {
namespace {

constexpr double kRad = 0.017453292519943295;
constexpr double kEarthKm = 6371.0;

inline double haversine_km(double lat1, double lon1, double lat2, double lon2) {
  const double a = sin((lat2 - lat1) * kRad / 2.0);
  const double b = sin((lon2 - lon1) * kRad / 2.0);
  const double h = a * a + cos(lat1 * kRad) * cos(lat2 * kRad) * b * b;
  double s = sqrt(h);
  if (s > 1.0) s = 1.0;
  return 2.0 * kEarthKm * asin(s);
}

/* 英文整词匹配 (允许拼音里的空格/连字符/撇号)。Xian 不能命中 Xianyang。 */
bool latin_word(const char* name, const char* term) {
  if (!term || !*term) return false;
  auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  for (const char* start = name; *start; ++start) {
    if (!letter(*start)) continue;
    if (start != name && letter(start[-1])) continue;
    const char* p = start;
    const char* q = term;
    while (*p && *q) {
      if (*p == ' ' || *p == '-' || *p == '\'') { ++p; continue; }
      if (*q == ' ') { ++q; continue; }
      if (!letter(*p) || (*p | 32) != (*q | 32)) break;
      ++p;
      ++q;
    }
    if (!*q && !letter(*p)) return true;
  }
  return false;
}

/* 每个地级的「行政驻地」= 该地级下第一个点。首次使用时建一次缓存 (361 x 2 B)。 */
int16_t s_seat[kAdminCityNum];
bool    s_seatReady = false;

void build_seats() {
  if (s_seatReady) return;
  for (int c = 0; c < kAdminCityNum; ++c) s_seat[c] = -1;
  for (int i = 0; i < kAdminPointNum; ++i) {
    const int c = (int)kAdminPoints[i].city;
    if (c >= 0 && c < kAdminCityNum && s_seat[c] < 0) s_seat[c] = (int16_t)i;
  }
  s_seatReady = true;
}

bool contains_cjk(const char* s) {
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
    if (*p >= 0xE0) return true;   /* UTF-8 多字节首字节 */
  }
  return false;
}

bool name_has_alias(const char* name, const char* alias) {
  if (!alias || !*alias) return false;
  if (contains_cjk(alias)) return strstr(name, alias) != nullptr;
  return latin_word(name, alias);
}

}  // namespace

const char* Info::provShort() const { return prov >= 0 ? kAdminProvs[prov].shortcn : ""; }
const char* Info::cityCn() const { return city >= 0 ? kAdminCities[city].cn : ""; }
const char* Info::cityEn() const { return city >= 0 ? kAdminCities[city].en : ""; }

int prov_count() { return kAdminProvNum; }
const char* prov_short(int p) { return (p >= 0 && p < kAdminProvNum) ? kAdminProvs[p].shortcn : ""; }
const char* prov_full(int p) { return (p >= 0 && p < kAdminProvNum) ? kAdminProvs[p].full : ""; }
const char* prov_state(int p) { return (p >= 0 && p < kAdminProvNum) ? kAdminProvs[p].state : ""; }

int city_count() { return kAdminCityNum; }
const char* city_cn(int c) { return (c >= 0 && c < kAdminCityNum) ? kAdminCities[c].cn : ""; }
const char* city_en(int c) { return (c >= 0 && c < kAdminCityNum) ? kAdminCities[c].en : ""; }
int city_prov(int c) { return (c >= 0 && c < kAdminCityNum) ? (int)kAdminCities[c].prov : -1; }
int point_count() { return kAdminPointNum; }

int prov_capital(int prov) {
  if (prov < 0 || prov >= kAdminProvNum) return -1;
  for (int c = 0; c < kAdminCityNum; ++c) {
    if ((int)kAdminCities[c].prov == prov && (kAdminCities[c].flags & 1)) return c;
  }
  return -1;
}

int cities_in_prov(int prov) {
  if (prov < 0 || prov >= kAdminProvNum) return 0;
  int n = 0;
  for (int c = 0; c < kAdminCityNum; ++c) {
    if ((int)kAdminCities[c].prov == prov) ++n;
  }
  return n;
}

bool is_single_city_prov(int prov) { return cities_in_prov(prov) == 1; }

int prov_by_name(const char* name) {
  if (!name || !*name) return -1;
  for (int i = 0; i < kAdminProvNum; ++i) {
    const char* s = kAdminProvs[i].shortcn;
    const char* f = kAdminProvs[i].full;
    if (*s && strstr(name, s)) return i;
    if (*f && strstr(name, f)) return i;
  }
  for (int i = 0; i < kProvAliasesNum; ++i) {
    if (name_has_alias(name, kProvAliases[i].alias)) return (int)kProvAliases[i].idx;
  }
  return -1;
}

int prov_by_state(const char* state) {
  if (!state || !*state) return -1;
  for (int i = 0; i < kAdminProvNum; ++i) {
    if (strcmp(state, kAdminProvs[i].state) == 0) return i;
  }
  /* Radio Browser 里台湾有时写 "Taiwan" 而不是 "Taiwan Sheng" */
  if (strcmp(state, "Taiwan") == 0) {
    for (int i = 0; i < kAdminProvNum; ++i) {
      if (strcmp(kAdminProvs[i].shortcn, "台湾") == 0) return i;
    }
  }
  /* 兜底: 大小写不敏感的完整比较 */
  for (int i = 0; i < kAdminProvNum; ++i) {
    const char* a = state;
    const char* b = kAdminProvs[i].state;
    while (*a && *b && ((*a | 32) == (*b | 32))) { ++a; ++b; }
    if (!*a && !*b) return i;
  }
  return -1;
}

int city_by_name(const char* name) {
  if (!name || !*name) return -1;
  for (int i = 0; i < kAdminCityNum; ++i) {
    const char* cn = kAdminCities[i].cn;
    if (*cn && strstr(name, cn)) return i;
  }
  for (int i = 0; i < kAdminCityNum; ++i) {
    if (latin_word(name, kAdminCities[i].en)) return i;
  }
  return -1;
}

int city_by_alias(const char* alias) {
  if (!alias || !*alias) return -1;
  for (int i = 0; i < kCityAliasesNum; ++i) {
    if (strcmp(alias, kCityAliases[i].alias) == 0) return (int)kCityAliases[i].idx;
  }
  for (int i = 0; i < kDistrictAliasesNum; ++i) {
    if (strcmp(alias, kDistrictAliases[i].alias) == 0) return (int)kDistrictAliases[i].idx;
  }
  return -1;
}

int city_seat_point(int city) {
  if (city < 0 || city >= kAdminCityNum) return -1;
  build_seats();
  return s_seat[city];
}

float city_distance_km(int cityA, int cityB) {
  if (cityA < 0 || cityB < 0 || cityA >= kAdminCityNum || cityB >= kAdminCityNum) return -1.0f;
  const int ia = city_seat_point(cityA);
  const int ib = city_seat_point(cityB);
  if (ia < 0 || ib < 0) return -1.0f;
  return (float)haversine_km(kAdminPoints[ia].lat, kAdminPoints[ia].lon,
                             kAdminPoints[ib].lat, kAdminPoints[ib].lon);
}

Info locate(float lat, float lon) {
  Info out;
  if (!(lat >= -90.0f && lat <= 90.0f) || !(lon >= -180.0f && lon <= 180.0f)) return out;

  /* 第一遍: 最近行政驻地点 */
  int best = -1;
  double bestKm = 1e18;
  for (int i = 0; i < kAdminPointNum; ++i) {
    const AdminPoint& p = kAdminPoints[i];
    const double km = haversine_km(lat, lon, p.lat, p.lon);
    if (km < bestKm) { bestKm = km; best = i; }
  }
  if (best < 0) return out;
  const int bestCity = (int)kAdminPoints[best].city;

  /* 第二遍: 最近的「另一个地级」的点 (边界置信度用) */
  double otherKm = 1e18;
  for (int i = 0; i < kAdminPointNum; ++i) {
    if ((int)kAdminPoints[i].city == bestCity) continue;
    const double km = haversine_km(lat, lon, kAdminPoints[i].lat, kAdminPoints[i].lon);
    if (km < otherKm) otherKm = km;
  }

  out.ok = true;
  out.point = best;
  out.city = bestCity;
  out.prov = city_prov(bestCity);
  out.km = (float)bestKm;
  out.kmOther = (float)otherKm;
  out.ratio = (bestKm > 1e-6) ? (float)(otherKm / bestKm) : 99.0f;
  out.borderNear = (out.ratio < kBorderRatio);
  return out;
}

/* ---------------- Tracker ---------------- */

void Tracker::reset() {
  cur_ = Info();
  has_ = false;
  pendingCity_ = -1;
  pendingSince_ = 0;
}

void Tracker::forceCity(int city, Info* out) {
  Info info;
  if (city >= 0 && city < kAdminCityNum) {
    info.ok = true;
    info.city = city;
    info.prov = city_prov(city);
    info.point = -1;
    info.km = 0.0f;
    info.kmOther = 0.0f;
    info.ratio = 99.0f;
    info.borderNear = false;
  }
  cur_ = info;
  has_ = info.ok;
  pendingCity_ = -1;
  pendingSince_ = 0;
  if (out) *out = cur_;
}

bool Tracker::update(float lat, float lon, uint32_t nowMs, Info* out) {
  Info now = locate(lat, lon);
  if (!now.ok) {
    if (out) *out = cur_;
    return false;
  }
  if (!has_) {
    cur_ = now;
    has_ = true;
    pendingCity_ = -1;
    if (out) *out = cur_;
    return true;
  }
  if (now.city == cur_.city) {
    /* 同一个地级: 只刷新距离与边界标记, 不算切换 */
    cur_.point = now.point;
    cur_.km = now.km;
    cur_.kmOther = now.kmOther;
    cur_.ratio = now.ratio;
    cur_.borderNear = now.borderNear;
    pendingCity_ = -1;
    if (out) *out = cur_;
    return false;
  }

  /* 候选市必须明显更近: 算当前位置到「当前市」最近点的距离 */
  double curKm = 1e18;
  for (int i = 0; i < kAdminPointNum; ++i) {
    if ((int)kAdminPoints[i].city != cur_.city) continue;
    const double km = haversine_km(lat, lon, kAdminPoints[i].lat, kAdminPoints[i].lon);
    if (km < curKm) curKm = km;
  }
  const bool advantage = (curKm - (double)now.km) >= (double)kSwitchAdvantageKm;
  const bool acceptable = advantage && !now.borderNear;

  if (!acceptable) {
    pendingCity_ = -1;
    if (out) *out = cur_;
    return false;
  }
  if (pendingCity_ != now.city) {
    pendingCity_ = now.city;
    pendingSince_ = nowMs;
    if (out) *out = cur_;
    return false;
  }
  if ((uint32_t)(nowMs - pendingSince_) < kSwitchHoldMs) {
    if (out) *out = cur_;
    return false;
  }

  cur_ = now;
  pendingCity_ = -1;
  pendingSince_ = 0;
  if (out) *out = cur_;
  return true;
}

}  // namespace region
