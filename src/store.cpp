#include "store.h"

#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "log.h"
#include "radio_config.h"

namespace {

Preferences prefs;
bool       prefsReady = false;
uint32_t   stageCache = 0;        /* V1.0.8: 阶段号内存缓存, 值没变不写 NVS */
bool       stageCacheValid = false;

/*
 * V1.0.37: NVS 访问互斥量。
 *   根因: prefs 是**全局对象**, 而 NVS 写入来自三个不同的执行上下文 ——
 *     主线程 (网页面板 /api/add、设置项)、播放任务 (set_stage/diag_step)、
 *     HLS 任务 (set_stage/diag_step)。
 *   同一个 Preferences 对象被两个任务同时 begin()/end() 时, 后一个 begin() 会失败
 *   (或后一个 end() 把前一个的句柄关掉), 于是**写入被静默冲掉** ——
 *   表现就是"网页面板收藏的台, 重启后没了"(内存台表在, NVS 计数没落盘)。
 *   现在所有 NVS 访问都串行化, 并且把"写入没发生"显式打出来。
 */
SemaphoreHandle_t s_nvsLock = nullptr;

void nvs_lock()   { if (s_nvsLock) xSemaphoreTake(s_nvsLock, portMAX_DELAY); }
void nvs_unlock() { if (s_nvsLock) xSemaphoreGive(s_nvsLock); }

String readStr(const char* ns, const char* key, const char* def) {
  if (!prefsReady) return String(def);
  nvs_lock();
  prefs.begin(ns, true);
  String v = prefs.getString(key, def);
  prefs.end();
  nvs_unlock();
  return v;
}

uint32_t readNum(const char* ns, const char* key, uint32_t def) {
  if (!prefsReady) return def;
  nvs_lock();
  prefs.begin(ns, true);
  uint32_t v = prefs.getUInt(key, def);
  prefs.end();
  nvs_unlock();
  return v;
}

void writeNum(const char* ns, const char* key, uint32_t v) {
  if (!prefsReady) return;
  nvs_lock();
  prefs.begin(ns, false);
  prefs.putUInt(key, v);
  prefs.end();
  nvs_unlock();
}

/* V1.0.37: 字符串写入 / 删除的叶子操作 (和读写一样走互斥量) */
bool writeStr(const char* ns, const char* key, const String& v, size_t* written = nullptr) {
  if (written) *written = 0;
  if (!prefsReady) return false;
  nvs_lock();
  bool opened = prefs.begin(ns, false);
  size_t n = 0;
  if (opened) {
    n = prefs.putString(key, v);
    prefs.end();
  }
  nvs_unlock();
  if (written) *written = n;
  return opened;
}

bool removeKey(const char* ns, const char* key) {
  if (!prefsReady) return false;
  nvs_lock();
  bool opened = prefs.begin(ns, false);
  if (opened) {
    prefs.remove(key);
    prefs.end();
  }
  nvs_unlock();
  return opened;
}

} // namespace

