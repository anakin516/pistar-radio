#include <Arduino.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#include "audio.h"
#include "battery.h"
#include "board_lgfx.hpp"
#include "catalog.h"
#include "diag.h"
#include "fw_menu.h"
#include "gps_receiver.h"
#include "log.h"
#include "radio_config.h"
#include "recommend.h"
#include "region.h"
#include "station_db_io.h"
#include "store.h"
#include "ui.h"
#include "ui_font.h"
#include "wifi_radio.h"

/*
 * CityRadio 城市网络收音机 V1.0
 * ------------------------------------------------------------------
 * 思路借鉴 leo-radio (https://github.com/leo0183/leo-radio, MIT):
 *   联网 -> 定位城市 -> 拉当地电台 -> 播放, 界面用 FM 刻度盘表现。
 *
 * 启动流程:
 *   1. 初始化屏幕 / 音频 / 触摸
 *   2. 用 NVS 里的 Wi-Fi 凭据联网 (与 Pi-Star 终端固件共用同一份凭据)
 *      连不上就开配置热点, 并在屏幕上列出可连的网络
 *   3. 联网后拉电台目录并开始播放
 */

static LGFX lcd;
static std::vector<RadioStation> g_stations;
static int   g_current = 0;
static bool  g_paused = false;
static uint32_t g_sleepDeadline = 0;
static String g_cityLabel = "自动定位";
static String g_geoCity;
static uint32_t g_lastLevel = 0xFFFFFFFF;
static uint32_t g_lastLevelMs = 0;

/* 搜索结果 (网页面板用) */
static std::vector<RadioStation> g_searchResults;

/* V1.0.67: 行政区划识别状态机 (带边界防抖)。只在主循环里用。 */
static region::Tracker g_tracker;
static bool            g_trackerInit = false;

/* 选台页顶栏标签: 自动定位时显示识别出的地名 */
static String region_label(const region::Info& here) {
  if (!here.ok) return String("自动定位");
  if (here.city < 0) return String(region::prov_short(here.prov));
  if (region::is_single_city_prov(here.prov)) return String(region::prov_short(here.prov));
  return String(region::city_cn(here.city));
}

/*
 * 自动定位的行政区划来源, 按可靠性排序:
 *   1) GPS 有效定位 -> 实时识别 (带边界防抖)
 *   2) GPS 无定位   -> 上次识别结果 (NVS radio/rcity), 保证「失去定位」不会让列表消失
 *   3) 都没有       -> IP 定位 (ip-api.com)
 *   4) 全失败       -> 返回 false, 调用方回退全国热门
 */
static bool resolve_auto(region::Info* out, bool* fromGps, bool* fromNvs, bool* geoFailed) {
  *fromGps = false;
  *fromNvs = false;
  *geoFailed = false;
  auto r = gps::read();
  if (r.state == gps::State::Fixed) {
    region::Info i;
    g_tracker.update(r.lat, r.lon, millis(), &i);
    g_trackerInit = true;
    if (i.ok) {
      *out = i;
      *fromGps = true;
      store::set_region_city(i.city);
      store::set_region_ts((uint32_t)millis());
      return true;
    }
  }
  const int cached = store::region_city();
  if (cached >= 0) {
    region::Info i;
    g_tracker.forceCity(cached, &i);
    g_trackerInit = true;
    if (i.ok) {
      *out = i;
      *fromNvs = true;
      LOG_PRINTF("[REGION] GPS 无定位, 沿用上次识别结果: 省=%s 市=%s\n",
                 region::prov_short(i.prov), region::city_cn(i.city));
      return true;
    }
  }
  GeoInfo geo;
  if (catalog::detect_geo(geo) && geo.cityCn.length()) {
    int c = region::city_by_name(geo.cityCn.c_str());
    if (c < 0) c = region::city_by_alias(geo.cityCn.c_str());
    int pi = region::prov_by_name(geo.regionCn.c_str());
    if (c < 0 && pi >= 0) c = region::prov_capital(pi);
    if (c >= 0) {
      region::Info i;
      g_tracker.forceCity(c, &i);
      g_trackerInit = true;
      *out = i;
      LOG_PRINTF("[REGION] IP 定位: %s/%s -> 省=%s 市=%s\n",
                 geo.regionCn.c_str(), geo.cityCn.c_str(),
                 region::prov_short(i.prov), region::city_cn(i.city));
      return true;
    }
  }
  *geoFailed = true;
  return false;
}

