#pragma once

/*
 * 电台区域属性识别 (纯 C++, 不依赖 Arduino, 可在主机上原生编译做模拟坐标测试)
 *
 * 判定链 (不是单一正则):
 *   台名关键词 (中文省/市名 + 拼音整词)  +  目录返回的 state 字段  +  城市别名表
 *   -> region_level (全国 / 省 / 市 / 区域) + province + city
 *
 * 硬性口径:
 *   - 省级台只靠 province 匹配, 不看发射台距离;
 *   - 全国级台单条记录, 不在每个省重复录入;
 *   - 没有可靠覆盖数据就不假设覆盖范围 (由调用方按 coverageKind 处理);
 *   - 台名匹配到多个候选时取最长匹配, 避免「海南」误命中「海南州」这类短名。
 */

#include <stddef.h>
#include <stdint.h>

namespace scl {

enum Level : uint8_t {
  kLevelNational = 0,   /* 中央广播电视总台 / CRI 等, 不受省市限制 */
  kLevelProvince = 1,   /* 省/自治区/直辖市/特别行政区级 */
  kLevelCity     = 2,   /* 地级市 (含省直辖县级行政区) */
  kLevelRegion   = 3,   /* 属地明确 (state 命中) 但认不出城市 -> 本省其它/周边 */
  kLevelUnknown  = 4,   /* 无法归属 (纯网络台等) */
};

enum Flags : uint8_t {
  kFlagNone           = 0,
  kFlagTvAudio        = 1 << 0,   /* 电视伴音 / 电视台音频, 不是广播电台 */
  kFlagEmptyName      = 1 << 1,   /* 台名为空或纯空白 */
  kFlagStopped        = 1 << 2,   /* 台名自带「停播」等字样 (lastcheckok 不等于真在播) */
  kFlagPinyinName     = 1 << 3,   /* 靠拼音/英文别名匹配上的 */
  kFlagStateMismatch  = 1 << 4,   /* 台名里的省 与 目录 state 字段不一致 */
  kFlagCentralLocal   = 1 << 5,   /* 中央台落地频率 (如 CNR-15 中国交通广播河北) */
};

struct Result {
  uint8_t level = kLevelUnknown;
  int     prov = -1;
  int     city = -1;
  uint8_t flags = kFlagNone;
};

/* 台名规范化: 去 (HLS)/（HLS）/[HLS]/ HLS/-HLS/_HLS 尾缀 + trim。返回写入长度。 */
size_t normalize_name(const char* in, char* out, size_t cap);

/* 规范化台名的 FNV-1a(小写) 哈希 */
uint32_t name_hash(const char* name);

/*
 * 核心台名哈希 —— 去重主键。
 * 在 normalize_name 的基础上再去掉:
 *   - 中央台前缀 (CNR / CNR-n / CRI / BRTV / BTV / RTHK)
 *   - 清晰度后缀 (高清 / 标清 / (AAC) / 高清版)
 * 这样「CNR-1 中国之声」与「中国之声」、「BRTV北京音乐广播」与「北京音乐广播」、
 * 「河北交通广播 高清」与「河北交通广播」会被认成同一台。
 */
uint32_t core_name_hash(const char* name);

/* 台名里是否含中央台标识 (CNR / CRI / 中国之声 / 中国国际 ...) */
bool has_central_marker(const char* name);
/* 台名是否为全国级台 (中央台标识且不带省名) */
bool is_national_name(const char* name);

/* 台名是否含指定省 (简称 / 全称 / 旧式拼音别名) */
bool name_has_prov(const char* name, int prov);
/* 台名是否含指定地级 (中文名 / 拼音整词 / 旧式拼音别名 / 区县别名) */
bool name_has_city(const char* name, int city);
/* 在指定省内找台名里的地级, 找不到 -1。多个候选取最长中文名。 */
int  find_city_in_name(const char* name, int prov);
/* 台名是否符合「真省级台」命名 (排除「省+市」「省+市名」等城市台写法) */
bool is_province_station(const char* name, int prov);

/* 组合判定。stateProv 为目录返回的 state 字段映射出的省索引, 没有则传 -1。 */
Result classify(const char* rawName, int stateProv);

}  // namespace scl
