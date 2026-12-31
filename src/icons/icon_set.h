/* 自动生成, 请勿手工修改 —— 由 tools/gen_icons.py 生成 */
#pragma once
#include <stdint.h>

/* 32x32 抗锯齿图标 (8-bit alpha 灰度, 0=透明 255=不透明) */
enum {
    IC_PREV = 0,
    IC_NEXT = 1,
    IC_PLAY = 2,
    IC_PAUSE = 3,
    IC_LIST = 4,
    IC_GEAR = 5,
    IC_SPEAKER = 6,
    IC_BATTERY = 7,
    IC_HOME = 8,
    IC_BUFFER = 9,
    IC_ALERT = 10,
    IC_MINUS = 11,
    IC_PLUS = 12,
    IC_COUNT = 13
};

#define ICON_SIZE 32

extern const uint8_t  ui_icon32_bits[];
extern const uint16_t ui_icon32_offset[IC_COUNT + 1];
