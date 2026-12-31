#pragma once

#include <stdint.h>

/*
 * GPS 接收模块 (NMEA 0183)
 * ------------------------------------------------------------------
 * 硬件: 中科微 ATGM336H (UART NMEA 0183, 默认 9600 8N1, 3.3V TTL)
 *   模块 TX -> 板子 IO21 (UART1 RX), GND 共地, VCC 按模块规格供电
 *   UART1 TX 不接 (只收不发), 串口参数 9600 8N1
 *
 * 解析 GGA / RMC 两种语句:
 *   - 校验和 ($xxx*hh) 必须正确, 错的整帧丢掉
 *   - 经纬度必须是「度 + 分」格式 (ddmm.mmmm / dddmm.mmmm), 半球 N/S/E/W
 *   - GGA 的定位质量 (field 6) 必须是 1~5 (有效定位), 0 = 无效
 *   - RMC 的状态位 (field 2) 必须是 A (有效), V = 无效
 *   - 卫星数取自 GGA field 7
 *   - 15 秒内没有新的有效定位 -> 状态变成「信号过期」(Stale)
 *
 * 独立轻量 FreeRTOS 任务: 只读串口 + 解析, 不碰 UI / 触摸 / 音频 / 网络。
 * 读结果用临界区拷贝, 主循环随时可以取, 不会阻塞。
 *
 * 与 Aviation Radar 工程的 gps_receiver.cpp 思路一致, 但代码各自独立
 * (本工程不查机场, 坐标交给 catalog::nearest_city 判最近城市)。
 */
namespace gps {

enum class State {
  Unavailable = 0,   /* GPS 模块没起来 (UART 打开失败 / 任务没建起来) */
  NoData,            /* 一帧 NMEA 都没收到 (没接模块, 或 TX/RX 接反) */
  NoFix,             /* 收到数据, 但还没有有效定位 (还在搜星) */
  Stale,             /* 曾经定位成功, 但超过 15 秒没有新的有效定位 */
  Fixed              /* 当前有有效定位 */
};

struct Reading {
  State state = State::Unavailable;
  int satellites = -1;    /* GGA 里的卫星数, -1 = 未知 */
  float lat = 0, lon = 0;
  uint32_t sampleMs = 0;  /* 最近一次**有效定位**的时间戳 (millis) */
};

/* 启动 UART1 + GPS 任务; 没有模块时也必须安全返回 (状态 = NoData) */
void begin();

/* 取当前读数 (非阻塞, 临界区拷贝) */
Reading read();

/* 状态的中文短文案 (给界面用) */
const char* state_text(State s);

}  // namespace gps
