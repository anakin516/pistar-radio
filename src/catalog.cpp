#include "catalog.h"

#include <algorithm>

#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "diag.h"
#include "http_stream.h"
#include "log.h"
#include "prov_mirror.h"
#include "radio_config.h"
#include "station_builtin.h"
#include "station_db_io.h"
#include "store.h"
#include "wifi_radio.h"

#include <math.h>

namespace {

/*
 * V1.0.35: ArduinoJson 内存池搬到 PSRAM。
 *   实测 (V1.0.33): 开机拉电台目录时内部堆最低只剩 3,460 B (V1.0.32 是 32,740 B),
 *   峰值来自两份都在内部 RAM 的大块: "Arduino String 正文 (最高 120KB)" + "ArduinoJson 内存池"。
 *   现在正文与 JSON 池都放 PSRAM, 内部堆不再出现这个尖峰。
 *   注意: reallocate 只给新大小, 所以分配器自己记旧块大小 (头部 4/8 字节)。
 */
class PsramAllocator : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override {
    size_t* h = (size_t*)heap_caps_malloc(size + sizeof(size_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h) h = (size_t*)heap_caps_malloc(size + sizeof(size_t), MALLOC_CAP_8BIT);  /* PSRAM 不够时兜底内部 RAM */
    if (!h) return nullptr;
    *h = size;
    return (void*)(h + 1);
  }
  void deallocate(void* ptr) override {
    if (!ptr) return;
    heap_caps_free((size_t*)ptr - 1);
  }
  void* reallocate(void* ptr, size_t newSize) override {
    if (!ptr) return allocate(newSize);
    size_t* h = (size_t*)ptr - 1;
    size_t oldSize = *h;
    void* np = allocate(newSize);
    if (!np) return nullptr;
    memcpy(np, ptr, oldSize < newSize ? oldSize : newSize);
    deallocate(ptr);
    return np;
  }
};

PsramAllocator g_jsonAlloc;
int g_parseFail = 0;

struct CityDef { const char* cn; const char* en; const char* prov; };

/*
 * 城市表。V1.0.10 用所属省份简称 (prov) 对应省份表, 检索时用省份的英文 state。
 * 自动定位 (索引 0) 占位, 其余为可选城市。
 */
const CityDef kCities[] = {
  { "自动定位", "", "", },
  { "北京",     "Beijing",   "北京" },
  { "上海",     "Shanghai",  "上海" },
  { "广州",     "Guangzhou", "广东" },
  { "深圳",     "Shenzhen",  "广东" },
  { "成都",     "Chengdu",   "四川" },
  { "杭州",     "Hangzhou",  "浙江" },
  { "长沙",     "Changsha",  "湖南" },
  { "武汉",     "Wuhan",     "湖北" },
  { "西安",     "Xian",      "陕西" },
  { "南京",     "Nanjing",   "江苏" },
  { "重庆",     "Chongqing", "重庆" },
  { "天津",     "Tianjin",   "天津" },
  { "苏州",     "Suzhou",    "江苏" },
  { "青岛",     "Qingdao",   "山东" },
  { "厦门",     "Xiamen",    "福建" },
  { "哈尔滨",   "Harbin",    "黑龙江" },
  { "济南",     "Jinan",     "山东" },
  { "郑州",     "Zhengzhou", "河南" },
  { "昆明",     "Kunming",   "云南" },
  { "福州",     "Fuzhou",    "福建" },
  /* V1.0.12: 补齐其余省份/自治区/港澳台的省会与主要城市 (只追加在末尾, 旧索引不变) */
  { "石家庄",   "Shijiazhuang", "河北" },
  { "太原",     "Taiyuan",   "山西" },
  { "呼和浩特", "Hohhot",    "内蒙古" },
  { "沈阳",     "Shenyang",  "辽宁" },
  { "大连",     "Dalian",    "辽宁" },
  { "长春",     "Changchun", "吉林" },
  { "合肥",     "Hefei",     "安徽" },
  { "南昌",     "Nanchang",  "江西" },
  { "南宁",     "Nanning",   "广西" },
  { "桂林",     "Guilin",    "广西" },
  { "海口",     "Haikou",    "海南" },
  { "三亚",     "Sanya",     "海南" },
  { "贵阳",     "Guiyang",   "贵州" },
  { "遵义",     "Zunyi",     "贵州" },
  { "拉萨",     "Lhasa",     "西藏" },
  { "兰州",     "Lanzhou",   "甘肃" },
  { "西宁",     "Xining",    "青海" },
  { "银川",     "Yinchuan",  "宁夏" },
  { "乌鲁木齐", "Urumqi",    "新疆" },
  { "台北",     "Taipei",    "台湾" },
  { "高雄",     "Kaohsiung", "台湾" },
  { "香港",     "Hong Kong", "香港" },
  { "澳门",     "Macau",     "澳门" },
  { "宁波",     "Ningbo",    "浙江" },
  { "洛阳",     "Luoyang",   "河南" },
  { "无锡",     "Wuxi",      "江苏" },
  /* V1.0.13: 每省再补 1~5 个主要城市 (34 省每省 >=3 个, 直辖市/港澳除外);
   * 仍只追加在末尾, 旧索引不变; 城市总数 98, 索引 1..98 < 100 (省份编码起点)。 */
  { "唐山",     "Tangshan",  "河北" },
  { "保定",     "Baoding",   "河北" },
  { "廊坊",     "Langfang",  "河北" },
  { "邯郸",     "Handan",    "河北" },
  { "秦皇岛",   "Qinhuangdao", "河北" },
  { "大同",     "Datong",    "山西" },
  { "长治",     "Changzhi",  "山西" },
  { "临汾",     "Linfen",    "山西" },
  { "运城",     "Yuncheng",  "山西" },
  { "包头",     "Baotou",    "内蒙古" },
  { "鄂尔多斯", "Ordos",     "内蒙古" },
  { "鞍山",     "Anshan",    "辽宁" },
  { "吉林",     "Jilin",     "吉林" },
  { "延吉",     "Yanji",     "吉林" },
  { "齐齐哈尔", "Qiqihar",   "黑龙江" },
  { "大庆",     "Daqing",    "黑龙江" },
  { "常州",     "Changzhou", "江苏" },
  { "温州",     "Wenzhou",   "浙江" },
  { "芜湖",     "Wuhu",      "安徽" },
  { "蚌埠",     "Bengbu",    "安徽" },
  { "泉州",     "Quanzhou",  "福建" },
  { "赣州",     "Ganzhou",   "江西" },
  { "九江",     "Jiujiang",  "江西" },
  { "烟台",     "Yantai",    "山东" },
  { "南阳",     "Nanyang",   "河南" },
  { "宜昌",     "Yichang",   "湖北" },
  { "襄阳",     "Xiangyang", "湖北" },
  { "株洲",     "Zhuzhou",   "湖南" },
  { "岳阳",     "Yueyang",   "湖南" },
  { "珠海",     "Zhuhai",    "广东" },
  { "佛山",     "Foshan",    "广东" },
  { "东莞",     "Dongguan",  "广东" },
  { "柳州",     "Liuzhou",   "广西" },
  { "儋州",     "Danzhou",   "海南" },
  { "绵阳",     "Mianyang",  "四川" },
  { "乐山",     "Leshan",    "四川" },
  { "六盘水",   "Liupanshui", "贵州" },
  { "大理",     "Dali",      "云南" },
  { "丽江",     "Lijiang",   "云南" },
  { "日喀则",   "Shigatse",  "西藏" },
  { "林芝",     "Nyingchi",  "西藏" },
  { "咸阳",     "Xianyang",  "陕西" },
  { "宝鸡",     "Baoji",     "陕西" },
  { "天水",     "Tianshui",  "甘肃" },
  { "酒泉",     "Jiuquan",   "甘肃" },
  { "海东",     "Haidong",   "青海" },
  { "格尔木",   "Golmud",    "青海" },
  { "石嘴山",   "Shizuishan", "宁夏" },
  { "吴忠",     "Wuzhong",   "宁夏" },
  { "喀什",     "Kashgar",   "新疆" },
  { "伊宁",     "Yining",    "新疆" },
  { "台中",     "Taichung",  "台湾" },
  /* V1.0.13 补充 (按实机 audit: 河北/山西 state 检索常见城市) */
  { "邢台",     "Xingtai",   "河北" },
  { "衡水",     "Hengshui",  "河北" },
  { "晋中",     "Jinzhong",  "山西" },
  /* V1.0.13 第三批 (终端省级审计建议: 补区县级/主要城市, 索引 102..125) */
  { "鹿泉",     "Luquan",    "河北" },
  { "高阳",     "Gaoyang",   "河北" },
  { "成安",     "Chengan",   "河北" },
  { "信都",     "Xindu",     "河北" },
  { "义乌",     "Yiwu",      "浙江" },
  { "北仑",     "Beilun",    "浙江" },
  { "济宁",     "Jining",    "山东" },
  { "安丘",     "Anqiu",     "山东" },
  { "十堰",     "Shiyan",    "湖北" },
  { "汉川",     "Hanchuan",  "湖北" },
  { "黄石",     "Huangshi",  "湖北" },
  { "阜阳",     "Fuyang",    "安徽" },
  { "昆山",     "Kunshan",   "江苏" },
  { "德宏",     "Dehong",    "云南" },
  { "凯里",     "Kaili",     "贵州" },
  { "兴义",     "Xingyi",    "贵州" },
  { "肃州",     "Jiuquan",   "甘肃" },
  { "张掖",     "Zhangye",   "甘肃" },
  { "牡丹江",   "Mudanjiang","黑龙江" },
  { "大足",     "Dazu",      "重庆" },
  { "北碚",     "Beibei",    "重庆" },
  { "巴南",     "Banan",     "重庆" },
  { "綦江",     "Qijiang",   "重庆" },
  { "渭南",     "Weinan",    "陕西" },
};
#include "city_coords.inc"
const int kCityNum = (int)(sizeof(kCities) / sizeof(kCities[0]));

/* 34 个省级行政区: 标准全称 + 简称(检索词) + Radio Browser 英文 state */
struct ProvDef { const char* name; const char* shortcn; const char* state; };
const ProvDef kProvs[] = {
  { "北京市",           "北京",   "Beijing Shi" },
  { "天津市",           "天津",   "Tianjin Shi" },
  { "河北省",           "河北",   "Hebei Sheng" },
  { "山西省",           "山西",   "Shanxi Sheng" },
  { "内蒙古自治区",     "内蒙古", "Nei Mongol Zizhiqu" },
  { "辽宁省",           "辽宁",   "Liaoning Sheng" },
  { "吉林省",           "吉林",   "Jilin Sheng" },
  { "黑龙江省",         "黑龙江", "Heilongjiang Sheng" },
  { "上海市",           "上海",   "Shanghai Shi" },
  { "江苏省",           "江苏",   "Jiangsu Sheng" },
  { "浙江省",           "浙江",   "Zhejiang Sheng" },
  { "安徽省",           "安徽",   "Anhui Sheng" },
  { "福建省",           "福建",   "Fujian Sheng" },
  { "江西省",           "江西",   "Jiangxi Sheng" },
  { "山东省",           "山东",   "Shandong Sheng" },
  { "河南省",           "河南",   "Henan Sheng" },
  { "湖北省",           "湖北",   "Hubei Sheng" },
  { "湖南省",           "湖南",   "Hunan Sheng" },
  { "广东省",           "广东",   "Guangdong Sheng" },
  { "广西壮族自治区",   "广西",   "Guangxi Zhuangzu Zizhiqu" },
  { "海南省",           "海南",   "Hainan Sheng" },
  { "重庆市",           "重庆",   "Chongqing Shi" },
  { "四川省",           "四川",   "Sichuan Sheng" },
  { "贵州省",           "贵州",   "Guizhou Sheng" },
  { "云南省",           "云南",   "Yunnan Sheng" },
  { "西藏自治区",       "西藏",   "Xizang Zizhiqu" },
  { "陕西省",           "陕西",   "Shaanxi Sheng" },
  { "甘肃省",           "甘肃",   "Gansu Sheng" },
  { "青海省",           "青海",   "Qinghai Sheng" },
  { "宁夏回族自治区",   "宁夏",   "Ningxia Huizu Zizhiqu" },
  { "新疆维吾尔自治区", "新疆",   "Xinjiang Uygur Zizhiqu" },
  { "台湾省",           "台湾",   "Taiwan" },
  { "香港特别行政区",   "香港",   "Hong Kong SAR" },
  { "澳门特别行政区",   "澳门",   "Macau SAR" },
};
const int kProvNum = (int)(sizeof(kProvs) / sizeof(kProvs[0]));


/* 兜底电台 / 内置国家级广播: 表在 station_builtin.h (纯 C++, 主机测试台也要用)。
 * 这里只做别名, 内容和顺序与抽出前完全一致。 */
using FallbackDef = sbuiltin::Entry;
constexpr const FallbackDef (&kFallback)[sbuiltin::kFallbackNum] = sbuiltin::kFallback;
constexpr const FallbackDef (&kNationalBuiltin)[sbuiltin::kNationalNum] = sbuiltin::kNational;
constexpr int kNationalBuiltinNum = sbuiltin::kNationalNum;

String url_encode(const String& in) {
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
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
      out += buf;
    }
  }
  return out;
}