/* ---------------- 业务动作 ---------------- */
static void play_station(int idx) {
  if (idx < 0 || idx >= (int)g_stations.size()) return;
  g_current = idx;
  store::set_last_station(idx);
  const RadioStation& st = g_stations[idx];
  store::set_last_url(st.url.length() ? st.url : st.hlsUrl);
  store::set_last_name(st.name);
  /* V1.0.15: HLS 优先, 失败 3 次回退同台 MP3 (url 可空: 纯 HLS 台) */
  audio::play(st.url, st.name, st.hlsUrl);
  g_paused = false;
  ui::set_paused(false);
  ui::set_current(idx);
  uint16_t sleep = store::sleep_minutes();
  if (sleep > 0) g_sleepDeadline = millis() + (uint32_t)sleep * 60000UL;
  LOG_PRINTF("[APP] 播放 %s\n", st.name.c_str());
}

static bool stop_follow() {
  if (!ui::gps_follow()) return false;
  ui::set_gps_follow(false);
  return true;
}

static void ui_select_station(int idx) {
  if (g_stations.empty()) return;
  int n = (int)g_stations.size();
  idx = ((idx % n) + n) % n;
  bool stopped = stop_follow();
  play_station(idx);
  if (stopped) ui::toast("手动选台，已关闭 GPS 跟随");
}

static void ui_toggle_play() {
  if (g_stations.empty()) return;
  /* V1.0.12: 失败停在当前台后, 再按播放键 = 重新连接该台 (不必先暂停再播放) */
  if (g_paused || audio::state() == audio::PlayerState::Error) {
    play_station(g_current);
  } else {
    audio::stop();
    g_paused = true;
    ui::set_paused(true);
    ui::toast("已暂停");
  }
}

static void ui_change_volume(int percent) {
  if (percent < AUDIO_VOL_MIN) percent = AUDIO_VOL_MIN;
  if (percent > AUDIO_VOL_MAX) percent = AUDIO_VOL_MAX;
  audio::set_volume(percent);
  store::set_volume((uint8_t)percent);
  ui::set_volume_percent(percent);
}

/*
 * 选台 (V1.0.67): 全部走 catalog::fetch_region() 的四层推荐, 不再有「只查本市」的老路径。
 *   0        = 自动定位 -> GPS/上次识别/IP 定位 -> 本市 + 本省 + 周边 + 全国
 *   1..125   = 城市     -> 本市 + 本省
 *   200..233 = 省级广播 -> 只出本省省级台
 *   234      = 国家级   -> 只出全国级台
 *   235..268 = 本省市台 -> 本省全部地级台
 * 触摸端已经立刻切回主界面并发起重绘, 这里先 flush "正在载入..." 再阻塞联网。
 */
