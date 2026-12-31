#include "station_classify.h"

#include <stdio.h>
#include <string.h>

#include "admin_tables.inc"
#include "region.h"

namespace scl {
namespace {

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

bool has_cjk(const char* s) {
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
    if (*p >= 0xE0) return true;
  }
  return false;
}

/* 别名表按地级分桶, 首次使用时建立 (104 条, 一次性) */
constexpr int kAliasTotal = kCityAliasesNum + kDistrictAliasesNum;
uint16_t    s_aliasStart[kAdminCityNum + 1];
const char* s_aliasList[kAliasTotal];
bool        s_aliasReady = false;

void build_alias_index() {
  if (s_aliasReady) return;
  uint16_t count[kAdminCityNum];
  for (int i = 0; i < kAdminCityNum; ++i) count[i] = 0;
  for (int i = 0; i < kCityAliasesNum; ++i) {
    const int c = (int)kCityAliases[i].idx;
    if (c >= 0 && c < kAdminCityNum) ++count[c];
  }
  for (int i = 0; i < kDistrictAliasesNum; ++i) {
    const int c = (int)kDistrictAliases[i].idx;
    if (c >= 0 && c < kAdminCityNum) ++count[c];
  }
  uint16_t acc = 0;
  for (int i = 0; i < kAdminCityNum; ++i) {
    s_aliasStart[i] = acc;
    acc = (uint16_t)(acc + count[i]);
    count[i] = 0;
  }
  s_aliasStart[kAdminCityNum] = acc;
  for (int i = 0; i < kCityAliasesNum; ++i) {
    const int c = (int)kCityAliases[i].idx;
    if (c < 0 || c >= kAdminCityNum) continue;
    s_aliasList[s_aliasStart[c] + count[c]++] = kCityAliases[i].alias;
  }
  for (int i = 0; i < kDistrictAliasesNum; ++i) {
    const int c = (int)kDistrictAliases[i].idx;
    if (c < 0 || c >= kAdminCityNum) continue;
    s_aliasList[s_aliasStart[c] + count[c]++] = kDistrictAliases[i].alias;
  }
  s_aliasReady = true;
}

bool alias_matches(const char* name, const char* alias) {
  if (!alias || !*alias) return false;
  if (has_cjk(alias)) return strstr(name, alias) != nullptr;
  return latin_word(name, alias);
}

bool ends_with_ci(const char* s, size_t len, const char* suffix, size_t slen) {
  if (slen > len) return false;
  for (size_t i = 0; i < slen; ++i) {
    char a = s[len - slen + i];
    char b = suffix[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    if (a != b) return false;
  }
  return true;
}

bool contains(const char* s, const char* needle) {
  return needle && *needle && strstr(s, needle) != nullptr;
}

}  // namespace

size_t normalize_name(const char* in, char* out, size_t cap) {
  if (!out || cap == 0) return 0;
  out[0] = 0;
  if (!in) return 0;
  size_t len = strlen(in);
  while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\t')) --len;
  size_t start = 0;
  while (start < len && (in[start] == ' ' || in[start] == '\t')) ++start;
  for (;;) {
    if (ends_with_ci(in + start, len - start, "(hls)", 5)) len -= 5;
    else if (ends_with_ci(in + start, len - start, "\xEF\xBC\x88hls\xEF\xBC\x89", 9)) len -= 9;  /* （HLS） */
    else if (ends_with_ci(in + start, len - start, "[hls]", 5)) len -= 5;
    else if (ends_with_ci(in + start, len - start, " hls", 4)) len -= 4;
    else if (ends_with_ci(in + start, len - start, "-hls", 4)) len -= 4;
    else if (ends_with_ci(in + start, len - start, "_hls", 4)) len -= 4;
    else break;
    while (len > start && (in[len - 1] == ' ' || in[len - 1] == '\t')) --len;
    if (len <= start) break;
  }
  size_t n = len - start;
  if (n >= cap) n = cap - 1;
  memcpy(out, in + start, n);
  out[n] = 0;
  return n;
}

uint32_t name_hash(const char* name) {
  char buf[96];
  normalize_name(name, buf, sizeof(buf));
  uint32_t h = 2166136261u;
  for (const unsigned char* p = (const unsigned char*)buf; *p; ++p) {
    unsigned char c = *p;
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
    h ^= c;
    h *= 16777619u;
  }
  return h;
}

/* 去掉开头的中央台前缀, 返回新的起点 */
const char* strip_prefix(const char* s) {
  static const char* kPrefix[] = {"CNR-", "CNR ", "CNR", "CRI-", "CRI", "BRTV", "BTV", "RTHK"};
  for (;;) {
    bool hit = false;
    for (size_t i = 0; i < sizeof(kPrefix) / sizeof(kPrefix[0]); ++i) {
      const size_t n = strlen(kPrefix[i]);
      if (strncmp(s, kPrefix[i], n) != 0) continue;
      const char* r = s + n;
      /* CNR-15 / CNR 15 这种带编号的要把编号一起吃掉 */
      if (kPrefix[i][n - 1] == '-' || kPrefix[i][n - 1] == ' ') {
        while (*r >= '0' && *r <= '9') ++r;
      }
      while (*r == ' ' || *r == '\t') ++r;
      s = r;
      hit = true;
      break;
    }
    if (!hit) return s;
  }
}

/* 去掉结尾的清晰度/编码后缀 */
void strip_suffix(char* s) {
  static const char* kSuffix[] = {"\xE9\xAB\x98\xE6\xB8\x85",              /* 高清 */
                                  "\xE6\xA0\x87\xE6\xB8\x85",              /* 标清 */
                                  "\xE9\xAB\x98\xE6\xB8\x85\xE7\x89\x88",/* 高清版 */
                                  "(AAC)", "\xEF\xBC\x88" "AAC" "\xEF\xBC\x89",
                                  "(HLS)", "\xEF\xBC\x88" "HLS" "\xEF\xBC\x89"};
  for (;;) {
    const size_t len = strlen(s);
    bool hit = false;
    for (size_t i = 0; i < sizeof(kSuffix) / sizeof(kSuffix[0]); ++i) {
      const size_t n = strlen(kSuffix[i]);
      if (len < n) continue;
      if (memcmp(s + len - n, kSuffix[i], n) != 0) continue;
      size_t cut = len - n;
      while (cut > 0 && (s[cut - 1] == ' ' || s[cut - 1] == '\t')) --cut;
      s[cut] = 0;
      hit = true;
      break;
    }
    if (!hit) return;
  }
}

uint32_t core_name_hash(const char* name) {
  char buf[128];
  normalize_name(name, buf, sizeof(buf));
  const char* p = strip_prefix(buf);
  char core[128];
  size_t n = strlen(p);
  if (n >= sizeof(core)) n = sizeof(core) - 1;
  memcpy(core, p, n);
  core[n] = 0;
  strip_suffix(core);
  /* 折叠内部空白 */
  char out[128];
  size_t j = 0;
  bool sp = false;
  for (const char* q = core; *q && j + 1 < sizeof(out); ++q) {
    if (*q == ' ' || *q == '\t') { if (sp) continue; sp = true; out[j++] = ' '; continue; }
    sp = false;
    out[j++] = *q;
  }
  while (j > 0 && out[j - 1] == ' ') --j;
  out[j] = 0;
  uint32_t h = 2166136261u;
  for (const unsigned char* q = (const unsigned char*)out; *q; ++q) {
    unsigned char c = *q;
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
    h ^= c;
    h *= 16777619u;
  }
  return h;
}

bool has_central_marker(const char* name) {
  if (!name) return false;
  return contains(name, "CNR") || contains(name, "CRI") ||
         contains(name, "中国之声") || contains(name, "中国国际") ||
         contains(name, "中央") || contains(name, "央广") ||
         contains(name, "中国交通广播") || contains(name, "CCTV") ||
         contains(name, "CGTN") || contains(name, "CETV") ||
         contains(name, "新华社") || contains(name, "国际新闻");
}

bool name_has_prov(const char* name, int prov) {
  if (!name || prov < 0 || prov >= kAdminProvNum) return false;
  if (contains(name, kAdminProvs[prov].shortcn)) return true;
  if (contains(name, kAdminProvs[prov].full)) return true;
  for (int i = 0; i < kProvAliasesNum; ++i) {
    if ((int)kProvAliases[i].idx != prov) continue;
    if (alias_matches(name, kProvAliases[i].alias)) return true;
  }
  return false;
}

bool name_has_city(const char* name, int city) {
  if (!name || city < 0 || city >= kAdminCityNum) return false;
  if (contains(name, kAdminCities[city].cn)) return true;
  if (latin_word(name, kAdminCities[city].en)) return true;
  build_alias_index();
  for (uint16_t i = s_aliasStart[city]; i < s_aliasStart[city + 1]; ++i) {
    if (alias_matches(name, s_aliasList[i])) return true;
  }
  return false;
}

int find_city_in_name(const char* name, int prov) {
  if (!name || prov < 0 || prov >= kAdminProvNum) return -1;
  const char* provShort = kAdminProvs[prov].shortcn;
  int best = -1;
  size_t bestLen = 0;
  for (int c = 0; c < kAdminCityNum; ++c) {
    if ((int)kAdminCities[c].prov != prov) continue;
    const char* cn = kAdminCities[c].cn;
    /*
     * 与省同名的地级 (吉林市): 光看「吉林」两个字无法区分省台和市台,
     * 必须带「市」字才算命中这个地级, 否则「吉林交通广播」会被误判成吉林市的台。
     * (实测: 不加这一条时吉林省的省级台会全部掉进市级, 省级台数变成 0。)
     */
    if (*cn && strcmp(cn, provShort) == 0) {
      char buf[64];
      snprintf(buf, sizeof(buf), "%s市", cn);
      if (!contains(name, buf)) continue;
    }
    if (!name_has_city(name, c)) continue;
    const size_t len = strlen(cn);
    /* 中文名更长的优先 (海南州 > 海南); 中文名取不到时按拼音命中也算 */
    if (best < 0 || len > bestLen) { best = c; bestLen = len; }
  }
  return best;
}

bool is_province_station(const char* name, int prov) {
  if (!name || prov < 0 || prov >= kAdminProvNum) return false;
  if (!name_has_prov(name, prov)) return false;
  const char* shortcn = kAdminProvs[prov].shortcn;

  /* 直辖市 / 特别行政区: 省 = 市, 不做「省+市」排除 */
  int cityNum = 0;
  int sameNameCity = -1;
  for (int c = 0; c < kAdminCityNum; ++c) {
    if ((int)kAdminCities[c].prov != prov) continue;
    ++cityNum;
    if (strcmp(kAdminCities[c].cn, shortcn) == 0) sameNameCity = c;
  }
  if (cityNum == 1 && sameNameCity >= 0) return true;

  /* 「省+市」后缀形式 (吉林市音乐广播) */
  if (sameNameCity >= 0 && cityNum > 1) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s市", shortcn);
    if (contains(name, buf)) return false;
  }
  /* 「省简称+本省其它城市名」形式 (河北石家庄...) */
  for (int c = 0; c < kAdminCityNum; ++c) {
    if ((int)kAdminCities[c].prov != prov) continue;
    const char* cn = kAdminCities[c].cn;
    if (!*cn || strcmp(cn, shortcn) == 0) continue;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s%s", shortcn, cn);
    if (contains(name, buf)) return false;
  }
  /* 台名里含本省任一城市名 -> 城市台, 不是省台 */
  if (find_city_in_name(name, prov) >= 0) return false;
  return true;
}