/*
 * V1.0.15: 同台 MP3/HLS 合并辅助
 * 台名去尾缀: "（HLS）"(UTF-8 9 字节) / "(HLS)" / "[HLS]" / " HLS" / "-HLS" / "_HLS"
 * 例: "上海交通广播 FM105.7" + "上海交通广播 FM105.7（HLS）" -> 同一条 station
 */
String normalize_station_name(const String& in) {
  String s = in;
  s.trim();
  for (;;) {
    String low = s;
    low.toLowerCase();
    int cut = -1;
    if (low.endsWith("(hls)")) cut = 5;
    else if (low.endsWith("（hls）")) cut = 9;
    else if (low.endsWith("[hls]")) cut = 5;
    else if (low.endsWith(" hls")) cut = 4;
    else if (low.endsWith("-hls")) cut = 4;
    else if (low.endsWith("_hls")) cut = 4;
    if (cut < 0 || s.length() <= (unsigned)cut) break;
    s = s.substring(0, s.length() - cut);
    s.trim();
  }
  return s;
}

String station_key(const String& name) {
  String k = normalize_station_name(name);
  k.toLowerCase();
  return k;
}

/* 两条记录是否同一台: 共享 MP3 地址 / 共享 HLS 地址 / 规范化台名相同 */
bool same_station(const RadioStation& a, const RadioStation& b) {
  if (a.url.length() && a.url == b.url) return true;
  if (a.hlsUrl.length() && a.hlsUrl == b.hlsUrl) return true;
  String ka = station_key(a.name);
  return ka.length() && ka == station_key(b.name);
}

/* 同台字段合并: MP3 进 url, HLS 进 hlsUrl, 票数取大 */
void merge_station(RadioStation& dst, const RadioStation& src) {
  if (!dst.url.length() && src.url.length()) dst.url = src.url;
  if (!dst.hlsUrl.length() && src.hlsUrl.length()) dst.hlsUrl = src.hlsUrl;
  if (src.votes > dst.votes) dst.votes = src.votes;
}

/* 显示名刷新: 去尾缀; 纯 HLS 台标注 "(HLS)" */
void refresh_station_name(RadioStation& st) {
  String disp = normalize_station_name(st.name);
  if (!disp.length()) disp = st.name;
#if CONFIG_RADIO_HLS
  if (st.hlsUrl.length() && !st.url.length()) disp += "(HLS)";
#endif
  st.name = disp;
  st.freq = catalog::parse_frequency(st.name.c_str());
}

/* 固定基础查询串: 中国、隐藏失效、按点击量排序、多留几条供合并去重
 * V1.0.15: 去掉 codec=MP3 过滤 (HLS 省台/城市台也能检索到, parse_stations 再分 MP3/HLS);
 *  默认 limit 提到 20, 给同台 MP3+HLS 合并留余量 */
String catalog_base_query(int limit = RADIO_MAX_STATIONS + 8) {
  return String("?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=") +
         String(limit);
}

/* 合并去重 (同台 MP3/HLS 合并), 最多 RADIO_MAX_STATIONS 条 */
void merge_unique(std::vector<RadioStation>& dst, const std::vector<RadioStation>& src) {
  for (size_t i = 0; i < src.size(); ++i) {
    if ((int)dst.size() >= RADIO_MAX_STATIONS) break;
    bool dup = false;
    for (size_t j = 0; j < dst.size(); ++j) {
      if (same_station(dst[j], src[i])) {
        merge_station(dst[j], src[i]);
        refresh_station_name(dst[j]);
        dup = true;
        break;
      }
    }
    if (!dup) dst.push_back(src[i]);
  }
}

/*
 * HTTP(S) GET, 返回响应正文; 失败返回空串。
 * 必须走 http::Stream: Radio Browser 的 JSON 接口是 chunked 的,
 * 直接读原始字节会读到 "1a3\r\n" 这种分帧行, JSON 直接解析失败。
 */
const size_t kCatBodyCap = 120000;

char* http_get(const String& url, int timeoutMs, size_t cap, size_t* outLen) {
  static http::Stream st;      // 静态: TLS 上下文别放栈上
  diag::set_step(diag::STEP_STREAM);
  if (outLen) *outLen = 0;
  if (!st.open(url, timeoutMs)) {
    LOG_PRINTF("[NET] 请求失败 %s (%s)\n", url.c_str(), st.error().c_str());
    return nullptr;
  }

  /*
   * V1.0.35: 正文改放 PSRAM (原来 Arduino String 在内部 RAM, 最高 120KB)。
   *   返回的指针由调用方用 heap_caps_free() 释放; 失败返回 nullptr。
   */
  char* body = (char*)heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!body) {
    st.close();
    LOG_PRINTLN("[NET] PSRAM 正文缓冲申请失败");
    return nullptr;
  }
  size_t len = 0;
  uint8_t buf[1024];
  unsigned long overall = millis() + (unsigned long)timeoutMs * 3;
  unsigned long last = millis();
  for (;;) {
    int n = st.read(buf, sizeof(buf));
    if (n < 0) break;
    if (n == 0) {
      if (millis() - last > (unsigned long)timeoutMs) break;   // 空闲超时
      if (millis() > overall) break;
      delay(5);
      continue;
    }
    if (len + (size_t)n > cap) n = (int)(cap - len);
    if (n <= 0) break;
    memcpy(body + len, buf, (size_t)n);
    len += (size_t)n;
    last = millis();
  }
  st.close();
  body[len] = 0;
  if (outLen) *outLen = len;
  return body;
}

/*
 * 读取一段数字并换算成 deciHz (0.1MHz)。
 * 规则与 leo-radio 一致:
 *   "94"   -> 940   (94.0 MHz)
 *   "94.7" -> 947
 *   "971"  -> 971   (97.1 MHz)
 */
long read_decihz(const char* text, size_t* consumed) {
  size_t whole = 0;
  while (text[whole] >= '0' && text[whole] <= '9') ++whole;
  if (whole < 2 || whole > 4) return 0;

  long value = 0;
  for (size_t i = 0; i < whole; ++i) value = value * 10 + (text[i] - '0');

  if (text[whole] == '.' && text[whole + 1] >= '0' && text[whole + 1] <= '9') {
    if (whole > 3 || (text[whole + 2] >= '0' && text[whole + 2] <= '9')) return 0;
    *consumed = whole + 2;
    return value * 10 + (text[whole + 1] - '0');
  }

  *consumed = whole;
  if (whole == 2) return value * 10;
  return value;
}

bool in_band(long decihz) { return decihz >= 870 && decihz <= 1080; }

} // namespace