namespace store {

void begin() {
  /* V1.0.37: 互斥量要先于任何 NVS 访问建好 */
  if (!s_nvsLock) s_nvsLock = xSemaphoreCreateMutex();
  prefsReady = true;
  /* 触碰命名空间, 保证分区存在 (不会清除已有数据) */
  nvs_lock();
  prefs.begin(NVS_WIFI, false); prefs.end();
  prefs.begin(NVS_RADIO, false); prefs.end();
  nvs_unlock();
}

bool load_wifi(String& ssid, String& pass) {
  ssid = readStr(NVS_WIFI, "ssid", "");
  pass = readStr(NVS_WIFI, "pass", "");
  return ssid.length() > 0;
}

void save_wifi(const String& ssid, const String& pass) {
  writeStr(NVS_WIFI, "ssid", ssid);
  writeStr(NVS_WIFI, "pass", pass);
}

void clear_wifi() {
  removeKey(NVS_WIFI, "ssid");
  removeKey(NVS_WIFI, "pass");
}

String ap_password() { return readStr(NVS_WIFI, "appw", RADIO_AP_PASSWORD); }

void set_ap_password(const String& pwd) {
  writeStr(NVS_WIFI, "appw", pwd);
}

/*
 * V1.0.13 选台编码扩展 (每省多城市后需要更多城市索引):
 *   新编码: 0=自动定位, 1..199=城市, 200..233=省级 (200+省索引), 234=国家级。
 *   旧编码: 1..20/46=城市, 100..133=省级, 200=国家级; 旧的 100..133 / 200 与新省份/城市范围数值重叠,
 *   所以用 radio/cityv 标记编码版本: 旧数据 (cityv<2) 读取时迁移 100..133 -> 200..233, 200 -> 234;
 *   set_city_index 写入时同时写 cityv=2。城市 1..98 的旧值两种编码一致, 不需要改。
 * V1.0.14 新增「本省市台」编码 235..268 (235+省索引), 超出 uint8_t, 返回/入参改 uint16_t;
 *   写入 cityv=3 (cityv==2 的 200..234 原值保持有效), 值 > 268 视为无效回落 0 (自动定位)。
 */
uint16_t city_index() {
  uint32_t v = readNum(NVS_RADIO, "city", 0);
  uint32_t ver = readNum(NVS_RADIO, "cityv", 1);
  if (ver < 2) {
    if (v >= 100 && v < 134) v = 200 + (v - 100);
    else if (v == 200) v = 234;
  }
  if (v > 268) return 0;
  return (uint16_t)v;
}
void set_city_index(uint16_t v) {
  writeNum(NVS_RADIO, "city", v);
  writeNum(NVS_RADIO, "cityv", 3);
}

bool gps_follow() { return readNum(NVS_RADIO, "gpsfollow", 0) != 0; }
void set_gps_follow(bool on) { writeNum(NVS_RADIO, "gpsfollow", on ? 1 : 0); }

uint8_t volume() {
  uint32_t v = readNum(NVS_RADIO, "vol", AUDIO_DEFAULT_VOLUME);
  if (v < AUDIO_VOL_MIN) v = AUDIO_VOL_MIN;
  if (v > AUDIO_VOL_MAX) v = AUDIO_VOL_MAX;
  return (uint8_t)v;
}
void set_volume(uint8_t v) { writeNum(NVS_RADIO, "vol", v); }

uint8_t brightness() {
  uint32_t v = readNum(NVS_RADIO, "bright", 100);
  if (v < 25) v = 25;
  if (v > 100) v = 100;
  return (uint8_t)v;
}
void set_brightness(uint8_t v) { writeNum(NVS_RADIO, "bright", v); }

uint16_t bat_droop() { return (uint16_t)readNum(NVS_RADIO, "droop", 0); }
void set_bat_droop(uint16_t mv) { writeNum(NVS_RADIO, "droop", mv); }

uint16_t sleep_minutes() { return (uint16_t)readNum(NVS_RADIO, "sleep", 0); }
void set_sleep_minutes(uint16_t v) { writeNum(NVS_RADIO, "sleep", v); }

bool hls_enabled() {
  /* V1.0.15: 默认开启 (键不存在或为 1 都算开) */
  return readNum(NVS_RADIO, "hls", 1) != 0;
}
void set_hls_enabled(bool on) { writeNum(NVS_RADIO, "hls", on ? 1 : 0); }

int last_station() { return (int)readNum(NVS_RADIO, "stidx", 0); }
void set_last_station(int v) { writeNum(NVS_RADIO, "stidx", (uint32_t)(v < 0 ? 0 : v)); }

String last_url() { return readStr(NVS_RADIO, "url", ""); }
void set_last_url(const String& s) {
  writeStr(NVS_RADIO, "url", s);
}

String last_name() { return readStr(NVS_RADIO, "name", ""); }

/* ---- V1.0.67: 行政区划识别结果缓存 ---- */
int region_city() {
  uint32_t v = readNum(NVS_RADIO, "rcity", 0xFFFFFFFFu);
  return (v == 0xFFFFFFFFu) ? -1 : (int)v;
}
void set_region_city(int v) { writeNum(NVS_RADIO, "rcity", (uint32_t)(v < 0 ? 0xFFFFFFFFu : (uint32_t)v)); }
uint32_t region_ts() { return readNum(NVS_RADIO, "rcityts", 0); }
void set_region_ts(uint32_t v) { writeNum(NVS_RADIO, "rcityts", v); }

/* ---- 阶段面包屑 ---- */
uint32_t stage() { return readNum(NVS_RADIO, "stage", 0); }
void set_stage(uint32_t v) {
  /*
   * V1.0.8: 值没变就直接返回。原来每帧 10/8 阶段来回切时, 主循环每轮都会
   * 触发一次 Preferences 写 flash, 一秒钟几十次, 把触摸轮询拖慢并且磨损 flash。
   */
  if (stageCacheValid && stageCache == v) return;
  stageCache = v;
  stageCacheValid = true;
  writeNum(NVS_RADIO, "stage", v);
}

/* ---- 诊断步骤号 ---- */
uint32_t diag_step() { return readNum(NVS_RADIO, "dstep", 0); }
bool set_diag_step(uint32_t v) {
  if (!prefsReady) return false;
  writeNum(NVS_RADIO, "dstep", v);
  return true;
}

/* ---- 自建电台 ---- */
static void custom_key(char* buf, size_t n, int i, const char* what) {
  snprintf(buf, n, "cus%d%s", i, what);
}

int custom_count() {
  uint32_t n = readNum(NVS_RADIO, "cusn", 0);
  return (int)(n > 64 ? 64 : n);
}

String custom_name(int i) {
  char k[24];
  custom_key(k, sizeof(k), i, "n");
  return readStr(NVS_RADIO, k, "");
}

String custom_url(int i) {
  char k[24];
  custom_key(k, sizeof(k), i, "u");
  return readStr(NVS_RADIO, k, "");
}

void custom_add(const String& name, const String& url) {
  int n = custom_count();
  if (n >= 64) return;
  char kn[24], ku[24];
  custom_key(kn, sizeof(kn), n, "n");
  custom_key(ku, sizeof(ku), n, "u");
  /*
   * V1.0.37: 整个 begin..end 都在互斥量里, 并且把"命名空间有没有打开成功"
   *   和三个写入的返回值一起打出来 —— 这样"没写进去"和"写进去了但读不到"
   *   一次就能分开。
   */
  nvs_lock();
  bool opened = prefs.begin(NVS_RADIO, false);
  size_t rn = 0, ru = 0, rc = 0;
  if (opened) {
    rn = prefs.putString(kn, name.length() ? name : url);
    ru = prefs.putString(ku, url);
    rc = prefs.putUInt("cusn", (uint32_t)(n + 1));
    prefs.end();
  }
  nvs_unlock();
  LOG_PRINTF("[STORE] 自建电台写入 NVS: 序号=%d 命名空间=%d 名字=%u 字节 地址=%u 字节 计数=%u 字节%s\n",
             n, opened ? 1 : 0, (unsigned)rn, (unsigned)ru, (unsigned)rc,
             (opened && rn && ru && rc) ? "" : " <- 有写入失败!");
  /*
   * V1.0.37: 写完立刻读回来比对 —— 比只检查 begin() 返回值更能定性
   *   ("写进去了" vs "写进去但读不到" vs "根本没写进去")。
   */
  int nBack = custom_count();
  String nmBack = custom_name(n);
  String urBack = custom_url(n);
  bool okBack = (nBack == n + 1) && (urBack == url) && (nmBack.length() > 0);
  LOG_PRINTF("[STORE] 自建电台读回校验: 数量=%d(期望 %d) 名字=%s 地址=%s -> %s\n",
             nBack, n + 1, nmBack.c_str(), urBack.c_str(),
             okBack ? "OK" : "不一致!");
}

void custom_remove(int i) {
  int n = custom_count();
  if (i < 0 || i >= n) return;
  /* 后面的往前挪 */
  for (int j = i; j < n - 1; ++j) {
    char jn[24], ju[24], nn[24], nu[24];
    custom_key(jn, sizeof(jn), j, "n");
    custom_key(ju, sizeof(ju), j, "u");
    custom_key(nn, sizeof(nn), j + 1, "n");
    custom_key(nu, sizeof(nu), j + 1, "u");
    String nm = readStr(NVS_RADIO, nn, "");
    String ur = readStr(NVS_RADIO, nu, "");
    writeStr(NVS_RADIO, jn, nm);
    writeStr(NVS_RADIO, ju, ur);
  }
  char ln[24], lu[24];
  custom_key(ln, sizeof(ln), n - 1, "n");
  custom_key(lu, sizeof(lu), n - 1, "u");
  removeKey(NVS_RADIO, ln);
  removeKey(NVS_RADIO, lu);
  writeNum(NVS_RADIO, "cusn", (uint32_t)(n - 1));
}

void custom_clear() {
  int n = custom_count();
  for (int i = 0; i < n; ++i) {
    char kn[24], ku[24];
    custom_key(kn, sizeof(kn), i, "n");
    custom_key(ku, sizeof(ku), i, "u");
    removeKey(NVS_RADIO, kn);
    removeKey(NVS_RADIO, ku);
  }
  removeKey(NVS_RADIO, "cusn");
}
void set_last_name(const String& s) {
  writeStr(NVS_RADIO, "name", s);
}

} // namespace store