static void ui_select_city(int sel) {
  int prevSel = store::city_index();
  String prevLabel = g_cityLabel;
  store::set_city_index((uint16_t)sel);
  ui::set_city_selection(sel);
  g_cityLabel = catalog::selection_label(sel);
  ui::set_city_label(g_cityLabel);
  ui::set_loading(String("正在载入 ") + g_cityLabel + " 电台...");
  ui::flush();

  region::Info here;
  uint8_t mask = rec::kMaskAll;
  bool geoFailed = false;
  bool fromGps = false, fromNvs = false;
  const bool isProv = catalog::is_province_selection(sel);
  const bool isLocal = catalog::is_local_selection(sel);
  const bool isNat = catalog::is_national_selection(sel);
  int provIdx = catalog::selection_province(sel);

  if (isNat) {
    /* 国家级广播: 不需要行政区划, 只出全国级台 */
    mask = rec::kMaskNational;
    here.ok = true;
    here.prov = -1;
    here.city = -1;
  } else if (isProv || isLocal) {
    here.ok = true;
    here.prov = provIdx;
    here.city = -1;                       /* 只知道省, 不知道市 */
    mask = isProv ? rec::kMaskProv : rec::kMaskNear;
  } else if (sel == catalog::kSelectAuto) {
    if (resolve_auto(&here, &fromGps, &fromNvs, &geoFailed)) {
      g_cityLabel = region_label(here);
      ui::set_city_label(g_cityLabel);
      ui::set_loading(String("正在载入 ") + g_cityLabel + " 电台...");
      ui::flush();
    } else {
      /* 行政区划完全识别不出来: 只出全国级 + 内置兜底, 不会崩 */
      mask = rec::kMaskNational;
      here.ok = true;
      here.prov = -1;
      here.city = -1;
    }
  } else {
    const int rc = catalog::legacy_city_to_region(sel);
    if (rc >= 0) {
      g_tracker.forceCity(rc, &here);
      g_trackerInit = true;
      if (!region::is_single_city_prov(here.prov)) mask = rec::kMaskLocal;   /* 本市 + 本省 */
      g_cityLabel = region_label(here);
      ui::set_city_label(g_cityLabel);
      ui::set_loading(String("正在载入 ") + g_cityLabel + " 电台...");
      ui::flush();
    } else {
      LOG_PRINTF("[REGION] 旧城市索引 %d 在行政区划表里找不到, 退回全国级\n", sel);
      mask = rec::kMaskNational;
      here.ok = true;
      here.prov = -1;
      here.city = -1;
      geoFailed = true;   /* 同样属于「识别不出来」: 全国级 + 内置兜底台, 不能空列表 */
    }
  }

  diag::set_step(diag::STEP_CATALOG);
  catalog::SmartResult sres;
  /* geoFailed = 行政区划完全识别不出来: fetch_region 只出全国级, 并补内置兜底台 */
  catalog::fetch_region(here, mask, g_stations, sres, geoFailed);

  ui::set_loading("");
  ui::set_stations(&g_stations);
  if (!g_stations.empty()) {
    play_station(0);
  } else {
    audio::stop();
    g_current = -1;
    ui::set_current(-1);
    ui::toast(g_cityLabel + " 暂无可用电台");
    ui::flush();
    return;
  }
  ui::flush();

  if (isNat) {
    ui::toast("国家级广播");
  } else if (isProv) {
    ui::toast(String("省级: ") + catalog::province_short(provIdx));
  } else if (isLocal) {
    ui::toast(String("本省市台: ") + catalog::province_short(provIdx));
  } else if (geoFailed) {
    ui::toast("无法识别所在地区，显示全国台");
  } else if (sres.fallback && *sres.fallback) {
    ui::toast(String("本地库暂无可用台，显示") + sres.fallback);
  } else if (sel == catalog::kSelectAuto) {
    ui::toast(String(fromGps ? "GPS: " : (fromNvs ? "上次定位: " : "IP: ")) + g_cityLabel);
  } else {
    ui::toast(String("城市: ") + g_cityLabel);
  }
  (void)prevSel;
  (void)prevLabel;
}

static void manual_city(int sel) {
  bool stopped = stop_follow();
  ui_select_city(sel);
  if (stopped) ui::toast("手动选台，已关闭 GPS 跟随");
}

/*
 * GPS 跟随 (V1.0.67): 只做「行政区划变了没有」的判断, 变了才重新推荐。
 *   - GPS 任务自己只发布快照, 这里在主循环里读, 不阻塞音频;
 *   - 行政区划识别与电台匹配全部在主循环 (优先级 1) 里跑, 音频任务 (5/6) 不受影响;
 *   - 边界防抖由 region::Tracker 负责: 比值 < 1.15 视为边界附近不切换,
 *     切换还要求候选市近 3 km 以上且连续稳定 15 秒。
 */