namespace catalog {

NearestCity nearest_city(float lat, float lon, int current) {
  NearestCity best;
  static bool reported = false;
  constexpr double rad = 0.017453292519943295;
  const double cosLat = cos(lat * rad);
  int valid = 0;
  for (int i = 1; i < kCityNum; ++i) {
    if (i >= int(sizeof(kCityCoords) / sizeof(kCityCoords[0])) ||
        strcmp(kCities[i].cn, kCityCoords[i].cn) ||
        (kCityCoords[i].lat == 0 && kCityCoords[i].lon == 0)) {
      if (!reported) LOG_PRINTF("[GPS] 缺少坐标，跳过 %s\n", kCities[i].cn);
      continue;
    }
    ++valid;
    const auto& c = kCityCoords[i];
    double a = sin((c.lat - lat) * rad / 2), b = sin((c.lon - lon) * rad / 2);
    double h = a*a + cosLat * cos(c.lat * rad) * b*b;
    float km = float(12742.0 * asin(sqrt(fmin(1.0, h))));
    if (i == current) best.currentKm = km;
    if (best.index < 0 || km < best.km) { best.index = i; best.km = km; }
  }
  if (!reported) LOG_PRINTF("[GPS] 城市坐标 %d/%d\n", valid, kCityNum - 1);
  reported = true;
  return best;
}

int city_count() { return kCityNum; }

const char* city_cn(int idx) {
  if (idx < 0 || idx >= kCityNum) return kCities[0].cn;
  return kCities[idx].cn;
}

const char* city_search(int idx) {
  if (idx < 0 || idx >= kCityNum) return kCities[0].en;
  return kCities[idx].en;
}

int province_count() { return kProvNum; }

const char* province_name(int idx) {
  if (idx < 0 || idx >= kProvNum) return "";
  return kProvs[idx].name;
}

const char* province_short(int idx) {
  if (idx < 0 || idx >= kProvNum) return "";
  return kProvs[idx].shortcn;
}

const char* province_state(int idx) {
  if (idx < 0 || idx >= kProvNum) return "";
  return kProvs[idx].state;
}

int province_index_by_name(const String& name) {
  if (!name.length()) return -1;
  for (int i = 0; i < kProvNum; ++i) {
    if (name == kProvs[i].name || name == kProvs[i].shortcn) return i;
  }
  /* 去掉末尾 "省/市" 再比一次 ("广东省" -> "广东") */
  if (name.length() > 3) {
    String head = name.substring(0, name.length() - 3);
    for (int i = 0; i < kProvNum; ++i) {
      if (head == kProvs[i].shortcn || head == kProvs[i].name) return i;
    }
  }
  return -1;
}

int city_province_index(int cityIdx) {
  if (cityIdx <= 0 || cityIdx >= kCityNum) return -1;
  const char* prov = kCities[cityIdx].prov;
  if (!prov || !*prov) return -1;
  for (int i = 0; i < kProvNum; ++i) {
    if (strcmp(kProvs[i].shortcn, prov) == 0) return i;
  }
  return -1;
}

int cities_in_province(int provIdx) {
  if (provIdx < 0 || provIdx >= kProvNum) return 0;
  const char* prov = kProvs[provIdx].shortcn;
  int n = 0;
  for (int i = 1; i < kCityNum; ++i) {
    if (strcmp(kCities[i].prov, prov) == 0) ++n;
  }
  return n;
}

int city_in_province(int provIdx, int nth) {
  if (provIdx < 0 || provIdx >= kProvNum || nth < 0) return -1;
  const char* prov = kProvs[provIdx].shortcn;
  int n = 0;
  for (int i = 1; i < kCityNum; ++i) {
    if (strcmp(kCities[i].prov, prov) == 0) {
      if (n == nth) return i;
      ++n;
    }
  }
  return -1;
}

// 只用于识别台名，不增加 NVS 城市索引。补上 kCities 未列出的地市。
static const CityDef moreCities[] = {
  {"沧州","Cangzhou","河北"}, {"张家口","Zhangjiakou","河北"}, {"承德","Chengde","河北"},
  {"辛集","Xinji","河北"}, {"定州","Dingzhou","河北"}, {"雄安","Xiongan","河北"},
  {"故城","Gucheng","河北"}, {"唐县","Tangxian","河北"}, {"涿州","Zhuozhou","河北"},
};

// 不能仅靠可选城市表去排除同时带有两个城市名的台。补充其它地级市常用中文名。
static const char* otherPrefectures[] = {
  "河南 开封 平顶山 安阳 鹤壁 新乡 焦作 濮阳 许昌 漯河 三门峡 商丘 信阳 周口 驻马店 济源 林州 登封",
  "湖北 鄂州 荆门 孝感 荆州 黄冈 咸宁 随州 恩施 仙桃 潜江 天门 神农架 监利 武穴",
  "广东 韶关 汕头 江门 湛江 茂名 肇庆 惠州 梅州 汕尾 河源 阳江 清远 中山 潮州 揭阳 云浮",
  "广西 梧州 北海 防城港 钦州 贵港 玉林 百色 贺州 河池 来宾 崇左",
  "浙江 嘉兴 湖州 绍兴 金华 衢州 舟山 台州 丽水",
  "福建 莆田 三明 漳州 南平 龙岩 宁德",
  "山东 淄博 枣庄 东营 潍坊 泰安 威海 日照 临沂 德州 聊城 滨州 菏泽",
  "山西 阳泉 晋城 朔州 忻州 吕梁",
  "陕西 铜川 延安 汉中 榆林 安康 商洛",
  "江苏 徐州 南通 连云港 淮安 盐城 扬州 镇江 泰州 宿迁",
  "安徽 淮南 马鞍山 淮北 铜陵 安庆 黄山 滁州 宿州 六安 亳州 池州 宣城",
  "四川 自贡 攀枝花 泸州 德阳 广元 遂宁 内江 南充 眉山 宜宾 广安 达州 雅安 巴中 资阳 阿坝 甘孜 凉山",
  "江西 景德镇 萍乡 新余 鹰潭 吉安 宜春 抚州 上饶",
  "湖南 湘潭 衡阳 邵阳 常德 张家界 益阳 郴州 永州 怀化 娄底 湘西",
  "贵州 安顺 毕节 铜仁 黔西南 黔东南 黔南",
  "云南 曲靖 玉溪 保山 昭通 普洱 临沧 楚雄 红河 文山 西双版纳 怒江 迪庆",
  "辽宁 抚顺 本溪 丹东 锦州 营口 阜新 辽阳 盘锦 铁岭 朝阳 葫芦岛",
  "吉林 四平 辽源 通化 白山 松原 白城 延边",
  "黑龙江 鸡西 鹤岗 双鸭山 伊春 佳木斯 七台河 黑河 绥化 大兴安岭",
  "内蒙古 乌海 赤峰 通辽 呼伦贝尔 巴彦淖尔 乌兰察布 兴安盟 锡林郭勒 阿拉善",
  "甘肃 嘉峪关 金昌 白银 武威 平凉 庆阳 定西 陇南 临夏 甘南",
  "青海 海北 黄南 果洛 玉树 海西",
  "宁夏 固原 中卫",
  "新疆 克拉玛依 吐鲁番 哈密 昌吉 博尔塔拉 巴音郭楞 阿克苏 克孜勒苏 和田 伊犁 塔城 阿勒泰 石河子",
  "西藏 昌都 山南 那曲 阿里",
  "海南 三沙 琼海 文昌 万宁 东方 五指山",
  "台湾 基隆 新北 桃园 新竹 台南 嘉义 宜兰 花莲 台东 苗栗 彰化 屏东 南投 云林",
};

// 英文只匹配完整单词，允许拼音中的空格、连字符和撇号。Xian 不能命中 Xianyang。
static bool latin_city(const char* name, const char* term) {
  if (!term || !*term) return false;
  auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  for (const char* start = name; *start; ++start) {
    if (!letter(*start) || (start != name && letter(start[-1]))) continue;
    const char *p = start, *q = term;
    while (*p && *q) {
      if (*p == ' ' || *p == '-' || *p == '\'') { ++p; continue; }
      if (*q == ' ') { ++q; continue; }
      if (!letter(*p) || (*p | 32) != (*q | 32)) break;
      ++p; ++q;
    }
    if (!*q && !letter(*p)) return true;
  }
  return false;
}

static const char* city_alias(const char* cn) {
  return strcmp(cn, "石家庄") == 0 ? "Shikiachwang" : "";
}

static bool city_in_name(const String& nm, const char* cn, const char* en) {
  return (*cn && nm.indexOf(cn) >= 0) || latin_city(nm.c_str(), en) ||
         latin_city(nm.c_str(), city_alias(cn));
}

static bool province_city_in_name(const String& nm, int pi, const char* except = "") {
  if (pi < 0 || pi >= kProvNum) return false;
  const char* prov = kProvs[pi].shortcn;
  auto match = [&](const CityDef& c) {
    if (strcmp(c.prov, prov) || !strcmp(c.cn, except)) return false;
    if (!strcmp(c.cn, "肃州")) return nm.indexOf(c.cn) >= 0;
    if (!strcmp(c.cn, prov)) return nm.indexOf(String(prov) + "市") >= 0;
    return city_in_name(nm, c.cn, c.en);
  };
  for (int i = 1; i < kCityNum; ++i) if (match(kCities[i])) return true;
  for (const auto& c : moreCities) if (match(c)) return true;
  const size_t n = strlen(prov);
  for (const char* line : otherPrefectures) {
    if (strncmp(line, prov, n) || line[n] != ' ') continue;
    for (const char* p = line+n; p; ) {
      const char* word = ++p;
      p = strchr(word, ' ');
      size_t len = p ? size_t(p-word) : strlen(word);
      char token[32];
      if (len >= sizeof(token)) continue;
      memcpy(token, word, len);
      token[len] = 0;
      if (strcmp(token, except) && nm.indexOf(token) >= 0) return true;
    }
    break;
  }
  return false;
}

/* V1.0.14: 是否真正的「省级台」: 台名含省简称或省全称, 且不是「省简称+市/城市名」的城市台.
 * 典型坑: 吉林市音乐广播/吉林市交通广播 含 "吉林" 但不是省台; 吉林交通广播 才是省台. */
static bool is_province_broadcast_name(const String& nm, int provIdx) {
  if (provIdx < 0 || provIdx >= kProvNum) return false;
  const char* shortcn = kProvs[provIdx].shortcn;
  const char* full = kProvs[provIdx].name;
  bool has = false;
  if (shortcn && *shortcn && nm.indexOf(shortcn) >= 0) has = true;
  if (!has && full && *full && nm.indexOf(full) >= 0) has = true;
  if (!has) return false;
  if (strcmp(shortcn, "重庆") && strcmp(shortcn, "北京") && strcmp(shortcn, "天津") &&
      strcmp(shortcn, "上海") && province_city_in_name(nm, provIdx, shortcn)) return false;

  int nc = cities_in_province(provIdx);
  bool sameNameCity = false;
  for (int c = 0; c < nc; ++c) {
    int ci = city_in_province(provIdx, c);
    if (ci > 0 && strcmp(kCities[ci].cn, shortcn) == 0) { sameNameCity = true; break; }
  }
  /* 只有存在与省同名的城市且省内还有其它城市时才排除「简称+市」(吉林市...);
   * 直辖市 (北京/上海/天津/重庆) 不排除「北京市...」 */
  if (sameNameCity && nc > 1) {
    String cityForm = String(shortcn) + "市";
    if (nm.indexOf(cityForm) >= 0) return false;
  }
  /* 排除「省简称+本省其它城市名」形式 (如 河北石家庄...) */
  for (int c = 0; c < nc; ++c) {
    int ci = city_in_province(provIdx, c);
    if (ci <= 0) continue;
    const char* cn = kCities[ci].cn;
    if (strcmp(cn, shortcn) == 0) continue;
    String combo = String(shortcn) + cn;
    if (nm.indexOf(combo) >= 0) return false;
  }
  return true;
}

/* V1.0.14: 本省市台排序/去重辅助 (城市名开头优先, 正式台名优先) */
static int local_name_score(const String& nm, int provIdx) {
  int score = 0;
  int nc = cities_in_province(provIdx);
  for (int c = 0; c < nc; ++c) {
    int ci = city_in_province(provIdx, c);
    if (ci <= 0) continue;
    if (nm.startsWith(kCities[ci].cn)) { score += 4; break; }
  }
  if (nm.indexOf("人民广播电台") >= 0) score += 3;
  else if (nm.indexOf("广播电台") >= 0 || nm.indexOf("广播电视台") >= 0) score += 2;
  if (nm.indexOf("综合广播") >= 0 || nm.indexOf("新闻") >= 0 || nm.indexOf("交通") >= 0 ||
      nm.indexOf("音乐") >= 0 || nm.indexOf("文艺") >= 0 || nm.indexOf("生活") >= 0) score += 1;
  return score;
}

static void append_unique_url(std::vector<RadioStation>& dst, const RadioStation& st) {
  if ((int)dst.size() >= RADIO_MAX_STATIONS) return;
  for (size_t j = 0; j < dst.size(); ++j) {
    if (same_station(dst[j], st)) {
      merge_station(dst[j], st);
      refresh_station_name(dst[j]);
      return;
    }
  }
  dst.push_back(st);
}

bool is_national_selection(int sel) { return sel == kSelectNational; }

bool is_province_selection(int sel) {
  return sel >= kSelectProvBase && sel < kSelectProvBase + kProvNum;
}

bool is_local_selection(int sel) {
  return sel >= kSelectLocalBase && sel < kSelectLocalBase + kProvNum;
}

int selection_province(int sel) {
  if (is_province_selection(sel)) return sel - kSelectProvBase;
  if (is_local_selection(sel)) return sel - kSelectLocalBase;
  if (sel > 0 && sel < kCityNum) return city_province_index(sel);
  return -1;
}

String selection_label(int sel) {
  if (sel == kSelectNational) return String("国家级广播");
  if (is_province_selection(sel)) return String(province_short(sel - kSelectProvBase));
  if (is_local_selection(sel)) return String(province_short(sel - kSelectLocalBase)) + String("本地台");
  if (sel > 0 && sel < kCityNum) return String(kCities[sel].cn);
  return String("自动定位");
}

static void fill_province_fields(CityQuery& q, const char* provShort) {
  int pi = province_index_by_name(String(provShort ? provShort : ""));
  if (pi >= 0) {
    q.prov = kProvs[pi].shortcn;
    q.state = kProvs[pi].state;
  }
}

CityQuery query_for_city_index(int idx) {
  CityQuery q;
  if (is_province_selection(idx)) {
    int pi = idx - kSelectProvBase;
    q.cn = kProvs[pi].shortcn;
    q.prov = kProvs[pi].shortcn;      /* 同一简称; fetch_city 会跳过重复的省级查询 */
    q.state = kProvs[pi].state;
    return q;
  }
  if (idx <= 0 || idx >= kCityNum) return q;
  q.cn = kCities[idx].cn;
  q.en = kCities[idx].en;
  fill_province_fields(q, kCities[idx].prov);
  return q;
}

CityQuery query_for_city_cn(const String& cityCn) {
  CityQuery q;
  if (cityCn.length() == 0) return q;
  String name = cityCn;
  if (name.endsWith("市") && name.length() > 3) name = name.substring(0, name.length() - 3);
  for (int i = 1; i < kCityNum; ++i) {
    if (cityCn == kCities[i].cn || name == kCities[i].cn) {
      q.cn = kCities[i].cn;
      q.en = kCities[i].en;
      fill_province_fields(q, kCities[i].prov);
      return q;
    }
  }
  /* 不在表里的城市: 至少用中文名在国家目录里试一次 */
  q.cn = name;
  int pi = province_index_by_name(cityCn);
  if (pi >= 0) {
    q.prov = kProvs[pi].shortcn;
    q.state = kProvs[pi].state;
  }
  return q;
}

uint16_t parse_frequency(const char* text) {
  if (!text || !*text) return 0;

  /* 第一轮: 显式 "FM" 前缀 */
  for (const char* p = text; p[0] && p[1]; ++p) {
    if ((p[0] != 'F' && p[0] != 'f') || (p[1] != 'M' && p[1] != 'm')) continue;
    const char* digits = p + 2;
    while (*digits == ' ') ++digits;
    size_t consumed = 0;
    long v = read_decihz(digits, &consumed);
    if (in_band(v)) return (uint16_t)v;
  }

  /* 第二轮: 裸数字 (左邻不能是数字或小数点) */
  for (const char* p = text; *p; ++p) {
    if (*p < '0' || *p > '9') continue;
    if (p != text && p[-1] >= '0' && p[-1] <= '9') continue;
    if (p != text && p[-1] == '.') continue;
    size_t consumed = 0;
    long v = read_decihz(p, &consumed);
    if (in_band(v)) return (uint16_t)v;
    if (v > 0 && in_band(v * 10)) return (uint16_t)(v * 10);
  }
  return 0;
}

bool detect_geo(GeoInfo& out) {
  size_t blen = 0;
  char* body = http_get(RADIO_GEO_URL, 6000, kCatBodyCap, &blen);
  if (!body || blen < 20) {
    LOG_PRINTLN("[GEO] 定位请求失败");
    if (body) heap_caps_free(body);
    return false;
  }
  JsonDocument doc(&g_jsonAlloc);
  DeserializationError err = deserializeJson(doc, body, blen);
  heap_caps_free(body);
  if (err) {
    LOG_PRINTLN("[GEO] 定位响应解析失败");
    return false;
  }
  const char* status = doc["status"] | "";
  if (strcmp(status, "success") != 0) {
    LOG_PRINTLN("[GEO] 定位返回异常");
    return false;
  }
  out.ok = true;
  out.countryCode = doc["countryCode"] | "CN";
  out.cityCn = doc["city"] | "";
  out.regionCn = doc["regionName"] | "";
  LOG_PRINTF("[GEO] 城市=%s 省份=%s 国家=%s\n", out.cityCn.c_str(),
             out.regionCn.c_str(), out.countryCode.c_str());
  return true;
}

const char* search_term_for_city_cn(const String& cityCn) {
  if (cityCn.length() == 0) return "";
  String name = cityCn;
  if (name.endsWith("市") && name.length() > 3) name = name.substring(0, name.length() - 3);
  for (int i = 1; i < kCityNum; ++i) {
    if (cityCn == kCities[i].cn || name == kCities[i].cn) return kCities[i].en;
  }
  return "";
}

static void normalize_stream_url(String& url) {
  /*
   * 蜻蜓/企鹅 FM 的直播地址用 https 也能通, 但握手比 http 慢,
   * 且部分镜像证书链有问题, 这里统一降级到 http (与 leo-radio 一致)。
   */
  if (url.startsWith("https://lhttp")) url = "http://" + url.substring(8);
}

/*
 * V1.0.15: 解析 Radio Browser 结果, 同台 MP3/HLS 合并成一条 station:
 *   - hls!=0 或 URL 含 .m3u/.m3u8 -> hlsUrl (不降级 https -> http, 保留签名 query)
 *   - 其它只接受 MP3 (行为与旧版一致) -> url
 *   - 台名去尾缀后按规范化台名/地址合并
 */
static void add_station_cand(std::vector<RadioStation>& dst, const char* rawName, const String& urlIn,
                             bool isHls, const String& codec, int votes, int cap) {
  if (!rawName || !rawName[0] || !urlIn.length()) return;
  String disp = normalize_station_name(String(rawName));
  if (!disp.length()) disp = String(rawName);
  String mp3, hlsu;
  if (isHls) {
    hlsu = urlIn;
#if !CONFIG_RADIO_HLS
    return;
#endif
  } else {
    String low = urlIn;
    low.toLowerCase();
    if (low.indexOf(".m3u") >= 0) return;
    if (low.indexOf(".mp3") < 0) {
      String cl = codec;
      cl.toLowerCase();
      if (cl.indexOf("mp3") < 0 && cl.indexOf("mpeg") < 0) return;
    }
    mp3 = urlIn;
    normalize_stream_url(mp3);
  }
  RadioStation st;
  st.name = disp;
  st.url = mp3;
  st.hlsUrl = hlsu;
  st.votes = votes;
  st.freq = parse_frequency(disp.c_str());
  for (size_t j = 0; j < dst.size(); ++j) {
    if (same_station(dst[j], st)) {
      merge_station(dst[j], st);
      refresh_station_name(dst[j]);
      return;
    }
  }
  if ((int)dst.size() >= cap) return;
  refresh_station_name(st);
  dst.push_back(st);
}

static bool parse_stations(const char* body, size_t bodyLen, std::vector<RadioStation>& out,
                           int* rawCount = nullptr, int cap = RADIO_MAX_STATIONS) {
  /*
   * 不要用 DeserializationOption::Filter:
   * Radio Browser 的根是数组, 而 filter["name"]=true 是按"对象"写的,
   * 过滤后每个元素变成空对象 -> deserializeJson 返回成功但一个台都取不到
   * (V1.0.1 实机: "该镜像没有可用电台" 但没有报解析错误, 就是踩了这个坑)。
   * 目录 JSON 也就十几 KB, 直接整体解析最稳。
   */
  JsonDocument doc(&g_jsonAlloc);
  DeserializationError err = deserializeJson(doc, body, bodyLen);
  if (err) {
    LOG_PRINTF("[CAT] 目录 JSON 解析失败: %s\n", err.c_str());
    LOG_PRINTF("[CAT] 正文前 80 字节: %.80s\n", body);
    return false;
  }
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull()) return false;
  if (rawCount) *rawCount = (int)arr.size();

