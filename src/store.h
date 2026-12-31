#pragma once

#include <Arduino.h>

/*
 * 本地参数存储 (ESP32 NVS)
 *
 * Wi-Fi 凭据刻意与 Pi-Star 终端固件共用同一个命名空间和键名
 * (ns "wifi", key "ssid" / "pass" / "appw"),
 * 这样两个固件任意一个配好的网络, 另一个开机就能直接连上。
 */
namespace store {

void begin();

/* ---- Wi-Fi ---- */
bool   load_wifi(String& ssid, String& pass);
void   save_wifi(const String& ssid, const String& pass);
void   clear_wifi();
String ap_password();
void   set_ap_password(const String& pwd);

/* ---- 收音机设置 ---- */
uint16_t city_index();           // 0 = 自动定位, 1..125 = 城市, 200..233 = 省级, 234 = 国家级, 235..268 = 本省市台 (V1.0.14)
void     set_city_index(uint16_t v);
bool gps_follow();    // 默认关
void set_gps_follow(bool on);

uint8_t volume();                // 10..100
void    set_volume(uint8_t v);
uint8_t brightness();            // 25/50/75/100
void    set_brightness(uint8_t v);
uint16_t bat_droop();            // 电池负载压降补偿 (mV), 0 = 未记录
void     set_bat_droop(uint16_t mv);
uint16_t sleep_minutes();        // 0 = 不定时
void    set_sleep_minutes(uint16_t v);
bool     hls_enabled();          // V1.0.15: 设置页「HLS 播放」开关, 默认 true
void     set_hls_enabled(bool on);
int     last_station();
void    set_last_station(int v);
String  last_url();
void    set_last_url(const String& s);
String  last_name();
void    set_last_name(const String& s);

/* ---- V1.0.67: 行政区划识别结果缓存 (GPS 无定位 / 开机时先用上次的结果) ----
 * 只加新键, 不动 city / cityv 的迁移逻辑。 */
int      region_city();            /* 上次识别出的地级索引, -1 = 无 */
void     set_region_city(int v);
uint32_t region_ts();              /* 上次识别的毫秒时间戳 (NVS 计数, 仅用于判新旧) */
void     set_region_ts(uint32_t v);

/* ---- 阶段面包屑 ----
 * 上一次运行停在哪一步 (1=启动 2=Wi-Fi 4=开始播放 5=建连 6=读响应头
 * 7=首个音频帧 8=解码中 9=切采样率 10=写I2S 11=重连 12=目录).
 * 用 NVS 存, 复位后一定读得到 (RTC_NOINIT 在看门狗复位后不可靠)。 */
uint32_t stage();
void     set_stage(uint32_t v);

/* ---- 诊断步骤号 (V1.0.4) ----
 * 细粒度步骤: 播放链路每一步都会更新, 复位后开机直接看到"死在哪一步"。
 * 与 stage 并存 (stage 是粗粒度阶段, dstep 是细粒度步骤)。 */
uint32_t diag_step();
bool     set_diag_step(uint32_t v);   // NVS 没就绪时返回 false, 调用方稍后重试

/* ---- 自建电台 (网页控制面板里添加, 参考 MiniWebRadio 的 stations.csv) ---- */
int     custom_count();
String  custom_name(int i);
String  custom_url(int i);
void    custom_add(const String& name, const String& url);
void    custom_remove(int i);
void    custom_clear();

} // namespace store
