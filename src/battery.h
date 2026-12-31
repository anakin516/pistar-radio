#pragma once

#include <Arduino.h>

/*
 * 电池电量检测 (LCDWIKI ES3C40P) —— 移植自 Pi-Star 终端固件 battery 模块
 * ------------------------------------------------------------------
 * 硬件:
 *   BAT+ -- R14 200K --+-- R15 200K -- GND
 *                     BAT_ADC (GPIO9), 并联 C16 100nF 滤波
 *   分压比 200K/200K => 电池电压 = 引脚电压 x 2.0。
 *   TP4054 充电, CHRG 状态脚可选飞线到 PIN_CHG_DETECT (GPIO2, 低=充电)。
 *
 * 算法要点 (沿用终端 V0.11.3):
 *   - 每 1s 采样 32 次去极值平均, 峰值保持抑制 WiFi/LCD 负载造成的瞬间跌落;
 *   - 放电时电量只降不升, 充电时爬升限速 1%/5min;
 *   - 充电判定: 硬件 CHRG 脚 / 恒压端电压 >=4.18V 保持 10s / 端电压跃升 >=100mV
 *     保持 30s / USB 主机枚举; 峰值跌落 >=35mV 保持 4s 判定充电结束;
 *   - 负载压降补偿: 有外部电源时记录静置电压锚点, 拔线后测量并补偿压降
 *     (默认 200mV, 范围 30~600mV, 实测值存 NVS "droop");
 *   - 满电判定: 外部电源在位 + 电量 100% + 端电压 >=4.18V 持续 30s。
 *
 * 无电池/超范围时 valid()=false, 界面显示 "—"。
 */
namespace battery {

void  begin();
void  loop();        // 在主循环中调用, 内部每 ~1s 采样一次

bool  valid();       // 电量有效 (存在电池且已过初始稳定)
float voltage();     // 有效端电压 (V, 已补偿负载压降), 无效返回 0
float raw_voltage(); // 原始端电压 (V, 未补偿), 无效返回 0
int   droop_mv();    // 当前负载压降补偿量 (mV)
int   percent();     // 0..100, 无效返回 -1
bool  charging();    // 判定正在充电/外接电源
bool  full();        // 外部电源在位且电池已充满

} // namespace battery