  for (JsonVariant v : arr) {
    const char* name = v["name"] | "";
    const char* url  = v["url_resolved"] | "";
    if (!url[0]) url = v["url"] | "";
    if (!name[0] || !url[0]) continue;

    int lastok = v["lastcheckok"] | 1;
    if (lastok == 0) continue;                   // 已知失效

    int hlsField = v["hls"] | 0;
    String codec = v["codec"] | "";
    String u = url;
    String low = u;
    low.toLowerCase();
    bool isHls = (hlsField != 0) || (low.indexOf(".m3u8") >= 0) || (low.indexOf(".m3u") >= 0);
    if (isHls) {
      if (u.startsWith("//")) u = "https:" + u;  /* 协议相对地址 */
    }
    add_station_cand(out, name, u, isHls, codec, v["votes"] | 0, cap);
  }
  return !out.empty();
}

/* 依次尝试各镜像, 任意一个成功即可。
 * V1.0.14: 实机实测 all.api.radio-browser.info 每次连接都失败, 白等 ~3.3s 才回退 de1;
 * 改为 de1 -> de2 -> all.api (兜底), 兜底镜像给 3 秒短超时, 选省/选城市快 3 秒以上。
 * rawSeen 返回最后一次响应的原始条目数: 有数据但全部被过滤 (HLS/失效/非 MP3)
 * 时不再空耗其它镜像, 直接返回, 由调用方记录原因。 */
