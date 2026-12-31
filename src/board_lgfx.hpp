#pragma once

/*
 * LovyanGFX v1 板级配置 (ESP32-S3 + ST7796S + FT6336U)
 * 引脚来源: include/board_pins.h (LCDWIKI ES3C40P 官方引脚表)
 *
 * 依赖已核实的 LovyanGFX v1 API:
 *   - lgfx::Bus_SPI            : spi_host / pin_sclk / pin_mosi / pin_miso / pin_dc
 *   - lgfx::Panel_ST7796       : 320x480 SPI4 IPS
 *   - lgfx::Touch_FT5x06       : FT6236 / FT6336U, I2C 0x38
 *   - lgfx::Light_PWM          : 背光调光 (invert=false 表示 高电平点亮)
 */

#include <Arduino.h>
#include <LovyanGFX.hpp>
#include "board_pins.h"

class LGFX : public lgfx::LGFX_Device {
  lgfx::Bus_SPI     _bus_spi;
  lgfx::Panel_ST7796 _panel;
  lgfx::Touch_FT5x06 _touch;

  static lgfx::ILight* make_backlight() {
    auto bl = new lgfx::Light_PWM();
    auto cfg = bl->config();
    cfg.pin_bl      = PIN_TFT_BL;
    cfg.freq       = 12000;
    cfg.pwm_channel = 7;
    cfg.offset     = 0;
    cfg.invert     = false;     // 本板高电平点亮
    bl->config(cfg);
    return bl;
  }

public:
  LGFX() {
    // ---------------- SPI 总线 ----------------
    {
      auto cfg = _bus_spi.config();
      cfg.spi_host   = LCD_SPI_HOST;
      cfg.pin_sclk   = PIN_TFT_SCLK;
      cfg.pin_mosi   = PIN_TFT_MOSI;
      cfg.pin_miso   = PIN_TFT_MISO;
      cfg.pin_dc     = PIN_TFT_DC;
      cfg.spi_mode   = 0;
      cfg.spi_3wire  = false;    // 四线 SPI (使用 MISO)
      cfg.freq_write = LCD_SPI_FREQ;
      cfg.freq_read  = 16000000;
      cfg.use_lock   = true;
      _bus_spi.config(cfg);
    }

    // ---------------- 面板 ----------------
    {
      auto cfg = _panel.config();
      cfg.pin_cs           = PIN_TFT_CS;
      cfg.pin_rst          = PIN_TFT_RST;
      cfg.memory_width     = 320;
      cfg.memory_height    = 480;
      cfg.panel_width      = 320;
      cfg.panel_height     = 480;
      cfg.offset_rotation  = 0;
      cfg.dummy_read_pixel = 8;
      cfg.readable         = true;
      cfg.invert           = true;    // IPS 需要 inversion
      cfg.rgb_order        = false;   // BGR
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = false;
      _panel.config(cfg);
      _panel.setRotation(1);          // 横屏: 480x320
      _panel.light(make_backlight());
    }

    // ---------------- 触摸 (FT6336U) ----------------
    // 重要: FT6336U 的原始坐标是面板原生方向的 320x480, 不是旋转后的 480x320。
    //       之前把 y_max 写成 239 会把触摸范围截断到屏幕上半部, 导致底部
    //       标签栏(含 SYSTEM)永远点不到。这里必须填原生范围。
    {
      auto cfg = _touch.config();
      cfg.x_min           = 0;
      cfg.x_max           = 319;
      cfg.y_min           = 0;
      cfg.y_max           = 479;
      // INT 脚在本板的电平/时序与驱动假定不一致会导致读不到触摸,
      // 改为 -1 纯 I2C 轮询: 每次 loop 读一次, 可靠且开销可忽略。
      cfg.pin_int         = -1;
      cfg.pin_rst         = PIN_TP_RST;
      cfg.pin_sda         = PIN_TP_SDA;
      cfg.pin_scl         = PIN_TP_SCL;
      cfg.i2c_addr        = TP_I2C_ADDRESS;
      cfg.i2c_port        = 0;
      cfg.freq            = TP_I2C_FREQUENCY;
      // 面板 setRotation(1) 后, 驱动会自动按 rotation 做坐标旋转;
      // offset_rotation 保持 0。若坐标方向仍不对, 在此处改 1/2/3 微调。
      cfg.offset_rotation = 0;
      cfg.bus_shared      = false;
      _touch.config(cfg);
    }

    setPanel(&_panel);
    panel()->setBus(&_bus_spi);
    panel()->touch(&_touch);
  }

  /*
   * 屏幕显示 180° 翻转: 横屏 rotation 1 <-> 3。
   * 只旋转面板, 触摸 offset_rotation 永远保持 0: LovyanGFX 的
   * convertRawXY() 会读取面板旋转角(_internal_rotation)自动换算触摸坐标,
   * 因此显示与触摸始终一致。(V0.5.3 的"触摸旋转"单独改 offset_rotation,
   * 会让触摸坐标与显示错位, 表现为触摸失灵, V0.5.4 已移除并复位。)
   */
  void setDisplayFlip(bool flip) {
    setRotation(flip ? 3 : 1);
  }
};
