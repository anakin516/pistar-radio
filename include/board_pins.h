#pragma once

/*
 * 开发板引脚方案 (board profile)
 * ------------------------------------------------------------------
 * LCDWIKI ES3C40P 4.0 寸 ESP32-S3 IPS 显示模块
 *   - ESP32-S3 双核 / 16MB Flash / 8MB OPI PSRAM (N16R8)
 *   - ST7796S 320x480 SPI4 IPS + FT6336U 电容触摸 (I2C 0x38)
 *   - TF 卡槽 / WS2812 / ES8311 音频 + FM8002E 功放
 *
 * 引脚依据: LCDWIKI 官方引脚分配表 + 官方用户手册 (ES3C40P User Manual
 * CR2025-MI6875), 2026-12 核实。音频部分与 Pi-Star 终端工程一致。
 */

#include <Arduino.h>

#if defined(BOARD_LCDWIKI_ES3C40P)

#define BOARD_PROFILE_NAME      "LCDWIKI ES3C40P 4.0\""

// ---------------- 屏幕 (SPI2) ----------------
#define PIN_TFT_SCLK            12
#define PIN_TFT_MOSI            11
#define PIN_TFT_MISO            13
#define PIN_TFT_CS              10
#define PIN_TFT_DC              46
#define PIN_TFT_RST             -1     // 与 ESP32-S3 EN 共用复位, 用板载 RESET 键
#define PIN_TFT_BL              45     // 高电平点亮
#define PIN_TFT_BL_PWM          true

// ---------------- 触摸 (与 ES8311 共用 I2C0) ----------------
#define PIN_TP_SDA              16
#define PIN_TP_SCL              15
#define PIN_TP_INT              17
#define PIN_TP_RST              18
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            80000000
#define LCD_BACKLIGHT_ON        HIGH

// ---------------- 音频 (ES8311 + FM8002E) ----------------
// 官方引脚表: I2S MCLK / BCLK / DOUT / LRCK / DIN = IO4 / IO5 / IO6 / IO7 / IO8
//
// 注意: 官方引脚表的 "DOUT/DIN" 是站在 ES8311 一侧命名的, 直接照抄会把
// MCU 的 DOUT 接到 codec 的 ADC 输出上 (V1.0.5 实机无声的根因)。按实际网络名:
//   GPIO8 = I2S_DI  -> ES8311 pin9 DSDIN  (DAC 输入, 喇叭播放通路) => MCU DOUT
//   GPIO6 = I2S_DO  -> ES8311 pin7 ASDOUT (ADC 输出, 麦克风通路)   => MCU DIN
// LCDWIKI 板卡说明也确认: "sound goes out on GPIO8 and the microphone comes in on GPIO6"。
#define PIN_I2S_MCLK            4
#define PIN_I2S_BCLK            5
#define PIN_I2S_DOUT            8      // MCU DOUT -> ES8311 DSDIN (pin9, 播放)
#define PIN_I2S_LRCK            7
#define PIN_I2S_DIN             6      // ES8311 ASDOUT (pin7, 录音) -> MCU DIN, 本固件不用
#define PIN_AUDIO_EN            1      // FM8002E SHUTDOWN, 低电平使能
#define AUDIO_EN_ACTIVE_LOW     1
// ES8311 与触摸共用 I2C0 (SDA=16 / SCL=15), 地址 0x18
#define ES8311_I2C_ADDRESS      0x18

// ---------------- 电池 ----------------
#define PIN_BAT_ADC             9
#define BAT_ADC_DIVIDER         2.0f
#define PIN_CHG_DETECT          2

// ---------------- GPS (中科微 ATGM336H, UART NMEA 0183) ----------------
// 模块 TX -> IO21 (UART1 RX); UART1 的 TX 不接 (只收不发)
// 串口参数 9600 8N1, 3.3V TTL; VCC 按模块规格供电, GND 与板子共地
#define PIN_GPS_RX             21
#define GPS_UART_BAUD          9600

#elif defined(BOARD_WAVESHARE_S3_35)

#define BOARD_PROFILE_NAME      "Waveshare ESP32-S3-Touch-LCD-3.5"

#define PIN_TFT_SCLK            5
#define PIN_TFT_MOSI            1
#define PIN_TFT_MISO            2
#define PIN_TFT_CS              -1
#define PIN_TFT_DC              3
#define PIN_TFT_RST             -1
#define PIN_TFT_BL              6
#define PIN_TFT_BL_PWM          true

#define PIN_TP_SDA              8
#define PIN_TP_SCL              7
#define PIN_TP_INT              -1
#define PIN_TP_RST              -1
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            80000000
#define LCD_BACKLIGHT_ON        LOW

#define PIN_I2S_MCLK            -1
#define PIN_I2S_BCLK            -1
#define PIN_I2S_DOUT            -1
#define PIN_I2S_LRCK            -1
#define PIN_I2S_DIN             -1
#define PIN_AUDIO_EN            -1
#define AUDIO_EN_ACTIVE_LOW     0
#define ES8311_I2C_ADDRESS      0x18

#define PIN_BAT_ADC             -1
#define BAT_ADC_DIVIDER         2.0f
#define PIN_CHG_DETECT          -1

// GPS: 该板型没有空出来的 IO, 关闭 GPS 功能 (-1 = 不开 UART1)
#define PIN_GPS_RX             -1
#define GPS_UART_BAUD          9600

#else
#error "请在 platformio.ini 的 build_flags 中指定一个开发板方案, 例如 -DBOARD_LCDWIKI_ES3C40P"
#endif

// ---------------- 屏幕几何 (横屏 480x320) ----------------
#define SCREEN_WIDTH            480
#define SCREEN_HEIGHT           320