static bool fetch_from_mirrors(const String& query, std::vector<RadioStation>& out, int* rawSeen = nullptr,
                               int cap = RADIO_MAX_STATIONS) {
  struct Mirror { const char* base; uint32_t timeoutMs; };
  const Mirror mirrors[3] = {
    { RADIO_DIR_MIRROR,  RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MIRROR2, RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MAIN,    RADIO_HTTP_TIMEOUT_MS_SHORT },
  };
  for (int i = 0; i < 3; ++i) {
    String full = String(mirrors[i].base) + query;
    LOG_PRINTF("[CAT] 拉取目录: %s\n", full.c_str());
    size_t blen = 0;
    char* body = http_get(full, mirrors[i].timeoutMs, kCatBodyCap, &blen);
    if (body && blen == 2 && body[0] == '[' && body[1] == ']') {
      heap_caps_free(body);
      if (rawSeen) *rawSeen = 0;
      return false;
    }
    if (!body || blen < 20) {
      LOG_PRINTLN("[CAT] 响应为空");
      if (body) heap_caps_free(body);
      continue;
    }
    out.clear();
    int raw = 0;
    parse_stations(body, blen, out, &raw, cap);
    heap_caps_free(body);
    if (rawSeen) *rawSeen = raw;
    if (!out.empty()) return true;
    if (raw > 0) {
      LOG_PRINTF("[CAT] 该镜像返回 %d 条但无可用地址 (可能仅 HLS/已失效)\n", raw);
      break;
    }
    LOG_PRINTLN("[CAT] 该镜像没有可用电台");
  }
  return false;
}

/* 单个检索条件的拉取: 返回命中数, out 为本级完整结果 (默认最多 RADIO_MAX_STATIONS, cap 可调) */
static int fetch_name_list(const char* tag, const String& base, const String& param,
                           std::vector<RadioStation>& out, int cap = RADIO_MAX_STATIONS) {
  out.clear();
  String qs = base + param;
  LOG_PRINTF("[CAT] 检索(%s): %s\n", tag, qs.c_str());
  int raw = 0;
  if (!fetch_from_mirrors(qs, out, &raw, cap) || out.empty()) {
    if (raw > 0) LOG_PRINTF("[CAT] 检索(%s) 无 MP3 可放 (原始 %d 条, 可能仅 HLS)\n", tag, raw);
    else LOG_PRINTF("[CAT] 检索(%s) 无结果\n", tag);
    out.clear();
    return 0;
  }
  /* V1.0.17: 去掉「彩排」占位台。
   * radio-browser 的 name=CNR / name=<省> 是模糊匹配, 会把「【彩排】石家庄综合」
   * 这类非正式占位流一起带进国家级和省级列表, 占了名额还放不出东西。 */
  {
    std::vector<RadioStation> keep;
    int skipped = 0;
    for (size_t i = 0; i < out.size(); ++i) {
      if (out[i].name.indexOf("彩排") >= 0) { ++skipped; continue; }
      keep.push_back(out[i]);
    }
    if (skipped > 0) {
      out.swap(keep);
      LOG_PRINTF("[CAT] 检索(%s) 去掉 %d 个「彩排」占位台\n", tag, skipped);
    }
  }
  LOG_PRINTF("[CAT] 检索(%s) 命中 %d 个\n", tag, (int)out.size());
  return (int)out.size();
}

/* 把 src 里未重复的台追加到 dst, 最多新增 maxAdd 条且总数不超过 RADIO_MAX_STATIONS;
 * V1.0.15: 同台 (地址或规范化台名相同) 合并 MP3/HLS 字段, 不重复占名额 */
static int append_capped(std::vector<RadioStation>& dst, const std::vector<RadioStation>& src, int maxAdd,
                         int hardMax = RADIO_MAX_STATIONS) {
  int added = 0;
  for (size_t i = 0; i < src.size(); ++i) {
    if ((int)dst.size() >= hardMax) break;
    bool dup = false;
    for (size_t j = 0; j < dst.size(); ++j) {
      if (same_station(dst[j], src[i])) {
        merge_station(dst[j], src[i]);
        refresh_station_name(dst[j]);
        dup = true;
        break;
      }
    }
    if (dup) continue;
    if (added >= maxAdd) continue;
    dst.push_back(src[i]);
    ++added;
  }
  return added;
}

/*
 * V1.0.67: 本函数已不再被 main.cpp 使用 (所有选台都走 fetch_region 的四层推荐),
 * 保留只是为了兼容旧调用方。这里把 V1.0.66 的根因彻底改掉:
 *   - 原来每一批检索结果里 is_province_broadcast_name 命中只 ++province 计数,
 *     随后 return true 被 erase 掉 -> 省级台被主动丢弃;
 *   - 唯一的补救 if (!res.cityHit && ...) 被 cityHit 门禁锁死 -> 本市有台时省级补充
 *     一次都不跑 (实机日志: 「市级 石家庄: 省级台 10 ... 标注省级 0」)。
 * 现在直接委托给 fetch_region(本市 + 本省), 不再有「只查本市」的语义。
 */
bool fetch_city(const CityQuery& q, std::vector<RadioStation>& out, FetchResult& res) {
  out.clear();
  res = FetchResult();
  region::Info here;
  int c = q.cn.length() ? region::city_by_name(q.cn.c_str()) : -1;
  if (c < 0 && q.cn.length()) c = region::city_by_alias(q.cn.c_str());
  if (c < 0 && q.prov.length()) {
    const int pi = region::prov_by_name(q.prov.c_str());
    if (pi >= 0) c = region::prov_capital(pi);
  }
  if (c < 0) {
    LOG_PRINTF("[CAT] fetch_city: 城市不在行政区划表 (%s), 回退全国热门\n", q.cn.c_str());
    return fetch_national(out, &res);
  }
  here.ok = true;
  here.city = c;
  here.prov = region::city_prov(c);
  here.km = 0.0f;
  here.kmOther = 0.0f;
  here.ratio = 99.0f;
  here.borderNear = false;

  SmartResult sr;
  const bool ok = fetch_region(here, rec::kMaskLocal, out, sr);
  res.ok = ok;
  res.cityHit = sr.plan.hit[rec::kTierCity] > 0;
  res.provHit = sr.plan.hit[rec::kTierProv] > 0;
  res.cityCount = sr.plan.hit[rec::kTierCity];
  res.provCount = sr.plan.hit[rec::kTierProv];
  res.national = false;
  res.fallback = (sr.fallback && *sr.fallback);
  return ok;
}

bool province_has_broadcast(int provIdx) {
  if (provIdx < 0 || provIdx >= kProvNum) return false;
  /* 2026-12 Radio Browser 实测 (含 HLS, 不加 codec 过滤): 以下 3 个地区没有任何省字头台
   * (台湾 31, 香港 32, 澳门 33); 河北/浙江/西藏有省台但以 HLS 为主, 见离线镜像表/省级检索日志 */
  static const int kNoBroadcast[] = { 31, 32, 33 };
  for (size_t i = 0; i < sizeof(kNoBroadcast) / sizeof(kNoBroadcast[0]); ++i) {
    if (kNoBroadcast[i] == provIdx) return false;
  }
  return true;
}

bool province_has_local(int provIdx) {
  if (provIdx < 0 || provIdx >= kProvNum) return false;
  int nc = cities_in_province(provIdx);
  for (int c = 0; c < nc; ++c) {
    int ci = city_in_province(provIdx, c);
    if (ci > 0 && strcmp(kCities[ci].cn, kProvs[provIdx].shortcn) != 0) return true;
  }
  return false;
}