static void gps_service() {
  static uint32_t lastStatus = 0, lastCheck = 0, lastSwitch = 0;
  static bool wasOn = false;
  static bool cleared = false;   /* V1.0.68: 开关关着时状态已经清空过 */
  static gps::State prev = gps::State::Unavailable;
  const uint32_t now = millis();
  const bool on = ui::gps_follow();

  /*
   * V1.0.68: 「按 GPS 自动选台」关着时不再更新搜星状态 (设置页顶部那行不再刷新),
   * 也不做 Tracker.update / toast; 只在刚关掉 (或开机第一次) 时把状态清空一次。
   * 重新打开后走下面的老逻辑, 下一个主循环 (≤1 秒) 就恢复显示。
   */
  if (!on) {
    if (!cleared) {
      ui::set_gps_status("");
      cleared = true;
      LOG_PRINTLN("[GPS] 自动选台=关, 搜星状态不再更新 (状态行已清空)");
    }
    wasOn = false;
    return;
  }
  cleared = false;
  /* 只在刚打开 / 开机第一次时打一行, 便于从串口确认「开时恢复」 */
  if (on != wasOn) LOG_PRINTLN("[GPS] 自动选台=开, 搜星状态更新中");

  if (on == wasOn && now - lastStatus < 1000) return;
  lastStatus = now;
  auto r = gps::read();
  bool check = on != wasOn || prev != r.state || now - lastCheck >= GPS_CHECK_INTERVAL_MS;
  if (on && r.state != gps::State::Fixed && (prev != r.state || !wasOn))
    ui::toast(String("GPS ") + gps::state_text(r.state) + "，保持当前选台");
  prev = r.state;
  wasOn = on;

  String status = String("GPS ") + gps::state_text(r.state);
  bool regionChanged = false;
  if (r.state == gps::State::Fixed) {
    if (r.satellites >= 0) status += String(" ") + r.satellites + " 星";
    if (check) {
      lastCheck = now;
      region::Info info;
      const bool first = !g_trackerInit;
      if (g_tracker.update(r.lat, r.lon, now, &info)) {
        g_trackerInit = true;
        /* 首次拿到定位, 或者省/地级真的变了 -> 重新推荐 */
        if (first || (now - lastSwitch >= GPS_MIN_SWITCH_MS)) regionChanged = true;
        status += String(" ") + region::prov_short(info.prov) + "·" + region::city_cn(info.city);
        if (info.borderNear) status += " 边界附近";
      } else if (info.ok) {
        g_trackerInit = true;
        status += String(" ") + region::prov_short(info.prov) + "·" + region::city_cn(info.city);
        if (info.borderNear) status += " 边界附近";
      }
    }
  }
  ui::set_gps_status(status);

  if (regionChanged && on && gps::read().state == gps::State::Fixed &&
      (wifi::connected() || sdbio::loaded())) {
    const region::Info& cur = g_tracker.current();
    LOG_PRINTF("[GPS] 行政区划变更 -> 省=%s 市=%s (最近驻地 %.1f km, 异市 %.1f km, 比值 %.2f)\n",
               region::prov_short(cur.prov), region::city_cn(cur.city),
               cur.km, cur.kmOther, cur.ratio);
    store::set_region_city(cur.city);
    store::set_region_ts((uint32_t)now);
    ui_select_city(catalog::kSelectAuto);
    lastSwitch = millis();
  }
}

static void ui_select_sleep(int minutes) {
  store::set_sleep_minutes((uint16_t)minutes);
  ui::set_sleep_minutes(minutes);
  ui::toast(minutes ? (String("定时 ") + minutes + " 分钟") : String("已关闭定时"));
  if (minutes > 0 && !g_paused) {
    g_sleepDeadline = millis() + (uint32_t)minutes * 60000UL;
  }
}

static void ui_connect_wifi(const String& ssid, const String& pass) {
  ui::toast("正在连接 " + ssid);
  if (wifi::connect(ssid, pass, WIFI_CONNECT_TIMEOUT_MS)) {
    store::save_wifi(ssid, pass);
    ui::set_wifi_status(true, wifi::current_ssid(), wifi::local_ip(), wifi::rssi());
    ui::toast("已连接 " + ssid);
    /* 连上网以后立刻拉目录 */
    ui_select_city(store::city_index());
  } else {
    ui::toast("连接失败, 请检查密码");
  }
}

static void ui_reboot_bootloader() {
  char msg[64] = "";
  if (fwmenu::switch_to_bootloader(msg, sizeof(msg))) {
    ui::toast("正在重启到引导程序");
    delay(600);
    ESP.restart();
  } else {
    ui::toast(String("切换失败: ") + msg);
  }
}

/* V1.0.15: 设置页「清除自建电台」—— 清 NVS 里的自建电台, 并从当前电台列表移除,
 * 若正在播放被删的台则停止播放并保持暂停 (不自动换台) */
