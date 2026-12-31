#include "gps_receiver.h"

#include <Arduino.h>
#include <string.h>

#include "board_pins.h"
#include "log.h"
#include "radio_config.h"

/*
 * GPS 接收 (NMEA 0183) —— 独立任务, 不阻塞 UI / 触摸 / 音频 / 联网。
 *
 * 数据流:
 *   UART1 (GPIO21, 9600 8N1) -> 任务里逐字节喂给解析器 -> 解析出有效定位
 *   -> 临界区写进 published -> 主循环随时 gps::read() 取走。
 *
 * 没接模块时: 串口读不到任何字节 -> frames = 0 -> 状态 NoData,
 * 全程不崩、不误选城市。
 */
namespace gps {
namespace {

constexpr uint32_t kFreshMs = GPS_FRESH_MS;     /* 15 秒新鲜度 */
constexpr size_t   kLineMax = 96;

portMUX_TYPE gLock = portMUX_INITIALIZER_UNLOCKED;
Reading gPublished;

bool decimalDigit(char c) { return c >= '0' && c <= '9'; }

int hexDigit(char c) {
  if (decimalDigit(c)) return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

/*
 * 解析「度 + 分」形式的坐标:
 *   纬度 "3806.842,N" -> 38 + 6.842/60 = 38.114 度
 *   经度 "11441.796,E" -> 114 + 41.796/60 = 114.697 度
 * 非法格式一律返回 false (不猜、不四舍五入成 0)。
 */
bool parseCoordinate(const char* s, char hemi, bool latitude, float& out) {
  if (!s || !*s || !hemi) return false;
  const int degDigits = latitude ? 2 : 3;
  const char neg = latitude ? 'S' : 'W';
  const char pos = latitude ? 'N' : 'E';
  if (hemi != neg && hemi != pos) return false;

  int deg = 0;
  for (int i = 0; i < degDigits; ++i) {
    if (!decimalDigit(s[i])) return false;
    deg = deg * 10 + (s[i] - '0');
  }
  const char* p = s + degDigits;
  if (!decimalDigit(p[0]) || !decimalDigit(p[1])) return false;
  double minutes = 10.0 * (p[0] - '0') + (p[1] - '0');
  p += 2;
  if (*p) {
    if (*p++ != '.' || !decimalDigit(*p)) return false;
    double place = 0.1;
    while (decimalDigit(*p)) {
      minutes += (*p++ - '0') * place;
      place *= 0.1;
    }
  }
  if (*p) return false;                    /* 后面还有东西 -> 格式不对 */
  const int limit = latitude ? 90 : 180;
  if (deg > limit || (deg == limit && minutes > 0)) return false;
  if (minutes >= 60.0) return false;
  out = (hemi == neg ? -1.0f : 1.0f) * (float)(deg + minutes / 60.0);
  return true;
}

/* 一台接收机的解析状态 (只在 GPS 任务里用, 不用加锁) */
struct Receiver {
  char line[kLineMax];
  unsigned used = 0;
  unsigned frames = 0;     /* 校验和正确的 GGA/RMC 帧数 */
  unsigned bad = 0;        /* 校验和错 / 格式错的帧数 */
  bool collecting = false;

  bool fixed = false;
  bool hadFix = false;
  bool stale = false;
  float lat = 0, lon = 0;
  int satellites = -1;
  uint32_t fixMs = 0;      /* 最近一次有效定位时间 */
  uint32_t satMs = 0;      /* 最近一次拿到卫星数的时间 */

  void parse(uint32_t now) {
    char* star = strchr(line, '*');
    if (!star || strlen(star + 1) != 2) { ++bad; return; }
    uint8_t sum = 0;
    for (char* p = line; p != star; ++p) sum ^= (uint8_t)*p;
    if (hexDigit(star[1]) != (sum >> 4) || hexDigit(star[2]) != (sum & 0x0F)) { ++bad; return; }
    *star = 0;

    char* f[20];
    int n = 0;
    f[n++] = line;
    for (char* p = line; *p && n < 20; ++p) {
      if (*p == ',') { *p = 0; f[n++] = p + 1; }
    }
    if (strlen(f[0]) < 5) return;
    const bool gga = (strcmp(f[0] + 2, "GGA") == 0);
    const bool rmc = (strcmp(f[0] + 2, "RMC") == 0);
    if (!gga && !rmc) return;
    if (n < (gga ? 9 : 8)) { ++bad; return; }

    if (gga) {
      /* 卫星数: field 7, 缺省当作未知 (-1) */
      int count = 0;
      const char* sv = f[7];
      if (strlen(sv) > 2) { ++bad; return; }
      if (*sv) {
        for (const char* c = sv; *c; ++c) {
          if (!decimalDigit(*c)) { ++bad; return; }
          count = count * 10 + (*c - '0');
        }
        satellites = count;
      } else {
        satellites = -1;
      }
      satMs = now;
    }
    ++frames;

    /* 有效性: GGA 用定位质量 (1~5), RMC 用状态位 A */
    bool ok = false;
    if (gga) {
      ok = (strlen(f[6]) == 1 && strchr("12345", f[6][0]) != nullptr);
    } else {
      ok = (strcmp(f[2], "A") == 0);
      /* RMC 模式位 (field 13): N = 数据无效, 仅接受实际定位模式 A/D/F/R/P */
      if (ok && n >= 13 && *f[12] && (strlen(f[12]) != 1 || !strchr("ADFRP", f[12][0]))) ok = false;
    }
    if (!ok) {
      fixed = false;
      return;
    }

    const int iLat = gga ? 2 : 3;
    float a = 0, b = 0;
    if (strlen(f[iLat + 1]) != 1 || strlen(f[iLat + 3]) != 1 ||
        !parseCoordinate(f[iLat], f[iLat + 1][0], true, a) ||
        !parseCoordinate(f[iLat + 2], f[iLat + 3][0], false, b)) {
      ++bad;
      return;
    }
    lat = a;
    lon = b;
    fixMs = now;
    fixed = hadFix = true;
    stale = false;
  }

  void feed(char c, uint32_t now) {
    if (c == '$') { collecting = true; used = 0; return; }
    if (!collecting) return;
    if (c == '\r' || c == '\n') {
      collecting = false;
      line[used] = 0;
      parse(now);
      return;
    }
    if ((unsigned char)c < 32 || (unsigned char)c > 126 || used >= kLineMax - 1) {
      collecting = false;
      ++bad;
      return;
    }
    line[used++] = c;
  }

  Reading poll(uint32_t now) {
    Reading r;
    if (hadFix && (now - fixMs) >= kFreshMs) {
      fixed = false;
      stale = true;
      hadFix = false;
    }
    if (satellites >= 0 && (now - satMs) >= kFreshMs) satellites = -1;

    if (fixed) {
      r.state = State::Fixed;
      r.lat = lat;
      r.lon = lon;
      r.sampleMs = fixMs;
    } else if (stale) {
      r.state = State::Stale;
    } else if (frames > 0) {
      r.state = State::NoFix;
    } else {
      r.state = State::NoData;
    }
    r.satellites = satellites;
    return r;
  }
};

/*
 * 自检: 只用合成的 NMEA 语句在本地跑一遍解析器,
 * 不开串口、不写 NVS、不发布任何数据。
 * 覆盖: 校验和错误必须被拒 / 度分格式 / 定位有效性 / 卫星数 / 15 秒过期。
 */
bool selfTest() {
  Receiver t;
  uint32_t now = 1000;
  auto send = [&](const char* p) {
    while (*p) t.feed(*p++, now);
    t.feed('\n', now);
    now += 10;
  };

  if (t.poll(now).state != State::NoData) return false;   /* 一帧都没有 -> NoData */

  send("$GNRMC,123520,V,,,,,,,271226,,,N*00");
  if (t.bad != 1 || t.fixed) return false;
  send("$GPGGA,123520,,,,,0,08,0.9,,,,,,*4E");
  if (t.poll(now).state != State::NoFix || t.satellites != 8) return false;
  send("$GNGGA,123519,3806.842,N,11441.796,E,1,08,0.9,545.4,M,46.9,M,,*51");
  Reading r = t.poll(now);
  if (r.state != State::Fixed || r.satellites != 8 ||
      r.lat < 38.11f || r.lat > 38.12f || r.lon < 114.69f || r.lon > 114.70f) return false;
  if (t.poll(r.sampleMs + kFreshMs - 1).state != State::Fixed ||
      t.poll(r.sampleMs + kFreshMs).state != State::Stale) return false;
  now += kFreshMs;
  send("$GNRMC,123520,A,3806.842,N,11441.796,E,0,0,271226,,,A*61");
  if (t.poll(now).state != State::Fixed) return false;
  send("$GNRMC,123520,V,,,,,,,271226,,,N*48");
  if (t.poll(now).state != State::NoFix || t.poll(now + kFreshMs).state != State::Stale) return false;

  /* 坐标系边界: 179°30'W = -179.5, 34°30'S 为负 */
  float south = 0, west = 0;
  if (!parseCoordinate("3450.00", 'S', true, south)) return false;
  if (!parseCoordinate("17930.00", 'W', false, west)) return false;
  if (south >= 0 || west != -179.5f) return false;
  /* 非法输入必须被拒 */
  float tmp = 0;
  if (parseCoordinate("abc", 'N', true, tmp)) return false;
  if (parseCoordinate("3861.000", 'X', true, tmp)) return false;
  if (parseCoordinate("3861.000", 'N', true, tmp)) return false;
  return true;
}

void worker(void* arg) {
  (void)arg;
  Receiver input;
  uint32_t lastLog = 0;
  State prev = State::Unavailable;
  for (;;) {
    for (int i = 0; i < 256 && Serial1.available(); ++i) {
      const int c = Serial1.read();
      if (c >= 0) input.feed((char)c, millis());
    }
    const Reading reading = input.poll(millis());
    portENTER_CRITICAL(&gLock);
    gPublished = reading;
    portEXIT_CRITICAL(&gLock);
    if (reading.state != prev || (millis() - lastLog) >= 15000) {
      prev = reading.state;
      lastLog = millis();
      LOG_PRINTF("[GPS] 状态=%s NMEA帧=%u 坏帧=%u 卫星=%d 位置=%.5f,%.5f 栈=%u\n",
                 reading.state == State::NoData ? "no_data" : state_text(reading.state), input.frames, input.bad, reading.satellites,
                 reading.lat, reading.lon, (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    }
    vTaskDelay(pdMS_TO_TICKS(25));
  }
}

}  // namespace

const char* state_text(State s) {
  switch (s) {
    case State::Fixed:      return "定位";
    case State::Stale:      return "信号过期";
    case State::NoFix:      return "无定位";
    case State::NoData:     return "无数据";
    default:                return "不可用";
  }
}

void begin() {
  const bool passed = selfTest();
  LOG_PRINTF("[GPS] 解析自检 (校验和/度分/有效性/卫星数/%u 秒过期)=%s\n",
             (unsigned)(kFreshMs / 1000), passed ? "PASS" : "FAIL");
  if (!passed) {
    LOG_PRINTLN("[GPS] 自检未通过, 停用定位");
    return;
  }
#if PIN_GPS_RX < 0
  LOG_PRINTLN("[GPS] 本板型未定义 GPS 引脚, GPS 功能关闭");
  return;
#else
  // Arduino ESP32 的 Serial1 即 HardwareSerial(1)。模块未接时保持空闲高电平。
  pinMode(PIN_GPS_RX, INPUT_PULLUP);
  Serial1.setRxBufferSize(1024);
  Serial1.begin(GPS_UART_BAUD, SERIAL_8N1, PIN_GPS_RX, -1);
  if (!Serial1) {
    LOG_PRINTLN("[GPS] UART1 打开失败, GPS 功能不可用");
    return;
  }
  if (xTaskCreate(worker, "gps", 4096, nullptr, 1, nullptr) != pdPASS) {
    LOG_PRINTLN("[GPS] 任务创建失败, GPS 功能不可用");
    Serial1.end();
    return;
  }
  LOG_PRINTF("[GPS] UART1 RX=GPIO%d %d 8N1, 新鲜度 %u 秒 (模块: 中科微 ATGM336H)\n",
             PIN_GPS_RX, GPS_UART_BAUD, (unsigned)(kFreshMs / 1000));
#endif
}

Reading read() {
  portENTER_CRITICAL(&gLock);
  Reading r = gPublished;
  portEXIT_CRITICAL(&gLock);
  /* 读的时候再判一次新鲜度: 万一主循环隔了很久才来取 */
  if (r.state == State::Fixed && (millis() - r.sampleMs) >= kFreshMs) {
    r = Reading();
    r.state = State::Stale;
  }
  return r;
}

}  // namespace gps