/* V1.0.14 省台原始候选 (含 HLS): 不做 codec=MP3 预过滤, 否则河北/浙江/西藏的 HLS 省台全被筛掉 */
struct ProvCand {
  String name;
  String url;
  String codec;
  int    votes;
  bool   hls;
};

static int fetch_province_candidates(const String& query, std::vector<ProvCand>& out) {
  struct Mirror { const char* base; uint32_t timeoutMs; };
  const Mirror mirrors[3] = {
    { RADIO_DIR_MIRROR,  RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MIRROR2, RADIO_HTTP_TIMEOUT_MS },
    { RADIO_DIR_MAIN,    RADIO_HTTP_TIMEOUT_MS_SHORT },
  };
  for (int m = 0; m < 3; ++m) {
    String full = String(mirrors[m].base) + query;
    LOG_PRINTF("[CAT] 拉取目录: %s\n", full.c_str());
    size_t blen = 0;
    char* body = http_get(full, mirrors[m].timeoutMs, kCatBodyCap, &blen);
    if (!body || blen < 20) {
      LOG_PRINTLN("[CAT] 响应为空");
      if (body) heap_caps_free(body);
      continue;
    }
    JsonDocument doc(&g_jsonAlloc);
    DeserializationError err = deserializeJson(doc, body, blen);
    heap_caps_free(body);
    if (err) {
      LOG_PRINTF("[CAT] 目录 JSON 解析失败: %s\n", err.c_str());
      continue;
    }
    JsonArray arr = doc.as<JsonArray>();
    if (arr.isNull()) continue;
    out.clear();
    for (JsonVariant v : arr) {
      const char* name = v["name"] | "";
      const char* url  = v["url_resolved"] | "";
      if (!url[0]) url = v["url"] | "";
      if (!name[0] || !url[0]) continue;
      int lastok = v["lastcheckok"] | 1;
      if (lastok == 0) continue;
      ProvCand c;
      c.name = name;
      c.url = url;
      c.codec = v["codec"] | "";
      c.votes = v["votes"] | 0;
      int hls = v["hls"] | 0;
      String low = c.url;
      low.toLowerCase();
      c.hls = (hls != 0) || (low.indexOf(".m3u8") >= 0);
      out.push_back(c);
      if ((int)out.size() >= 80) break;
    }
    return (int)out.size();
  }
  return -1;   /* 所有镜像都失败 */
}

/* V1.0.14: 离线 MP3 镜像表查表 (prov_mirror.h, 由公开电台目录数据自动生成) */
static const char* find_province_mp3(const char* prov, const String& name) {
  if (!prov) return nullptr;
  for (int i = 0; i < kProvMp3MirrorNum; ++i) {
    if (strcmp(kProvMp3Mirrors[i].prov, prov) == 0 && name == kProvMp3Mirrors[i].name) {
      return kProvMp3Mirrors[i].mp3;
    }
  }
  /* V1.0.15: 兼容带/不带 (HLS) 尾缀的镜像名 (例 "辽宁乡村广播" <-> "辽宁乡村广播（HLS）") */
  String key = station_key(name);
  if (key.length()) {
    for (int i = 0; i < kProvMp3MirrorNum; ++i) {
      if (strcmp(kProvMp3Mirrors[i].prov, prov) != 0) continue;
      if (station_key(kProvMp3Mirrors[i].name) == key) return kProvMp3Mirrors[i].mp3;
    }
  }
  return nullptr;
}

bool fetch_province(int provIdx, std::vector<RadioStation>& out, FetchResult& res) {
  out.clear();
  res = FetchResult();
  if (provIdx < 0 || provIdx >= kProvNum) return false;
  const char* shortcn = kProvs[provIdx].shortcn;
  const char* state = kProvs[provIdx].state;

  /*
   * V1.0.14 省级广播行 (现场反馈: 河北的「省级广播」全是衡水/鹿泉/邢台等市县级台):
   *   1) 检索不带 codec=MP3 过滤 (河北/浙江/西藏的省台在 Radio Browser 里是 HLS),
   *      按 name=<省简称> + state=<省英文名> 拉全量, 只保留「真省级台」命名:
   *      台名含省简称/省全称, 且排除「省简称+市/城市名」的城市台 (如 吉林市音乐广播);
   *   2) 三级处理: 原始 MP3 → 离线镜像表找 MP3 (HLS -> MP3) → 仅 HLS 暂不支持 (跳过并记日志);
   *   3) 无可用台时返回 false (res.hlsOnly 告诉界面「仅 HLS, 暂不支持」), 不回退全国热门.
   */
  String qName = String("?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=50&name=") +
                 url_encode(shortcn);
  std::vector<ProvCand> cands;
  int nName = fetch_province_candidates(qName, cands);
  LOG_PRINTF("[CAT] 省级广播 %s: name= 原始候选 %d (含 HLS)\n", shortcn, nName);

  std::vector<ProvCand> stateCands;
  int nState = 0;
  if (state && *state) {
    String qState = String("?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=50&state=") +
                    url_encode(state);
    nState = fetch_province_candidates(qState, stateCands);
    LOG_PRINTF("[CAT] 省级广播 %s: state=%s 原始候选 %d (含 HLS)\n", shortcn, state, nState);
  }

  int seenProv = 0, hlsOnly = 0, mp3Ok = 0, hlsOk = 0, mirrorOk = 0, mergedOk = 0, unusable = 0;
  std::vector<RadioStation> picked;

  auto handleList = [&](const std::vector<ProvCand>& list) {
    for (size_t i = 0; i < list.size(); ++i) {
      const ProvCand& c = list[i];
      if (!is_province_broadcast_name(c.name, provIdx)) continue;
      ++seenProv;
      String disp = normalize_station_name(c.name);
      if (!disp.length()) disp = c.name;
      String mp3, hlsu;
      const char* mir = nullptr;
      bool usedMirror = false;
      String low = c.url;
      low.toLowerCase();
      String codecLow = c.codec;
      codecLow.toLowerCase();
      bool urlIsHls = c.hls || (low.indexOf(".m3u") >= 0);
      if (urlIsHls) {
        if (c.hls || low.indexOf(".m3u8") >= 0 || low.indexOf(".m3u") >= 0) {
          ++hlsOnly;
#if CONFIG_RADIO_HLS
          hlsu = c.url;
          if (hlsu.startsWith("//")) hlsu = "https:" + hlsu;
#endif
        }
      } else if (low.indexOf(".mp3") >= 0 || codecLow.indexOf("mp3") >= 0 || codecLow.indexOf("mpeg") >= 0) {
        mp3 = c.url;
        normalize_stream_url(mp3);
      }
      /* 镜像表兜底: 纯 HLS 台也找同台 MP3 作回退 (河北 hebtv 系 / 辽宁乡村广播等) */
      if (!mp3.length()) {
        mir = find_province_mp3(shortcn, c.name);
        if (!mir) mir = find_province_mp3(shortcn, disp);
        if (mir && *mir) {
          mp3 = mir;
          usedMirror = true;
        }
      }
      if (!mp3.length() && !hlsu.length()) {
        ++unusable;
        if (unusable <= 10) {
          LOG_PRINTF("[CAT] 省级台无可用地址跳过: %s [%s]\n", c.name.c_str(), c.url.c_str());
        }
        continue;
      }
      RadioStation st;
      st.name = disp;
      st.url = mp3;
      st.hlsUrl = hlsu;
      st.votes = c.votes;
      st.freq = parse_frequency(disp.c_str());
      bool dup = false;
      for (size_t j = 0; j < picked.size(); ++j) {
        if (same_station(picked[j], st)) {
          merge_station(picked[j], st);
          refresh_station_name(picked[j]);
          dup = true;
          ++mergedOk;
          break;
        }
      }
      if (dup) continue;
      if ((int)picked.size() >= RADIO_LIST_MAX_STATIONS) continue;
      refresh_station_name(st);
      picked.push_back(st);
      if (hlsu.length()) ++hlsOk;
      else if (usedMirror) ++mirrorOk;
      else ++mp3Ok;
      if (usedMirror && hlsu.length()) ++mirrorOk;
      LOG_PRINTF("[CAT] 省级台可用[%s%s%s]: %s -> MP3=%s HLS=%s\n",
                 hlsu.length() ? "HLS" : "",
                 (hlsu.length() && mp3.length()) ? "+" : "",
                 mp3.length() ? "MP3" : "",
                 st.name.c_str(),
                 mp3.length() ? mp3.c_str() : "-",
                 hlsu.length() ? hlsu.c_str() : "-");
    }
  };
  handleList(cands);
  handleList(stateCands);

  LOG_PRINTF("[CAT] 省级广播 %s 汇总: 真省级台 %d (HLS %d + 原始MP3 %d + 镜像MP3 %d + 合并 %d + 无地址跳过 %d) -> 可用 %d\n",
             shortcn, seenProv, hlsOk, mp3Ok, mirrorOk, mergedOk, unusable, (int)picked.size());
  res.provCount = seenProv;
  if (!picked.empty()) {
    append_capped(out, picked, RADIO_LIST_MAX_STATIONS, RADIO_LIST_MAX_STATIONS);
    append_custom(out);
    res.provHit = true;
    res.ok = true;
    LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (省级广播 %s: 真省级台, HLS %d, 镜像 %d)\n",
               (int)out.size(), shortcn, hlsOk, mirrorOk);
    return true;
  }
  out.clear();
  res = FetchResult();
  res.provCount = seenProv;
#if CONFIG_RADIO_HLS
  res.hlsOnly = false;
  LOG_PRINTF("[CAT] 省级广播(%s): 无真省级台, 不回退全国热门\n", shortcn);
#else
  res.hlsOnly = (hlsOnly > 0);
  if (res.hlsOnly) {
    LOG_PRINTF("[CAT] 省级广播(%s): 仅有 HLS 省台 %d 个, 本版暂不支持\n", shortcn, hlsOnly);
  } else {
    LOG_PRINTF("[CAT] 省级广播(%s): 无真省级台, 不回退全国热门\n", shortcn);
  }