static void ui_clear_custom() {
  int n = store::custom_count();
  if (n <= 0) {
    ui::toast("没有自建电台");
    return;
  }
  std::vector<String> urls;
  urls.reserve((size_t)n);
  for (int i = 0; i < n; ++i) {
    String u = store::custom_url(i);
    if (u.length()) urls.push_back(u);
  }
  store::custom_clear();
  bool removedCurrent = false;
  int curIdx = g_current;
  std::vector<RadioStation> kept;
  kept.reserve(g_stations.size());
  for (size_t i = 0; i < g_stations.size(); ++i) {
    bool isCustom = false;
    for (size_t k = 0; k < urls.size(); ++k) {
      if (g_stations[i].url == urls[k] || g_stations[i].hlsUrl == urls[k]) { isCustom = true; break; }
    }
    if (isCustom) {
      if ((int)i == curIdx) removedCurrent = true;
      continue;
    }
    kept.push_back(g_stations[i]);
  }
  int removed = (int)g_stations.size() - (int)kept.size();
  g_stations.swap(kept);
  if (removedCurrent) {
    audio::stop();
    g_paused = true;
    ui::set_paused(true);
  }
  int newIdx = g_current;
  if (newIdx >= (int)g_stations.size()) newIdx = (int)g_stations.size() - 1;
  if (newIdx < 0) newIdx = 0;
  g_current = newIdx;
  ui::set_stations(&g_stations);
  ui::set_current(g_current);
  LOG_PRINTF("[APP] 已清除自建电台 %d 个 (当前台被删=%d, 剩余 %d 个)\n",
             removed, removedCurrent ? 1 : 0, (int)g_stations.size());
  ui::toast("已清除自建电台");
}

/* ---------------- Web 控制面板 (手机浏览器遥控) ---------------- */

static wifi::PanelState panel_state() {
  wifi::PanelState st;
  if (g_current >= 0 && g_current < (int)g_stations.size()) {
    st.station = g_stations[g_current].name;
  }
  st.status = audio::state_text();
  /* V1.0.52r4: 暴露 paused / player_state, 供脚本区分 Error 态 (板测方 2026-12-23 反馈:
     /api/toggle 在 Error 态走"重连该台"分支, 连按会一直在重启, 脚本需要能分辨当前态)。 */
  st.paused = g_paused;
  st.player_state = (int)audio::state();
  st.city = g_cityLabel;
  st.volume = store::volume();
  st.brightness = store::brightness();
  st.current = g_current;
  st.count = (int)g_stations.size();
  return st;
}

static void panel_play(int idx) {
  ui_select_station(idx);
}

static void panel_toggle() {
  ui_toggle_play();
}

static void panel_volume(int percent) {
  ui_change_volume(percent);
}

static void panel_next(int delta) {
  ui_select_station(g_current + delta);
}

static void panel_add_station(const String& name, const String& url) {
  if (url.length() < 5) return;
  store::custom_add(name, url);
  LOG_PRINTF("[WEB] 已添加自建电台 %s\n", url.c_str());
  /* 直接挂到当前列表末尾, 不在这里联网 (Web 处理器跑在主循环里) */
  RadioStation st;
  st.name = String("[自建] ") + (name.length() ? name : url);
  String lowUrl = url;
  lowUrl.toLowerCase();
  if (lowUrl.indexOf(".m3u8") >= 0) st.hlsUrl = url;   /* V1.0.15: m3u8 自建台走 HLS */
  else st.url = url;
  st.freq = catalog::parse_frequency(st.name.c_str());
  st.votes = 0;
  g_stations.push_back(st);
  ui::set_stations(&g_stations);
  ui::toast("已收藏该电台");
}

/*
 * 搜索与刷新都改成"延迟到主循环执行":
 * Web 处理器就 running 在主循环里, 在里面发网络请求会把界面和音频服务卡住。
 */
static String g_pendingSearch;
static bool  g_pendingReload = false;

static void panel_search(const String& term) {
  if (term.length() < 2) return;
  g_pendingSearch = term;
}

static void panel_reload() {
  g_pendingReload = true;
}

static void panel_do_pending() {
  if (g_pendingSearch.length()) {
    String t = g_pendingSearch;
    g_pendingSearch = "";
    g_searchResults.clear();
    catalog::search(t, g_searchResults);
    LOG_PRINTF("[WEB] 搜索 %s -> %d 个结果\n", t.c_str(), (int)g_searchResults.size());
    ui::toast(String("搜索到 ") + String((int)g_searchResults.size()) + " 个台");
  }
  if (g_pendingReload) {
    g_pendingReload = false;
    /* V1.0.67: 刷新 = 按当前选台编码重新走一遍四层推荐 (本地库 + 必要时补库) */
    diag::set_step(diag::STEP_CATALOG);
    const int keep = g_current;
    ui_select_city(store::city_index());
    if (keep >= 0 && keep < (int)g_stations.size()) play_station(keep);
    ui::toast("目录已刷新");
  }
}

