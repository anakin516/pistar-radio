#pragma once

#include <Arduino.h>
#include <vector>

#include "audio.h"
#include "catalog.h"
#include "board_lgfx.hpp"

/*
 * 界面: 触摸式 FM 刻度盘 + 电台列表 + 设置 + 网络 + 软键盘
 * 交互思路借鉴 leo-radio (FM 刻度盘 + 频率读数 + 城市电台), 但本板没有物理按键,
 * 全部改成触摸操作。
 */
namespace ui {

struct Callbacks {
  void (*select_station)(int idx) = nullptr;
  void (*toggle_play)() = nullptr;
  void (*change_volume)(int percent) = nullptr;
  void (*select_city)(int idx) = nullptr;
  void (*select_sleep)(int minutes) = nullptr;
  void (*connect_wifi)(const String& ssid, const String& pass) = nullptr;
  void (*reboot_bootloader)() = nullptr;
  void (*clear_custom)() = nullptr;      // V1.0.15: 设置页「清除自建电台」
};

void begin(LGFX* gfx, Callbacks cb);

void set_stations(const std::vector<RadioStation>* st);   /* V1.0.65: 指针, 不复制电台表 */
void set_current(int idx);
void set_city_label(const String& label);
void set_city_selection(int sel);       // V1.0.13: 恢复城市/省份选中高亮 (省级无台回滚用)
void set_wifi(bool connected, const String& ssid, const String& ip);
void set_wifi_status(bool connected, const String& ssid, const String& ip, int rssi);  // V1.0.9
void set_battery(bool valid, int pct, bool charging, bool full);                        // V1.0.9
void set_brightness_percent(int percent);                                               // V1.0.9
void set_level(uint8_t lvl);
void set_volume_percent(int percent);
void set_sleep_minutes(int minutes);
bool gps_follow();
void set_gps_follow(bool on);
void set_gps_status(const String& status);
bool can_auto_tune();
void set_hls_enabled(bool on);        // V1.0.15: 设置页 HLS 开关显示同步
void set_play_state(audio::PlayerState st);
void set_paused(bool paused);          // V1.0.21: 暂停状态显示 (与"还没播"区分)
void set_message(const String& msg);      // 底部提示条
void toast(const String& msg);            // 短暂提示 (3 秒)
void set_loading(const String& msg);      // 状态行暂时显示"正在载入..." (空串恢复播放状态)
void flush();                             // 立即把待重绘内容画到屏上 (长阻塞前调用)
int  take_pending_city();                 // 取走触摸选中的待加载城市索引, 没有返回 -1

void loop();

} // namespace ui
