#pragma once

/*
 * 全国电台数据库的落盘与增量更新 (Arduino / SPIFFS 侧)
 *
 * 纯逻辑 (记录结构 / 磁盘格式 / 分类 / 推荐) 在:
 *   station_db.h/.cpp  station_classify.h/.cpp  region.h/.cpp  recommend.h/.cpp
 * 这些文件不依赖 Arduino, 可以在主机上原生编译做模拟坐标测试。
 * 本文件只负责: 挂 SPIFFS、读库到 PSRAM、从网络按省增量补齐、落盘。
 *
 * 存储位置: SPIFFS 上的 /stations.bin (板载 3.5 MB 空闲分区)。
 *   - 不进 flash, 不动分区表;
 *   - 数据库是独立数据文件, 与主程序代码分离, 后续可单独更新。
 *
 * 音频安全: 本文件的所有函数都只在主循环 (优先级 1) 里被调用,
 *   绝不进播放任务 (5) / 输出任务 (6) / HLS 任务 (3)。
 */

#include <Arduino.h>

#include "station_db.h"

namespace sdbio {

struct Stats {
  int total = 0;         /* 库内记录数 */
  int tv = 0;            /* 因电视伴音被拒 */
  int emptyName = 0;     /* 因空台名被拒 */
  int noStream = 0;      /* 因没有可播地址被拒 */
  int dead = 0;          /* 因 lastcheckok=0 被拒 */
  int merged = 0;        /* 同台 MP3/HLS 合并 */
  int dupName = 0;       /* 纯重复 */
  int badJson = 0;       /* JSON 解析失败 */
  int overflow = 0;      /* 库满被拒 */
  uint32_t provMask = 0;
  bool national = false;
  uint32_t fileBytes = 0;
  uint32_t poolBytes = 0;
};

/* 挂载 SPIFFS (只调一次)。失败返回 false, 之后所有函数安全空转。 */
bool begin();
bool mounted();
/* 库是否已经读过 (读过哪怕是空库也算, 避免每次都重读) */
bool loaded();

/* 读 /stations.bin 到 PSRAM。文件不存在返回 false (不是错误, 首次开机就是没有)。 */
bool load();
/* 脏了才写盘。写失败返回 false。 */
bool save();
void markDirty();

int  count();
const sdb::Rec* recs();
uint32_t provMask();
bool hasProv(int prov);
bool hasNational();
void clear();
const Stats& stats();

/* 从 Radio Browser 按省补齐 (state=<省英文名>, limit=RADIO_DB_FETCH_LIMIT)。
 * 返回新增+合并的条数; -1 = 网络/解析失败 (调用方应保持原列表不动)。 */
int ingestProvince(int prov);
/* 补国家级 (name=CNR + name=CRI)。返回新增+合并条数; -1 = 失败。 */
int ingestNational();

}  // namespace sdbio