static const std::vector<RadioStation>* panel_stations() { return &g_stations; }
static const std::vector<RadioStation>* panel_search_results() { return &g_searchResults; }

/* ---------------- 启动 ---------------- */
static void draw_splash(const char* line1, const char* line2) {
  lcd.fillScreen(COLOR_BG);
  lcd.fillRoundRect(50, 96, 380, 128, 10, COLOR_PANEL);
  uifont::draw(lcd, 72, 118, line1, COLOR_ACCENT, COLOR_PANEL, 28);
  uifont::draw(lcd, 72, 160, line2, COLOR_TEXT, COLOR_PANEL, 16);
  uifont::draw(lcd, 72, 186, "CityRadio 城市网络收音机", COLOR_TEXT_DIM, COLOR_PANEL, 16);
}

void setup() {
  Serial.begin(115200);
  Serial0.begin(115200);
  delay(300);

  /*
   * 诊断模块先行: 独立日志任务 + IDF 日志转 USB CDC。
   * 必须在任何日志输出之前起来, 否则第一屏日志还是走老路。
   */
  diag::begin();
  diag::set_step(diag::STEP_BOOT);

  /*
   * 任务看门狗只挂空闲任务 (CONFIG_ESP_TASK_WDT_INIT), 业务任务默认不在里面,
   * 所以不需要 (也不能) 再 esp_task_wdt_delete(NULL) —— 那只会刷
   * "E task_wdt: delete_entry(task not found)" 噪声日志。
   * 网络慢路径由音频模块里的 15 秒卡死检测兜底。
   */

  /*
   * 引导程序把镜像写进 app0 后, app0 处于 PENDING_VERIFY。
   * 固件自己不确认的话, 任何一次复位都会被引导程序判定为失败并回滚到 app1
   * (也就是又跳回引导菜单)。开机第一件事就是确认自己可用。
   */
  esp_ota_mark_app_valid_cancel_rollback();

  store::begin();   // 要在打印阶段面包屑之前打开 NVS
  /* V1.0.67: 全国电台数据库落在 SPIFFS (板载 3.5 MB 空闲分区), 不进 flash */
  sdbio::begin();
  battery::begin(); // V1.0.9: 电池采样 GPIO9 (分压 x2.0) + 充电检测

  /*
   * V1.0.69: 不再在开机时调用 fwmenu::arm_next_boot_to_bootloader()。
   *   以前每次启动都把"下一次启动"指回 app1 引导程序, 于是任何一次复位 / 断电再上电
   *   都会落进引导菜单。现在启动分区保持 ota_0 (app0): 正常复位 / 断电后直接进收音机。
   *   想换固件时仍走设置页「重启到引导程序」(ui_reboot_bootloader -> fwmenu::switch_to_bootloader),
   *   由用户手动切到 app1 引导程序。arm_next_boot_to_bootloader() 函数仍保留在 fw_menu.cpp 里。
   */

  LOG_PRINTLN("==============================================");
  LOG_PRINTF(" CityRadio 城市网络收音机 V%s\n", RADIO_VERSION);
  LOG_PRINTLN(" 思路借鉴 leo-radio (github.com/leo0183/leo-radio, MIT)");
  LOG_PRINTF(" 运行槽位: %s   引导程序: %s\n", fwmenu::current_slot(),
             fwmenu::bootloader_installed() ? fwmenu::bootloader_version() : "未安装");
  /* 复位原因: 1=上电 3=软复位 4=panic 5=INT_WDT 6=TASK_WDT 7=WDT 8=深睡 9=掉电(brownout) 11=USB 14=电源毛刺 15=CPU锁死 */
  LOG_PRINTF(" 复位原因: %d\n", (int)esp_reset_reason());
  LOG_PRINTF(" 上次运行停在哪: 阶段 %u / 步骤 %u (NVS), 阶段 %u (RTC)\n",
             (unsigned)store::stage(), (unsigned)store::diag_step(),
             (unsigned)audio::prev_stage());
  LOG_PRINTLN("==============================================");

  lcd.begin();
  lcd.setBrightness((uint8_t)(store::brightness() * 255 / 100));
  draw_splash(RADIO_TITLE_CN, "正在启动...");

  /* Web 控制面板 */
  wifi::PanelApi api;
  api.state = panel_state;
  api.play = panel_play;
  api.toggle = panel_toggle;
  api.volume = panel_volume;
  api.next = panel_next;
  api.add_station = panel_add_station;
  api.search = panel_search;
  api.reload = panel_reload;
  api.stations = panel_stations;
  api.search_results = panel_search_results;
  wifi::set_panel_api(api);

  ui::Callbacks cb;
  cb.select_station = ui_select_station;
  cb.toggle_play = ui_toggle_play;
  cb.change_volume = ui_change_volume;
  cb.select_city = manual_city;
  cb.select_sleep = ui_select_sleep;
  cb.connect_wifi = ui_connect_wifi;
  cb.reboot_bootloader = ui_reboot_bootloader;
  cb.clear_custom = ui_clear_custom;   /* V1.0.15 */
  ui::begin(&lcd, cb);
  ui::set_volume_percent(store::volume());
  ui::set_sleep_minutes(store::sleep_minutes());
  ui::set_brightness_percent(store::brightness());
  ui::set_hls_enabled(store::hls_enabled());

  audio::begin();
  LOG_PRINTF("[GPS] 自动选台=%s\n", ui::gps_follow() ? "开" : "关");
  gps::begin();
  /* V1.0.52r3: 把 NVS 里保存的音量真正应用到音频链路。
     *   之前只把保存值给了 UI (set_volume_percent), 音频侧 s_vol 一直停在
     *   AUDIO_DEFAULT_VOLUME (70), 开机后实际音量与 UI / /api/state 显示的不一致
     *   (板测 V1.0.51 实测: [OUT] 音量=70 而 /api/state 报 55)。 */
  audio::set_volume(store::volume());
  wifi::begin();

  bool net = wifi::connect_saved(WIFI_CONNECT_TIMEOUT_MS);
  /*
   * DNS: 实测有部分域名在设备上解析失败 (同一时刻 PC 正常), 路由器给的
   * DNS 未必靠谱。缺 DNS 就直接换公共 DNS, 有的话也补一个当备用。
   */
  {
    IPAddress d0 = WiFi.dnsIP(0);
    IPAddress d1 = WiFi.dnsIP(1);
    LOG_PRINTF("[WIFI] DNS %s / %s\n", d0.toString().c_str(), d1.toString().c_str());
    if (d0 == IPAddress(0, 0, 0, 0)) {
      WiFi.setDNS(IPAddress(223, 5, 5, 5), IPAddress(119, 29, 29, 29));
      LOG_PRINTLN("[WIFI] DHCP 没给 DNS, 改用公共 DNS");
    } else {
      /* 公共 DNS 放第一位: 实测路由器给的 DNS 偶尔不响应, 公共的更稳 */
      WiFi.setDNS(IPAddress(223, 5, 5, 5), d0);
      String dnsMsg = String("[WIFI] DNS 改为 223.5.5.5 (备用 ") + d0.toString() + ")";
      LOG_PRINTLN(dnsMsg.c_str());
    }
  }
  if (!net) {
    /* 没有网络: 开配置热点, 屏幕上列出可连的热点 */
    wifi::start_ap();
    wifi::scan_start();
    ui::set_wifi_status(false, "", "", 0);
    ui::toast("未连接 Wi-Fi, 正在扫描网络");
    draw_splash(RADIO_TITLE_CN, "请在屏幕上选择 Wi-Fi");
    return;
  }

  ui::set_wifi_status(true, wifi::current_ssid(), wifi::local_ip(), wifi::rssi());

  int ci = store::city_index();
  /* 旧 NVS 或异常值归一为自动定位 */
  if (!(ci == catalog::kSelectNational || catalog::is_province_selection(ci) ||
        catalog::is_local_selection(ci) || (ci > 0 && ci < catalog::city_count()))) {
    ci = catalog::kSelectAuto;
  }

  /* V1.0.67: 开机先把本地库读进 PSRAM (断网也能出结果) */
  sdbio::load();

  draw_splash(RADIO_TITLE_CN, "正在载入电台目录...");
  diag::set_step(diag::STEP_CATALOG);
  g_cityLabel = catalog::selection_label(ci);
  ui::set_city_label(g_cityLabel);
  /* 开机统一走 ui_select_city 的四层推荐 (它会按需补库并落盘) */
  ui_select_city(ci);
  ui::set_stations(&g_stations);

  /* 开机记忆的台号: 若仍在列表里就从那一台开始播 */
  if (!g_stations.empty()) {
    int idx = store::last_station();
    if (idx > 0 && idx < (int)g_stations.size()) play_station(idx);
  } else {
    ui::toast("电台目录载入失败");
  }
}