#endif
  return false;
}

bool fetch_local_province(int provIdx, std::vector<RadioStation>& out, FetchResult& res) {
  out.clear();
  res = FetchResult();
  if (provIdx < 0 || provIdx >= kProvNum) return false;
  const char* shortcn = kProvs[provIdx].shortcn;
  const char* state = kProvs[provIdx].state;
  if (!state || !*state) return false;

  /*
   * V1.0.14 本省市台行: state=<省英文名> 一次多拉 (limit=50), 再按本省城市名白名单过滤:
   *   - 排除省级台 (已放在「省级广播」行, 避免重复);
   *   - 台名既无省名也无本省城市名的杂项 (声音控电台等) 自然被挡掉;
   *   - 按 url 去重 (河北有多组同 URL 不同台名, 保留更像正式台名的那个);
   *   - 台名以城市名开头 / 含「人民广播电台/广播电台/综合/新闻/交通/音乐」优先;
   *   - 输出最多 8 条.
   */
  String base50 = catalog_base_query(50);
  std::vector<RadioStation> all;
  int nState = fetch_name_list("本省市台", base50, String("&state=") + url_encode(state), all, 50);

  std::vector<RadioStation> local;
  int skipProv = 0, skipOther = 0, dupUrl = 0;
  for (size_t i = 0; i < all.size(); ++i) {
    const String& nm = all[i].name;
    if (is_province_broadcast_name(nm, provIdx)) { ++skipProv; continue; }
    if (!province_city_in_name(nm, provIdx)) { ++skipOther; continue; }
    bool dup = false;
    for (size_t j = 0; j < local.size(); ++j) {
      if (same_station(local[j], all[i])) {
        /* V1.0.15: 同台合并 MP3/HLS; 台名保留更像正式台名的那条 */
        if (local_name_score(nm, provIdx) > local_name_score(local[j].name, provIdx)) {
          RadioStation merged = all[i];
          merge_station(merged, local[j]);
          refresh_station_name(merged);
          local[j] = merged;
        } else {
          merge_station(local[j], all[i]);
          refresh_station_name(local[j]);
        }
        dup = true;
        break;
      }
    }
    if (dup) { ++dupUrl; continue; }
    local.push_back(all[i]);
  }

  std::stable_sort(local.begin(), local.end(), [provIdx](const RadioStation& a, const RadioStation& b) {
    int sa = local_name_score(a.name, provIdx);
    int sb = local_name_score(b.name, provIdx);
    if (sa != sb) return sa > sb;
    return a.votes > b.votes;
  });

  LOG_PRINTF("[CAT] 本省市台 %s: state=%s 原始 %d, 省级台排除 %d, 城市白名单外 %d, 同台合并/去重 %d, 保留 %d\n",
             shortcn, state, nState, skipProv, skipOther, dupUrl, (int)local.size());
  if (local.empty()) {
    out.clear();
    res = FetchResult();
    LOG_PRINTF("[CAT] 本省市台(%s): 无可播本地市台, 不回退全国热门\n", shortcn);
    return false;
  }
  /* V1.0.65: 不再只输出 8 条 —— 本省市台搜到多少列多少 (上限 RADIO_LIST_MAX_STATIONS) */
  append_capped(out, local, RADIO_LIST_MAX_STATIONS, RADIO_LIST_MAX_STATIONS);
  append_custom(out);
  res.cityHit = true;
  res.ok = true;
  res.cityCount = (int)out.size();
  LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (本省市台 %s)\n", (int)out.size(), shortcn);
  return true;
}

bool fetch_national_broadcast(std::vector<RadioStation>& out, FetchResult& res) {
  out.clear();
  res = FetchResult();
  /* 先放内置 CNR-1 / 国际新闻 / 第一财经, 再补充 name=CNR 检索结果 (按 URL/台名去重) */
  for (int i = 0; i < kNationalBuiltinNum && (int)out.size() < RADIO_LIST_MAX_STATIONS; ++i) {
    RadioStation st;
    st.name = kNationalBuiltin[i].name;
    st.url = kNationalBuiltin[i].url;
    st.freq = parse_frequency(st.name.c_str());
    st.votes = 0;
    out.push_back(st);
  }
  String base = catalog_base_query();
  std::vector<RadioStation> qv;
  int nq = fetch_name_list("国家级CNR", base, String("&name=CNR"), qv, RADIO_CITY_FETCH_CAP);
  int added = 0;
  for (size_t i = 0; i < qv.size(); ++i) {
    bool dup = false;
    for (size_t j = 0; j < out.size(); ++j) {
      if (same_station(out[j], qv[i])) {
        merge_station(out[j], qv[i]);
        refresh_station_name(out[j]);
        dup = true;
        break;
      }
    }
    if (dup) continue;
    if ((int)out.size() >= RADIO_LIST_MAX_STATIONS) continue;
    out.push_back(qv[i]);
    ++added;
  }
  append_custom(out);
  res.national = true;
  res.ok = !out.empty();
  LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (国家级广播: 内置 %d + CNR 检索 %d/新增 %d)\n",
             (int)out.size(), kNationalBuiltinNum, nq, added);
  return res.ok;
}

bool fetch_national(std::vector<RadioStation>& out, FetchResult* res) {
  out.clear();
  FetchResult r;
  String base = catalog_base_query();
  if (fetch_from_mirrors(base, out) && !out.empty()) {
    append_custom(out);
    r.ok = true;
    r.national = true;
    LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (全国热门)\n", (int)out.size());
  } else {
    fallback_stations(out);
    append_custom(out);
    r.ok = !out.empty();
    r.fallback = true;
    LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (内置兜底)\n", (int)out.size());
  }
  if (res) *res = r;
  return r.ok;
}

bool fetch(const String& countryCode, const String& citySearch, std::vector<RadioStation>& out) {
  out.clear();

  String cc = countryCode.length() ? countryCode : String("CN");
  String base = String("?countrycode=") + cc +
                String("&codec=MP3&hidebroken=true&order=clickcount&reverse=true&limit=") +
                String(RADIO_MAX_STATIONS + 3);

  /* 1) 城市检索 */
  if (citySearch.length()) {
    String q = base + String("&name=") + url_encode(citySearch);
    if (fetch_from_mirrors(q, out)) {
      append_custom(out);
      LOG_PRINTF("[CAT] 目录就绪: %d 个电台\n", (int)out.size());
      return true;
    }
    LOG_PRINTLN("[CAT] 城市无结果, 回退到全国热门");
  }

  /* 2) 全国热门 */
  if (fetch_from_mirrors(base, out)) {
    append_custom(out);
    LOG_PRINTF("[CAT] 目录就绪: %d 个电台\n", (int)out.size());
    return true;
  }

  /* 3) 内置兜底 */
  LOG_PRINTLN("[CAT] 目录为空, 使用内置兜底电台");
  fallback_stations(out);
  LOG_PRINTF("[CAT] 目录就绪: %d 个电台 (内置兜底)\n", (int)out.size());
  return !out.empty();
}

/*
 * 按关键字搜电台 (网页控制面板用)。
 * 借鉴 MiniWebRadio / phosphor: 在网页里搜 Radio Browser, 选中后直接加进台列表。
 */
bool search(const String& term, std::vector<RadioStation>& out) {
  out.clear();
  if (term.length() < 2) return false;
  String q = String("?name=") + url_encode(term) +
             String("&codec=MP3&hidebroken=true&order=clickcount&reverse=true&limit=") +
             String(RADIO_MAX_STATIONS);
  return fetch_from_mirrors(q, out);
}

/* 自建电台: 名字 + 地址, 存 NVS, 每次拉目录后追加到末尾 */
void append_custom(std::vector<RadioStation>& out) {
  int n = store::custom_count();
  for (int i = 0; i < n; ++i) {
    String nm = store::custom_name(i);
    String ur = store::custom_url(i);
    if (ur.length() < 4) continue;
    RadioStation st;
    st.name = nm.length() ? nm : ur;
    /* V1.0.17: 自建台 (NVS 里存着的) 里也有「【彩排】石家庄综合」这类占位流,
     * 它会跟着每份目录一起出现, 在这里一并过滤掉。 */
    if (st.name.indexOf("彩排") >= 0) continue;
    String low = ur;
    low.toLowerCase();
    if (low.indexOf(".m3u8") >= 0 || low.indexOf(".m3u") >= 0) st.hlsUrl = ur;
    else st.url = ur;
    st.freq = parse_frequency(st.name.c_str());
    st.votes = 0;
    bool dup = false;
    for (size_t j = 0; j < out.size(); ++j) {
      if (same_station(out[j], st)) {
        merge_station(out[j], st);
        refresh_station_name(out[j]);
        dup = true;
        break;
      }
    }
    if (!dup) out.push_back(st);
  }
}

void fallback_stations(std::vector<RadioStation>& out) {
  out.clear();
  for (const FallbackDef& f : kFallback) {
    RadioStation st;
    st.name = f.name;
    st.url = f.url;
    st.freq = parse_frequency(f.name);
    st.votes = 0;
    out.push_back(st);
    if ((int)out.size() >= RADIO_MAX_STATIONS) break;
  }
}


/* =====================================================================
 * V1.0.67: 供 station_db_io 用的底层接口 + 四层智能推荐
 * ===================================================================== */

char* http_get_body(const String& url, int timeoutMs, size_t cap, size_t* outLen) {
  return http_get(url, timeoutMs, cap, outLen);
}

int parse_directory(const char* body, size_t len, DirEntryFn fn, void* user) {
  if (!body || !len) return -1;
  JsonDocument doc(&g_jsonAlloc);
  DeserializationError err = deserializeJson(doc, body, len);
  if (err) {
    ++g_parseFail;
    LOG_PRINTF("[DB] 目录 JSON 解析失败: %s (正文前 80 字节: %.80s)\n", err.c_str(), body);
    return -1;
  }
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull()) return -1;
  int n = 0;
  for (JsonVariant v : arr) {
    DirEntry e;
    e.uuid = v["stationuuid"] | "";
    e.name = v["name"] | "";
    e.state = v["state"] | "";
    e.codec = v["codec"] | "";
    const char* url = v["url_resolved"] | "";
    if (!url[0]) url = v["url"] | "";
    e.url = url;
    e.hls = v["hls"] | 0;
    e.votes = v["votes"] | 0;
    e.click = v["clickcount"] | 0;
    e.lastcheckok = v["lastcheckok"] | 1;
    if (fn) fn(e, user);
    ++n;
  }
  return n;
}

