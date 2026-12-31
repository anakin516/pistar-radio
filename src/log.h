#pragma once

#include <Arduino.h>

/*
 * ============================================================================
 * 双通道日志 + 非阻塞输出
 * ----------------------------------------------------------------------------
 * 本终端的 ESP32-S3 板上有两个 USB 出口, 串口日志必须两路同时输出,
 * 否则用户插错口时会以为"设备没反应":
 *
 *   Serial   -> USB CDC (USB Serial/JTAG)  插板子原生 USB 口, Windows 显示为 COMx
 *   Serial0  -> UART0 (GPIO43 TX / GPIO44 RX)  插板子 UART 口, 经 CH340 桥显示为 COMx
 *
 * platformio.ini 中通过 -DARDUINO_USB_CDC_ON_BOOT=1 使 Serial 指向 HWCDC,
 * 此时 core 会把 UART0 的全局实例改名为 Serial0 (两者互斥, 不会冲突)。
 *
 * 【重要教训: 日志绝不能阻塞】
 * V1.0.1 实机抓到的复位就是这个原因:
 *   以前 log_puts() 直接 Serial.print() + Serial0.print() (阻塞写)。
 *   UART0 那路没人读时 TX 缓冲写满, core 就在 FIFO 满上自旋,
 *   CPU0 空闲任务被饿死 -> 任务看门狗复位 (复位原因 7);
 *   而 panic 回溯只打到 UART0 (此时也卡住了), 于是 USB CDC 上表现为"静默复位"。
 * 现在改成: log_puts() 只往内存环形缓冲里塞, 由 log_pump()
 * 按"当前送得出去的量"慢慢送出去, 谁都不阻塞。
 *
 * 【V1.0.4】log_pump() 改由 diag 模块的独立日志任务调用, 不再挂在主循环上:
 *   V1.0.3 的日志只在 loop() 里送, 主循环一旦卡住 (比如卡在一次阻塞的网络读里)
 *   就彻底没有输出, 复位看起来像"静默"。独立任务保证主循环死了日志还在走。
 * ============================================================================
 */

void log_puts(const char* s);
void log_writef(const char* fmt, ...);
void log_pump(void);          // 主循环中调用: 把缓冲里的日志送到两路串口
uint32_t log_dropped();       // 因缓冲写满被丢弃的字节数 (诊断用)

#define LOG_PRINT(s) \
  do { log_puts(s); } while (0)

#define LOG_PRINTLN(s) \
  do { log_puts(s); log_puts("\n"); } while (0)

#define LOG_PRINTF(...) \
  do { log_writef(__VA_ARGS__); } while (0)