Result classify(const char* rawName, int stateProv) {
  Result r;
  char nm[128];
  normalize_name(rawName, nm, sizeof(nm));
  if (!nm[0]) {
    r.flags |= kFlagEmptyName;
    r.level = kLevelUnknown;
    return r;
  }
  if (contains(nm, "伴音") || contains(nm, "卫视") || contains(nm, "电视台") ||
      contains(nm, "购物") || contains(nm, "央视") || contains(nm, "CCTV") ||
      contains(nm, "CETV") || contains(nm, "CGTN") || contains(nm, "CHTV")) {
    r.flags |= kFlagTvAudio;
  } else if (contains(nm, "TV") && !contains(nm, "Radio") && !contains(nm, "广播") &&
             !contains(nm, "电台") && !contains(nm, "之声") && !contains(nm, "FM") &&
             !contains(nm, "AM") && !contains(nm, "频率")) {
    /* 「BRTV京津冀之声」这类带 TV 字样但实际是广播的台不能误判 */
    r.flags |= kFlagTvAudio;
  }
  if (contains(nm, "停播") || contains(nm, "已停播")) r.flags |= kFlagStopped;

  /* 1) 中央台 */
  const bool central = has_central_marker(nm);
  const int provInName = region::prov_by_name(nm);
  if (central) {
    if (provInName < 0) {
      r.level = kLevelNational;
      return r;
    }
    /* 中央台落地频率 (CNR-15 中国交通广播河北): 归到该省, 不算全国级 */
    r.flags |= kFlagCentralLocal;
    if (stateProv >= 0 && stateProv != provInName) r.flags |= kFlagStateMismatch;
    r.level = kLevelProvince;
    r.prov = provInName;
    return r;
  }

  /* 2) state 已知 */
  if (stateProv >= 0) {
    if (name_has_prov(nm, stateProv) && is_province_station(nm, stateProv)) {
      r.level = kLevelProvince;
      r.prov = stateProv;
      return r;
    }
    const int c = find_city_in_name(nm, stateProv);
    if (c >= 0) {
      r.level = kLevelCity;
      r.prov = stateProv;
      r.city = c;
      if (!has_cjk(nm)) r.flags |= kFlagPinyinName;
      return r;
    }
    /*
     * 台名里的省与 state 冲突。实测 Radio Browser 的 state 有 7 条是填错的
     * (新疆汉语新闻广播 / 江苏交通广播网 / 河南卫视伴音 / 重庆卫视伴音 的 state
     *  分别被填成 Beijing Shi / Shanghai Shi), 而台名与播放地址都指向另一个省,
     * 所以这种情况以台名为准, 并打 kFlagStateMismatch 供日志核对。
     * 注意顺序: 先查 stateProv 自己的省/市, 这样「海南州广播」(state=青海) 不会被
     * 台名里的「海南」带到海南省。
     */
    if (provInName >= 0 && provInName != stateProv) {
      r.flags |= kFlagStateMismatch;
      if (is_province_station(nm, provInName)) {
        r.level = kLevelProvince;
        r.prov = provInName;
        return r;
      }
      const int c2 = find_city_in_name(nm, provInName);
      if (c2 >= 0) {
        r.level = kLevelCity;
        r.prov = provInName;
        r.city = c2;
        if (!has_cjk(nm)) r.flags |= kFlagPinyinName;
        return r;
      }
      r.level = kLevelRegion;
      r.prov = provInName;
      return r;
    }
    /*
     * state 命中但台名里的省/市都不属于 state: 全表再找一次城市。
     * 实测这条救回 3 条 state 填错的台 (大兴安岭综合广播 / 西安新闻广播 /
     * 长春少儿与老年生活广播), 但也会把「东方卫视伴音」「东方购物」这类
     * 上海电视台的频道误判成海南东方市, 所以电视音频一律不做这一步。
     */
    const int c3 = (r.flags & kFlagTvAudio) ? -1 : region::city_by_name(nm);
    if (c3 >= 0 && region::city_prov(c3) != stateProv) {
      r.flags |= kFlagStateMismatch;
      r.level = kLevelCity;
      r.city = c3;
      r.prov = region::city_prov(c3);
      if (!has_cjk(nm)) r.flags |= kFlagPinyinName;
      return r;
    }
    r.level = kLevelRegion;
    r.prov = stateProv;
    return r;
  }

  /* 3) state 为空: 只能靠台名 */
  if (provInName >= 0) {
    if (is_province_station(nm, provInName)) {
      r.level = kLevelProvince;
      r.prov = provInName;
      return r;
    }
    const int c = find_city_in_name(nm, provInName);
    if (c >= 0) {
      r.level = kLevelCity;
      r.prov = provInName;
      r.city = c;
      return r;
    }
    r.level = kLevelRegion;
    r.prov = provInName;
    return r;
  }
  const int c = region::city_by_name(nm);
  if (c >= 0) {
    r.level = kLevelCity;
    r.city = c;
    r.prov = region::city_prov(c);
    if (!has_cjk(nm)) r.flags |= kFlagPinyinName;
    return r;
  }
  r.level = kLevelUnknown;
  return r;
}

}  // namespace scl
