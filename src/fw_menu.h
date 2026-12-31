#pragma once

#include <Arduino.h>

/*
 * 固件切换 (与 Pi-Star 终端固件共用同一套 OTA 机制)
 *
 * 本机的多固件方案:
 *   app0 (ota_0, 0x10000)  业务固件 (Pi-Star 终端 / 网络收音机)
 *   app1 (ota_1, 0x650000) TF 卡引导程序
 * 引导程序从卡上选 .bin -> 写 app0 -> 改 otadata -> 重启。
 * 业务固件运行在 app0 时无法安全改写自己, 所以"换固件"只能切到 app1 的引导程序,
 * 再由引导程序把目标固件写进 app0。
 */
namespace fwmenu {

bool        bootloader_installed();
const char* bootloader_version();
const char* current_slot();
bool        switch_to_bootloader(char* msg, size_t msglen);
bool        arm_next_boot_to_bootloader();   // 只设置"下次启动回引导界面", 本次运行不受影响

} // namespace fwmenu
