#include "battery.h"

#include <math.h>

#include "board_pins.h"
#include "log.h"
#include "store.h"

namespace {

const unsigned long SAMPLE_MS = 1000;
const int   WARMUP_SAMPLES = 3;
const float PEAK_DECAY_MV_PER_S = 0.02f;
const int   CHG_HV_MV      = 4180;
const int   CHG_STEP_MV    = 100;
const int   CHG_STEP_KEEP_MV = 80;
const int   CHG_STEP_FALL_MV = 40;
const int   CHG_DROP_MV    = 35;
const int   CHG_DROP_CNT   = 4;
const int   CHG_STEP_GATE_MS = 90000;
const int   CHG_STEP_CONFIRM = 30;
const int   CHG_FULL_MV       = 4180;
const int   CHG_FULL_HOLD_S   = 30;
const int   CHG_FULL_EXIT_MV  = 4100;

/* 负载压降补偿 (V0.9.1) */
const float DROOP_DEFAULT_MV   = 200.0f;
const float DROOP_MIN_MV       = 30.0f;
const float DROOP_MAX_MV       = 600.0f;
const unsigned long DROOP_SETTLE_MS = 90000;
const float DROOP_ALPHA_FAST   = 0.05f;
const float DROOP_ALPHA_SLOW   = 0.02f;
const float ANCHOR_ALPHA       = 0.05f;
const float EFF_ALPHA          = 0.02f;
const unsigned long CHG_RISE_PERIOD_MS = 300000;

/* 锂电池静置电压 -> 剩余电量 (4.18V 以上视为 100%) */
struct VpPoint { int mv; int pct; };
const VpPoint kCurve[] = {
  {4180, 100}, {4120, 96}, {4060, 90}, {4000, 82}, {3950, 75},
  {3900, 67},  {3850, 59}, {3800, 51}, {3750, 43}, {3700, 34},
  {3650, 25},  {3600, 16}, {3550, 10}, {3500, 6},  {3450, 3},
  {3400, 1},   {3300, 0},
};

int mv_to_pct(int mv) {
  if (mv >= kCurve[0].mv) return 100;
  const int n = (int)(sizeof(kCurve) / sizeof(kCurve[0]));
  if (mv <= kCurve[n - 1].mv) return 0;
  for (int i = 0; i + 1 < n; ++i) {
    int hiMv = kCurve[i].mv, hiPct = kCurve[i].pct;
    int loMv = kCurve[i + 1].mv, loPct = kCurve[i + 1].pct;
    if (mv <= hiMv && mv >= loMv) {
      return loPct + (mv - loMv) * (hiPct - loPct) / (hiMv - loMv);
    }
  }
  return 0;
}

unsigned long g_lastMs = 0;
bool  g_ready = false;
int   g_validCnt = 0;
float g_vPeak = 0.0f;
float g_vFast = 0.0f;
float g_effMv = 0.0f;
float g_effSlow = 0.0f;
float g_vAnchor = 0.0f;
float g_vRef = 0.0f;
float g_droopMv = 0.0f;
bool  g_hadExt = false;
bool  g_extLost = false;
bool  g_droopFrozen = false;
unsigned long g_extLostMs = 0;
unsigned long g_lastDroopSaveMs = 0;
uint16_t g_droopSaved = 0;
int   g_pct = -1;

bool  g_chgSw = false;
bool  g_chgHw = false;
bool  g_chg = false;
bool  g_full = false;
int   g_fullCnt = 0;
uint8_t g_chgMode = 0;     // 1=step 2=hv 4=hw 5=usbhost
float g_chgRef = 0.0f;
int   g_dropCnt = 0;
int   g_hvCnt = 0;
int   g_pendCnt = 0;
float g_pendBase = 0.0f;
bool  g_chgUsb = false;
unsigned long g_lastRiseMs = 0;

float g_stepHist[6];
int   g_stepIdx = 0, g_stepCnt = 0;
unsigned long g_validSince = 0;
unsigned long g_lastPctLogMs = 0;

/* 串口周期汇总日志状态 (V1.0.9: 变化或每 10s 打一行 [BAT]) */
unsigned long g_lastSumMs = 0;
int   g_lastSumPct = -2;
bool  g_lastSumChg = false;
bool  g_lastSumFull = false;
bool  g_invalidLogged = false;

const char* chg_mode_name(uint8_t m) {
  switch (m) {
    case 1: return "步进跃升";
    case 2: return "恒压端电压";
    case 4: return "硬件CHRG";
    case 5: return "USB主机";
    default: return "无";
  }
}

} // namespace