int legacy_city_to_region(int legacyIdx) {
  if (legacyIdx <= 0 || legacyIdx >= kCityNum) return -1;
  const char* cn = kCities[legacyIdx].cn;
  int c = region::city_by_name(cn);
  if (c >= 0) return c;
  c = region::city_by_alias(cn);
  if (c >= 0) return c;
  /* 旧表里的城市名在行政区划表里找不到 (例如「鹿泉」现在归石家庄):
   * 退到该省首府, 由调用方日志说明 */
  const int pi = city_province_index(legacyIdx);
  if (pi >= 0) return region::prov_capital(pi);
  return -1;
}

namespace {

/*
 * V1.0.67: 列表不再锁 30 条。rec::build 的三个输出数组按库记录数开, 放 PSRAM, 用完即放
 * (原先是按 RADIO_LIST_MAX_STATIONS 开在主任务栈上的三个小数组)。
 * PSRAM 申请失败时退到内部堆, 只开 RADIO_LIST_MAX_STATIONS (安全顶) 条。
 */
struct SmartOut {
  int*     idx = nullptr;
  uint8_t* tier = nullptr;
  float*   km = nullptr;
  int      cap = 0;
  bool     internal = false;

  bool alloc(int n) {
    if (n < 1) n = 1;
    uint8_t* p = (uint8_t*)heap_caps_malloc(bytesFor(n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
      internal = false;
    } else {
      n = RADIO_LIST_MAX_STATIONS;
      p = (uint8_t*)heap_caps_malloc(bytesFor(n), MALLOC_CAP_8BIT);
      if (!p) return false;
      internal = true;
    }
    cap = n;
    idx = (int*)p;
    tier = p + (size_t)n * sizeof(int);
    km = (float*)(p + (size_t)n * sizeof(int) + tierBytes(n));
    return true;
  }
  ~SmartOut() { if (idx) heap_caps_free(idx); }

 private:
  /* tier 区补齐到 4 字节, 保证后面的 float 数组 4 字节对齐 */
  static size_t tierBytes(int n) { return (size_t)(n + 3) & ~(size_t)3; }
  static size_t bytesFor(int n) {
    return (size_t)n * sizeof(int) + tierBytes(n) + (size_t)n * sizeof(float);
  }
};

}  // namespace

bool fetch_region(const region::Info& here, uint8_t tierMask,
                  std::vector<RadioStation>& out, SmartResult& res, bool withBuiltin) {
  out.clear();
  res = SmartResult();
  res.here = here;
  if (!here.ok) {
    res.fallback = "无有效行政区划";
    return false;
  }
  /*
   * here.prov < 0 = 不知道省: 国家级菜单 (234), 或者行政区划完全识别不出来。
   * 这两种情况只出全国级; 识别不出来时 (withBuiltin) 再补内置兜底台, 绝不返回空列表。
   */
  const bool noProv = (here.prov < 0);
  if (noProv) tierMask = rec::kMaskNational;

  /* 1) 本地库 */
  if (!sdbio::loaded()) sdbio::load();
  res.dbLoaded = sdbio::loaded();
  res.dbCount = sdbio::count();

  /* 2) 库里缺当前省 / 缺国家级 -> 按需走网络补齐 (失败不影响出结果) */
  const bool needProv = !noProv && !sdbio::hasProv(here.prov);
  const bool needNat = (tierMask & rec::kMaskNational) && !sdbio::hasNational();
  if (needProv || needNat) {
    if (wifi::connected()) {
      if (needNat) {
        const int a = sdbio::ingestNational();
        if (a >= 0) { res.networkUsed = true; res.added += a; }
        else LOG_PRINTLN("[DB] 国家级补库失败, 继续用本地库");
      }
      if (needProv) {
        const int a = sdbio::ingestProvince(here.prov);
        if (a >= 0) { res.networkUsed = true; res.added += a; }
        else LOG_PRINTF("[DB] %s 补库失败, 继续用本地库\n", region::prov_short(here.prov));
      }
      sdbio::save();
      res.dbCount = sdbio::count();
    } else {
      LOG_PRINTLN("[DB] 无网络, 只用本地库");
    }
  }
  res.fromCache = !res.networkUsed;

  /* 3) 四层推荐 */
  rec::Limits lim;
  lim.maxCity = RADIO_SMART_MAX_CITY;
  lim.maxProv = RADIO_SMART_MAX_PROV;
  lim.maxNear = RADIO_SMART_MAX_NEAR;
  lim.maxNat = RADIO_SMART_MAX_NAT;
  lim.nearCities = (here.city >= 0) ? RADIO_SMART_NEAR_CITIES : 999;

  const sdb::Rec* recs = sdbio::recs();
  const int recN = sdbio::count();
  SmartOut so;
  if (!so.alloc(recN)) {
    LOG_PRINTLN("[SMART] 输出缓冲申请失败 (PSRAM 与内部堆都不可用)");
    res.fallback = "输出缓冲申请失败";
    return false;
  }
  if (so.internal) LOG_PRINTLN("[SMART] PSRAM 申请失败, 改用内部堆 (只开安全顶条数)");
  const int n = rec::build(recs, recN, here, lim, tierMask,
                           so.idx, so.tier, so.km, RADIO_LIST_MAX_STATIONS, &res.plan);

  if (noProv) {
    LOG_PRINTF("[REGION] 无行政区划 (%s) -> 只出全国级%s\n",
               withBuiltin ? "识别失败" : "国家级菜单",
               withBuiltin ? " + 内置兜底台" : "");
  } else {
    LOG_PRINTF("[REGION] 省=%s 市=%s%s 最近驻地 %.1f km / 异市 %.1f km 比值 %.2f%s\n",
               region::prov_short(here.prov),
               here.city >= 0 ? region::city_cn(here.city) : "(未知)",
               res.plan.municipality ? " [直辖市/特别行政区: 省=市]" : "",
               here.km, here.kmOther, here.ratio,
               here.borderNear ? " [边界附近]" : "");
  }
  LOG_PRINTF("[SMART] 命中 本市 %d / 本省 %d / 周边 %d / 全国 %d -> 保留 %d / %d / %d / %d 合计 %d\n",
             res.plan.hit[1], res.plan.hit[2], res.plan.hit[3], res.plan.hit[4],
             res.plan.kept[1], res.plan.kept[2], res.plan.kept[3], res.plan.kept[4],
             res.plan.total);
  if (res.plan.trimmed[1] || res.plan.trimmed[2] || res.plan.trimmed[3] || res.plan.trimmed[4]) {
    LOG_PRINTF("[SMART] 列表上限 %d 截掉: 本市 %d / 本省 %d / 周边 %d / 全国 %d\n",
               RADIO_LIST_MAX_STATIONS, res.plan.trimmed[1], res.plan.trimmed[2],
               res.plan.trimmed[3], res.plan.trimmed[4]);
  }
  LOG_PRINTF("[SMART] 剔除: 电视伴音 %d / 空台名 %d / 已知失效 %d / 无可播地址 %d / 重复 %d   相邻地级 %d 个:",
             res.plan.tvDropped, res.plan.badNameDropped, res.plan.deadDropped,
             res.plan.noStreamDropped, res.plan.dedupDropped, res.plan.nearCityCount);
  for (int k = 0; k < res.plan.nearCityCount && k < 4; ++k) {
    LOG_PRINTF(" %s", region::city_cn(res.plan.nearCity[k]));
  }
  LOG_PRINTLN("");
  LOG_PRINTF("[SMART] 数据来源: %s (库 %d 条, 本轮补 %d 条)\n",
             res.networkUsed ? "本地库 + 网络补齐" : "纯本地库 (无网络请求)",
             res.dbCount, res.added);

  for (int i = 0; i < n; ++i) {
    const sdb::Rec& r = recs[so.idx[i]];
    RadioStation st;
    st.name = r.name;
    st.url = r.url;
    st.hlsUrl = r.hlsUrl;
    st.votes = r.votes;
    refresh_station_name(st);
    LOG_PRINTF("[SMART] %2d [%-4s] %-34s %-8s 省=%-5s 市=%s 距离=%.0fkm\n",
               i + 1, rec::tier_name(so.tier[i]), st.name.c_str(),
               r.streamType == sdb::kStreamBoth ? "MP3+HLS"
                 : (r.streamType == sdb::kStreamHls ? "HLS" : "MP3"),
               r.prov == sdb::kNoProv ? "-" : region::prov_short(r.prov),
               r.city == sdb::kNoCity ? "-" : region::city_cn(r.city), so.km[i]);
    out.push_back(st);
  }

  append_custom(out);

  /* 行政区划完全识别不出来: 全国级后面补内置兜底台 (按核心台名去重, 同一台不重复出现) */
  if (withBuiltin && noProv) {
    int extra[sbuiltin::kFallbackNum];
    const int m = rec::builtin_supplement(recs, so.idx, n, extra, sbuiltin::kFallbackNum);
    for (int i = 0; i < m; ++i) {
      RadioStation st;
      st.name = sbuiltin::kFallback[extra[i]].name;
      st.url = sbuiltin::kFallback[extra[i]].url;
      st.freq = parse_frequency(st.name.c_str());
      st.votes = 0;
      out.push_back(st);
      LOG_PRINTF("[SMART] +内置兜底 %s\n", st.name.c_str());
    }
  }

  if (!out.empty()) {
    res.ok = true;
    return true;
  }

  /* 4) 本地库也没有 -> 内置兜底台 (保证不出现空列表) */
  LOG_PRINTLN("[SMART] 本地库无可用台, 回退内置兜底台");
  fallback_stations(out);
  append_custom(out);
  res.fallback = "内置兜底台";
  res.ok = !out.empty();
  return res.ok;
}

} // namespace catalog
