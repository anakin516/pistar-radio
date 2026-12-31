#pragma once

#include <Arduino.h>
#include <vector>

#include "catalog.h"

/*
 * Wi-Fi 管理 (STA 连接 / 扫描 / 配置热点 + 配网页面)
 */
namespace wifi {

void   begin();
bool   connect_saved(uint32_t timeoutMs);
bool   connect(const String& ssid, const String& pass, uint32_t timeoutMs);
void   disconnect();

void   start_ap();
void   stop_ap();
bool   ap_active();
String ap_ssid();
String ap_ip();

bool   connected();
String local_ip();
int    rssi();
String current_ssid();

/* 异步扫描 (界面不卡) */
int    scan_start();
int    scan_poll();                 // -1 进行中 / -2 失败 / >=0 网络数
int    scan_count();
String scan_ssid(int i);
int    scan_rssi(int i);
bool   scan_open(int i);

void   loop();                     // 断线重连 + 配网页面服务
void   serve();                     // 处理配网页面请求

/* ---- Web 控制面板 ----
 * 这块板子没有旋钮, 手机浏览器是最顺手的遥控器。
 * 做法借鉴 jradio / MiniWebRadio / AtlasCube / ESP32-Radio-Internet-Streamers:
 * 设备自己开一个网页, 手机连同一个 Wi-Fi 打开就能选台、搜索、收藏、调音量。
 */
struct PanelState {
  String station;      // 当前电台名
  String status;       // 播放状态文字
  String city;         // 当前城市
  int    volume = 0;
  int    brightness = 0;  // V1.0.9: 屏幕亮度百分比 (25/50/75/100)
  int    current = -1;  // 当前台在列表里的下标
  int    count = 0;     // 台数
  /* V1.0.52r4: 供脚本区分 暂停 / 错误 / 播放中 (/api/state 末尾追加这两个字段) */
  bool   paused = false;   // 用户主动暂停
  int    player_state = 0; // 0=待播放 1=正在连接 2=播放中 3=重连中 4=无法播放
};

struct PanelApi {
  PanelState (*state)() = nullptr;
  void (*play)(int index) = nullptr;
  void (*toggle)() = nullptr;
  void (*volume)(int percent) = nullptr;
  void (*next)(int delta) = nullptr;
  void (*add_station)(const String& name, const String& url) = nullptr;
  void (*search)(const String& term) = nullptr;
  void (*reload)() = nullptr;
  const std::vector<RadioStation>* (*stations)() = nullptr;
  const std::vector<RadioStation>* (*search_results)() = nullptr;
};

void set_panel_api(const PanelApi& api);

} // namespace wifi