void loop() {
  /*
   * 日志不再在这里 pump: V1.0.3 的日志只在主循环里送, 主循环一卡
   * (比如卡在一次阻塞的网络读里) 就彻底没输出, 复位表现为"静默"。
   * 现在由 diag 的独立日志任务负责, 主循环卡住也照样有日志。
   */

  /*
   * 触摸/界面事件优先采样 (V1.0.8): 放到主循环最前面, 后面网络或音频
   * 服务稍慢也不会让点击漏采。长阻塞前由 ui_select_city 先 flush 画面。
   */
  ui::loop();

  wifi::loop();
  panel_do_pending();

  /*
   * V1.0.9: 电池采样 (~1s 一次, 内部节流) + 顶栏电量/WiFi 信号状态同步。
   * 每秒检查一次, 状态不变时 ui::set_* 直接返回, 变化才局部重绘顶栏/网络页。
   */
  battery::loop();
  {
    static uint32_t s_statusMs = 0;
    if (millis() - s_statusMs >= 1000) {
      s_statusMs = millis();
      ui::set_battery(battery::valid(), battery::percent(), battery::charging(), battery::full());
      bool wc = wifi::connected();
      ui::set_wifi_status(wc, wc ? wifi::current_ssid() : String(""),
                          wc ? wifi::local_ip() : String(""), wc ? wifi::rssi() : 0);
    }
  }

  /*
   * 城市切换的联网加载 (V1.0.8): 触摸端只记 pending 并立刻切回主界面,
   * 这里先画"正在载入"再阻塞拉目录 (ui_select_city 内部 flush), 完成后再提示。
   */
  int pendingCity = ui::take_pending_city();
  if (pendingCity >= 0) {
    manual_city(pendingCity);
  }
  gps_service();

  audio::service();

  /*
   * 电平表节流到 ~8Hz (V1.0.6): 播放任务每解一帧就改一次电平 (约 25~40ms),
   * 主循环每 10ms 都去刷电平表会让屏幕一直闪。只变化时重绘, 并且限频。
   */
  if (millis() - g_lastLevelMs >= 120) {
    g_lastLevelMs = millis();
    uint8_t lvl = audio::level();
    if (lvl != g_lastLevel) {
      g_lastLevel = lvl;
      ui::set_level(lvl);
      /*
       * V1.0.29 诊断: 电平表读数与实际采样率。
       * level = rms*400 (100 对应 rms=0.25 即 -12 dBFS); 采样率决定 binHz,
       * binHz 错了频带->bin 的映射就会整片错位。
       */
      static uint32_t s_lvlLog = 0;
      if ((++s_lvlLog % 16) == 0) {
        LOG_PRINTF("[LVL] level=%u sr=%lu\n", (unsigned)lvl,
                   (unsigned long)audio::sample_rate());
      }
    }
  }
  ui::set_play_state(audio::state());

  /* V1.0.12: 不再自动换台; 当前台多次重试仍打不开时提示用户手动换台/按播放键重试 */
  if (audio::take_fail_notice()) {
    LOG_PRINTLN("[APP] 当前台无法播放, 已停在当前台等待手动换台");
    ui::toast("该台暂时无法播放，请手动换台");
  }
  {
    String notice;
    if (audio::take_notice(notice)) {
      LOG_PRINTF("[APP] 提示: %s\n", notice.c_str());
      ui::toast(notice);
    }
  }

  /* 定时播放到点 -> 停止播放并深度睡眠 */
  if (g_sleepDeadline && millis() >= g_sleepDeadline) {
    LOG_PRINTLN("[APP] 定时播放结束, 进入深度睡眠");
    audio::stop();
    wifi::disconnect();
    lcd.fillScreen(COLOR_BG);
    lcd.setBrightness(0);
    delay(300);
    esp_deep_sleep_start();
  }

  delay(5);
}