namespace battery {

void begin() {
#if PIN_BAT_ADC >= 0
  pinMode(PIN_BAT_ADC, INPUT);
  analogReadResolution(12);
  (void)analogReadMilliVolts(PIN_BAT_ADC);
  g_lastMs = 0;
  g_ready = false;
  g_validCnt = 0;
  g_vPeak = 0.0f;
  g_vFast = 0.0f;
  g_effMv = 0.0f;
  g_effSlow = 0.0f;
  g_vAnchor = 0.0f;
  g_vRef = 0.0f;
  uint16_t saved = store::bat_droop();
  g_droopMv = saved ? (float)saved : DROOP_DEFAULT_MV;
  g_droopSaved = saved;
  g_lastDroopSaveMs = 0;
  g_hadExt = false;
  g_extLost = false;
  g_droopFrozen = false;
  g_extLostMs = 0;
  g_pct = -1;
  g_chgSw = false;
  g_chgHw = false;
  g_chg = false;
  g_full = false;
  g_fullCnt = 0;
  g_chgMode = 0;
  g_chgRef = 0.0f;
  g_dropCnt = 0;
  g_hvCnt = 0;
  g_pendCnt = 0;
  g_pendBase = 0.0f;
  g_chgUsb = false;
  g_lastRiseMs = 0;
  g_stepIdx = g_stepCnt = 0;
  for (int i = 0; i < 6; ++i) g_stepHist[i] = 0.0f;
  g_validSince = 0;
  g_lastPctLogMs = 0;
  g_lastSumMs = 0;
  g_lastSumPct = -2;
  g_lastSumChg = false;
  g_lastSumFull = false;
  g_invalidLogged = false;

  LOG_PRINTF("[BAT] 电池电压采样 GPIO%d, 分压系数 x%.2f, 曲线 4.18V=100%% / 3.30V=0%%\n",
             PIN_BAT_ADC, (double)BAT_ADC_DIVIDER);
  LOG_PRINTF("[BAT] 负载压降补偿: 初始 %.0f mV (NVS), 范围 %.0f~%.0f mV\n",
             (double)g_droopMv, (double)DROOP_MIN_MV, (double)DROOP_MAX_MV);
#if PIN_CHG_DETECT >= 0
  pinMode(PIN_CHG_DETECT, INPUT_PULLUP);
  LOG_PRINTF("[BAT] 可选充电检测 GPIO%d (TP4054 CHRG 飞线接此脚, 低=充电; 未接线时上拉为高)\n",
             PIN_CHG_DETECT);
#endif
#else
  LOG_PRINTLN("[BAT] 当前板型未定义电池 ADC 引脚, 电量显示为 —");
#endif
}

void loop() {
#if PIN_BAT_ADC >= 0
  unsigned long now = millis();

  /* USB 主机枚举 (SOF 包) 只可能来自电脑等 USB Host, 接电脑时 C 口必然有电 */
  bool usbHost = false;
#if defined(ARDUINO_USB_CDC_ON_BOOT) && (ARDUINO_USB_MODE == 1)
  usbHost = Serial.isPlugged();
#endif

  if (g_lastMs != 0 && now - g_lastMs < SAMPLE_MS) return;
  g_lastMs = now;

  /* 32 次采样去极值平均: 抑制 ADC 尖峰与发射瞬间的电压跌落 */
  int sum = 0;
  int n = 0;
  int vmin = 100000, vmax = -1;
  for (int i = 0; i < 32; ++i) {
    int v = (int)analogReadMilliVolts(PIN_BAT_ADC);
    if (v < vmin) vmin = v;
    if (v > vmax) vmax = v;
    sum += v;
    n++;
  }
  float pinMv = (float)(sum - vmin - vmax) / (float)(n - 2);
  float batMv = pinMv * BAT_ADC_DIVIDER;

  bool ok = (pinMv > 200.0f && batMv >= 2500.0f && batMv <= 5000.0f);
  if (!ok) {
    if (!g_invalidLogged) {
      g_invalidLogged = true;
      LOG_PRINTF("[BAT] 电池采样无效/无电池 (引脚 %.0f mV, 折算 %.0f mV)\n",
                 (double)pinMv, (double)batMv);
    }
    g_chg = false; g_chgSw = false; g_chgHw = false; g_chgMode = 0;
    g_full = false; g_fullCnt = 0;
    g_ready = false; g_validCnt = 0; g_pct = -1;
    g_vPeak = 0.0f; g_vFast = 0.0f; g_effMv = 0.0f; g_effSlow = 0.0f;
    g_vAnchor = 0.0f; g_vRef = 0.0f;
    g_hadExt = false; g_extLost = false; g_droopFrozen = false;
    g_hvCnt = 0; g_dropCnt = 0; g_stepCnt = 0;
    g_lastSumPct = -2;
    return;
  }
  g_invalidLogged = false;

  if (g_vFast <= 0.0f) { g_vFast = batMv; g_vPeak = batMv; }
  else g_vFast += (batMv - g_vFast) * 0.35f;

  /* 峰值保持: 端电压只会被负载拉低, 取近期最高值接近静置端电压 */
  if (g_vFast > g_vPeak) g_vPeak = g_vFast;
  else {
    float gap = g_vPeak - g_vFast;
    float decay = PEAK_DECAY_MV_PER_S;
    if (gap > 80.0f) decay = 0.25f;
    else if (gap > 30.0f) decay = 0.08f;
    g_vPeak -= decay;
    if (g_vPeak < g_vFast) g_vPeak = g_vFast;
  }

  // ---------------- 充电检测 ----------------
  bool prevChg = g_chg;
  bool hwLow = false;
#if PIN_CHG_DETECT >= 0
  hwLow = (digitalRead(PIN_CHG_DETECT) == LOW);
#endif

  if (hwLow) {
    g_chgHw = true;
    g_chgSw = false;
    g_chgMode = 4;
  } else {
    if (g_chgHw) { g_chgHw = false; if (g_chgMode == 4) g_chgMode = 0; }
    if (usbHost) {
      g_chgSw = false;
      g_chgMode = 5;
      g_pendCnt = 0;
    } else if (g_chgMode == 5) {
      g_chgMode = 0;
    }

    if (!usbHost) {
      if (!g_chgSw) {
        if (g_pendCnt > 0) {
          if (g_vFast >= g_pendBase + (float)CHG_STEP_KEEP_MV) {
            g_pendCnt++;
            if (g_pendCnt >= CHG_STEP_CONFIRM) {
              g_chgSw = true; g_chgMode = 1; g_chgRef = g_vFast; g_dropCnt = 0; g_pendCnt = 0;
              LOG_PRINTF("[BAT] 判定开始充电 (%s): 端电压 %.2fV, 较跃升前 +%.0f mV 保持 %ds\n",
                         chg_mode_name(g_chgMode), (double)g_vFast / 1000.0,
                         (double)(g_vFast - g_pendBase), CHG_STEP_CONFIRM);
            }
          } else if (g_vFast < g_pendBase + (float)CHG_STEP_FALL_MV) {
            LOG_PRINTF("[BAT] 端电压跃升后回落 (%.2fV), 视为负载变化而非充电\n", (double)g_vFast / 1000.0);
            g_pendCnt = 0;
          }
        } else {
          float mx = -1.0f;
          for (int i = 0; i < g_stepCnt; ++i) if (g_stepHist[i] > mx) mx = g_stepHist[i];
          bool gateStep = g_ready && g_validSince && (now - g_validSince) > (unsigned long)CHG_STEP_GATE_MS;
          if (gateStep && g_stepCnt >= 4 && mx > 0.0f && g_vFast >= mx + (float)CHG_STEP_MV) {
            g_pendBase = mx;
            g_pendCnt = 1;
            LOG_PRINTF("[BAT] 检测到端电压跃升 +%.0f mV (%.2fV), 等待确认是否为外部电源...\n",
                       (double)(g_vFast - mx), (double)g_vFast / 1000.0);
          }
        }
        if (g_vFast >= (float)CHG_HV_MV) g_hvCnt++; else g_hvCnt = 0;
        if (!g_chgSw && g_hvCnt >= 10) {
          g_chgSw = true; g_chgMode = 2; g_chgRef = g_vFast; g_dropCnt = 0; g_pendCnt = 0;
          LOG_PRINTF("[BAT] 判定开始充电 (%s): 端电压 %.2fV 持续 >= %.2fV\n",
                     chg_mode_name(g_chgMode), (double)g_vFast / 1000.0, (double)CHG_HV_MV / 1000.0);
        }
      } else {
        if (g_vFast > g_chgRef) g_chgRef = g_vFast;
        if (g_vFast < g_chgRef - (float)CHG_DROP_MV) g_dropCnt++; else g_dropCnt = 0;
        if (g_dropCnt >= CHG_DROP_CNT) {
          LOG_PRINTF("[BAT] 判定充电结束/外部电源移除: 端电压 %.2fV (峰值 %.2fV)\n",
                     (double)g_vFast / 1000.0, (double)g_chgRef / 1000.0);
          g_chgSw = false; g_chgMode = 0; g_dropCnt = 0;
        }
      }
    }
  }

  g_stepHist[g_stepIdx] = g_vFast;
  g_stepIdx = (g_stepIdx + 1) % 6;
  if (g_stepCnt < 6) g_stepCnt++;

  g_chgUsb = usbHost;
  g_chg = g_chgSw || g_chgHw || usbHost;
  if (g_chg && !prevChg && g_chgMode == 4)
    LOG_PRINTF("[BAT] 判定开始充电 (%s): CHRG 脚为低, 端电压 %.2fV\n",
               chg_mode_name(g_chgMode), (double)g_vFast / 1000.0);
  if (g_chg && !prevChg && g_chgMode == 5)
    LOG_PRINTF("[BAT] 检测到 USB 主机连接 (C 口有电), 端电压 %.2fV\n", (double)g_vFast / 1000.0);
  if (!g_chg && prevChg) {
    g_lastRiseMs = now;
    LOG_PRINTF("[BAT] 充电结束/外部电源移除, 端电压 %.2fV\n", (double)g_vFast / 1000.0);
  }

  /* ---------------- 负载压降补偿 ---------------- */
  bool extPower = usbHost || g_chgSw || g_chgHw;
  if (extPower) {
    if (g_vAnchor <= 0.0f) g_vAnchor = g_vFast;
    else if (g_vFast > g_vAnchor) g_vAnchor += (g_vFast - g_vAnchor) * ANCHOR_ALPHA;
    g_hadExt = true;
    g_extLost = false;
    g_droopFrozen = false;
    g_vRef = g_vAnchor;
  } else {
    if (g_hadExt && !g_extLost) {
      g_extLost = true;
      g_extLostMs = now;
      g_vRef = g_vAnchor;
      LOG_PRINTF("[BAT] 外部电源移除: 锚点 %.2fV, 开始测量负载压降\n", (double)g_vRef / 1000.0);
    }
    if (g_hadExt && g_extLost && !g_droopFrozen) {
      float target = g_vRef - g_vFast;
      if (target < DROOP_MIN_MV) target = DROOP_MIN_MV;
      if (target > DROOP_MAX_MV) target = DROOP_MAX_MV;
      float alpha = ((now - g_extLostMs) < 60000UL) ? DROOP_ALPHA_FAST : DROOP_ALPHA_SLOW;
      float before = g_droopMv;
      g_droopMv += (target - g_droopMv) * alpha;
      if (fabsf(g_droopMv - before) >= 8.0f) {
        LOG_PRINTF("[BAT] 负载压降估计 %.0f mV (目标 %.0f mV), 有效端电压 %.2fV\n",
                   (double)g_droopMv, (double)target, (double)(g_vFast + g_droopMv) / 1000.0);
      }
      if ((now - g_extLostMs) > DROOP_SETTLE_MS) {
        g_droopFrozen = true;
        LOG_PRINTF("[BAT] 负载压降估计收敛: %.0f mV (冻结)\n", (double)g_droopMv);
      }
    }
  }

  float eff = extPower ? g_vFast : (g_vFast + g_droopMv);
  g_effMv = eff;
  if (g_effSlow <= 0.0f) g_effSlow = eff;
  else g_effSlow += (eff - g_effSlow) * EFF_ALPHA;

  /* 压降估计写回 NVS (变化 >=15mV 且间隔 >=120s, 避免频繁写 Flash) */
  {
    uint16_t dv = (uint16_t)(g_droopMv + 0.5f);
    if (g_lastDroopSaveMs == 0) g_lastDroopSaveMs = now;
    if (dv != g_droopSaved && (int)dv - (int)g_droopSaved >= 15 && (now - g_lastDroopSaveMs) >= 120000UL) {
      g_droopSaved = dv;
      g_lastDroopSaveMs = now;
      store::set_bat_droop(dv);
    }
  }

  // ---------------- 百分比 ----------------
  if (!g_ready) {
    g_validCnt++;
    g_pct = -1;
    if (g_validCnt >= WARMUP_SAMPLES) {
      g_ready = true;
      g_validSince = now;
      g_lastRiseMs = now;
      g_pct = mv_to_pct((int)(g_effSlow + 0.5f));
      LOG_PRINTF("[BAT] 检测到电池: 端电压 %.2fV, 有效 %.2fV (压降补偿 %.0fmV), 初始约 %d%% (充电=%d)\n",
                 (double)g_vFast / 1000.0, (double)g_effSlow / 1000.0, (double)g_droopMv,
                 g_pct, g_chg ? 1 : 0);
    }
  } else {
    int target = mv_to_pct((int)(g_effSlow + 0.5f));
    if (!g_chg) g_lastRiseMs = now;
    if (target != g_pct) {
      bool allow = (target < g_pct) || g_chg;
      if (allow && target > g_pct) {
        uint32_t dt = now - g_lastRiseMs;
        int allowedUp = g_pct + (int)(dt / CHG_RISE_PERIOD_MS);
        if (allowedUp < target) target = allowedUp;
      }
      if (target != g_pct) {
        int old = g_pct;
        g_pct = target;
        if (target > old) g_lastRiseMs = now;
        if (now - g_lastPctLogMs >= 1000) {
          g_lastPctLogMs = now;
          LOG_PRINTF("[BAT] 电量 %d%% -> %d%% (端电压 %.2fV, 压降 %.0fmV, 有效 %.2fV, 充电=%d)\n",
                     old, g_pct, (double)g_vFast / 1000.0, (double)g_droopMv,
                     (double)g_effSlow / 1000.0, g_chg ? 1 : 0);
        }
      }
    }
  }

  // ---------------- 满电判定 ----------------
  if (!extPower) {
    g_full = false; g_fullCnt = 0;
  } else if (!g_full) {
    if (g_pct >= 100 && g_vFast >= (float)CHG_FULL_MV) {
      g_fullCnt++;
      if (g_fullCnt >= CHG_FULL_HOLD_S) {
        g_full = true;
        LOG_PRINTF("[BAT] 判定电池已充满: 电量 100%%, 端电压 %.2fV 持续 >= %.2fV %ds, 不再显示充电中\n",
                   (double)g_vFast / 1000.0, (double)CHG_FULL_MV / 1000.0, CHG_FULL_HOLD_S);
      }
    } else {
      g_fullCnt = 0;
    }
  } else {
    if (g_pct < 100 || g_vFast < (float)CHG_FULL_EXIT_MV) {
      g_full = false; g_fullCnt = 0;
      LOG_PRINTF("[BAT] 满电状态取消 (电量 %d%%, 端电压 %.2fV), 恢复显示充电中\n",
                 g_pct, (double)g_vFast / 1000.0);
    }
  }

  /* 周期汇总: 电量/充电状态变化时立刻打, 否则每 10s 打一行 */
  if (g_pct >= 0 &&
      (now - g_lastSumMs >= 10000UL || g_pct != g_lastSumPct ||
       g_chg != g_lastSumChg || g_full != g_lastSumFull)) {
    if (now - g_lastSumMs >= 1000UL || g_pct != g_lastSumPct ||
        g_chg != g_lastSumChg || g_full != g_lastSumFull) {
      g_lastSumMs = now;
      g_lastSumPct = g_pct;
      g_lastSumChg = g_chg;
      g_lastSumFull = g_full;
      LOG_PRINTF("[BAT] %d%% %.2fV chg=%d full=%d raw=%.2fV droop=%.0fmV\n",
                 g_pct, (double)g_effMv / 1000.0, g_chg ? 1 : 0, g_full ? 1 : 0,
                 (double)g_vFast / 1000.0, (double)g_droopMv);
    }
  }
#endif
}

bool valid() {
#if PIN_BAT_ADC >= 0
  return g_ready;
#else
  return false;
#endif
}

float voltage() {
#if PIN_BAT_ADC >= 0
  return g_effMv / 1000.0f;
#else
  return 0.0f;
#endif
}

float raw_voltage() {
#if PIN_BAT_ADC >= 0
  return g_vFast / 1000.0f;
#else
  return 0.0f;
#endif
}

int droop_mv() {
#if PIN_BAT_ADC >= 0
  return (int)(g_droopMv + 0.5f);
#else
  return 0;
#endif
}

int percent() {
#if PIN_BAT_ADC >= 0
  return g_pct;
#else
  return -1;
#endif
}

bool charging() {
#if PIN_BAT_ADC >= 0
  return g_chg;
#else
  return false;
#endif
}

bool full() {
#if PIN_BAT_ADC >= 0
  return g_full;
#else
  return false;
#endif
}

} // namespace battery
