#pragma once

// ===========================================================================
// CityRadio 城市网络收音机 —— 全局配置
// 思路来源: leo-radio (https://github.com/leo0183/leo-radio, MIT)
// ===========================================================================

#define RADIO_VERSION           "1.0.69"

/* V1.0.15: HLS (M3U8 + TS/ADTS + AAC-LC 定点解码) 支持, 1=编译启用 */
#define CONFIG_RADIO_HLS        1
#define RADIO_DEVICE_NAME       "CityRadio"
#define RADIO_TITLE_CN          "城市网络收音机"

// ---- Wi-Fi 配网 ----
#define RADIO_AP_PREFIX         "CITYRADIO"
#define RADIO_AP_PASSWORD       "CITYRADIO1234"
#define RADIO_WEB_PORT          80
#define WIFI_CONNECT_TIMEOUT_MS 20000
#define WIFI_SCAN_MAX           20

// ---- 电台目录 (Radio Browser 公共 API) ----
#define RADIO_DIR_MAIN          "https://all.api.radio-browser.info/json/stations/search"
#define RADIO_DIR_MIRROR        "https://de1.api.radio-browser.info/json/stations/search"
#define RADIO_DIR_MIRROR2       "https://de2.api.radio-browser.info/json/stations/search"
#define RADIO_GEO_URL           "http://ip-api.com/json/?lang=zh-CN&fields=status,countryCode,regionName,city"
/* V1.0.65: 单次检索 / 单批解析的默认条数上限 (含义不变, 只是不再兼作「列表总上限」)
 *   电台列表的总条数上限改用下面的 RADIO_LIST_MAX_STATIONS。 */
#define RADIO_MAX_STATIONS      12
/* V1.0.65: 电台列表总条数上限 —— **不再锁死 12 个**。
 *   某个省/市搜出来多少就列多少, 超出一页的台在列表页用
 *   「上一页 / 下一页」翻看 (每页 9 行)。
 *   30 这个数是按「内部堆峰值与 V1.0.64 持平」算出来的:
 *   目录正文与 JSON 池本来就在 PSRAM (V1.0.35), 真正吃内部堆的只有电台表本身;
 *   合并时逐段释放源表 + UI 侧不再复制一份 -> 峰值不涨 (见冻结标准 §11 第 21 条)。
 * V1.0.67: 30 -> 120, 只作为**安全顶**。
 *   智能选台的 L1/L2 不设上限, 实测最长 47 条 (郑州, 361 个地级里 44 个超过 30);
 *   120 远高于实际数据, 正常永远碰不到, 只防将来库暴涨时列表把内部堆吃光。
 *   智能选台路径的三个输出数组已挪到 PSRAM (用完释放), 不再占主任务栈。 */
#define RADIO_LIST_MAX_STATIONS 120
/* V1.0.65: 市级 / 省级检索的解析条数上限 —— 请求 limit 仍是 20 (不变),
 *   但以前解析上限也是 12, 服务器已经发回来的 8 条被白白丢掉, 现在全部用上。 */
#define RADIO_CITY_FETCH_CAP    20
#define RADIO_HTTP_TIMEOUT_MS   7000
/* V1.0.14: 实测 all.api.radio-browser.info 每次连接失败白等 ~3.3s,
 * 镜像顺序改为 de1 -> de2 -> all.api (最后兜底), 兜底镜像用短超时 */
#define RADIO_HTTP_TIMEOUT_MS_SHORT 3000

/* =====================================================================
 * V1.0.67: GPS 智能选台全国通用化
 * ---------------------------------------------------------------------
 * 行政区划识别 (region.cpp, 纯 C++):
 *   数据表 src/admin_tables.inc —— 34 个省级行政区 / 361 个地级行政区 /
 *   2374 个行政驻地点, 全部 WGS-84 (GeoNames cities500, CC BY 4.0)。
 *   判定方法: 最近行政驻地点 (Voronoi) + 「最近异市点距离 / 最近点距离」做边界置信度。
 *   坐标系: 全链路 WGS-84, 不使用 GCJ-02, 因此不存在 500 m 量级的系统性偏差。
 * ---------------------------------------------------------------------
 * 边界防抖: 比值 < BORDER_RATIO 视为边界附近, 不切换;
 *           切换还要求候选市比当前市近 SWITCH_KM 公里以上, 且连续稳定 SWITCH_HOLD_MS。
 * ---------------------------------------------------------------------
 * 四层推荐 (recommend.cpp, 纯 C++):
 *   L1 本城市级 -> L2 本省省级 -> L3 实际覆盖当前位置的周边 -> L4 全国级
 *   L1/L2 上限 0 = 不限 (省级台必须全部纳入, 不因发射台距离被过滤);
 *   L3/L4 有硬上限, 防止把一堆台塞进来。
 * ===================================================================== */
#define RADIO_REGION_BORDER_RATIO    1.15f    /* 异市距离/最近距离 < 该值 => 边界附近 */
#define RADIO_REGION_SWITCH_KM       3.0f     /* 候选市必须比当前市近这么多公里 */
#define RADIO_REGION_SWITCH_HOLD_MS  15000    /* 候选市必须连续稳定这么久 */

#define RADIO_SMART_MAX_CITY         0        /* L1 上限, 0 = 不限 */
#define RADIO_SMART_MAX_PROV         0        /* L2 上限, 0 = 不限 */
#define RADIO_SMART_MAX_NEAR         6        /* L3 上限 */
#define RADIO_SMART_MAX_NAT          6        /* L4 上限 */
#define RADIO_SMART_NEAR_CITIES      2        /* L3 只取本省内最近的这几个相邻地级 */

/* ---- 全国电台数据库 (SPIFFS, 不进 flash, 不动分区表) ----
 * 板载 spiffs 分区 0xC90000 起 3.5 MB, V1.0.66 之前完全没用。
 * 实测规模 (2026-12-30 全量 Radio Browser CN 2618 条可用台):
 *   同台 MP3/HLS 合并 + 核心台名去重后 1788 条 -> 磁盘 196.1 KB。
 *   只存「认得出省/市 + 有可播地址」的台; 电视伴音/空台名/无地址的不入库。
 * 3.5 MB 里用掉约 0.2 MB, 余量充足, 后续可继续按省增量更新。 */
#define RADIO_DB_PATH                "/stations.bin"
#define RADIO_DB_BODY_CAP            320000   /* 单省 state= 拉取正文上限 (山东 178 台 = 204 KB) */
#define RADIO_DB_FETCH_LIMIT         500      /* state= 查询的 limit */
#define RADIO_DB_MAX_RECS            2600     /* 库记录硬上限 */

/* ---- GPS 自动选台 (V1.0.66) ----
 * 硬件: 中科微 ATGM336H (UART NMEA 0183, 9600 8N1) -> IO21 (见 include/board_pins.h)
 * 定位新鲜度: 超过 15 秒没有新的有效定位 -> 「信号过期」(保持当前选台不动)
 * 5 秒判定一次。与当前城市比较，避免邻近区县因门槛过高而永远无法切换。 */
#define GPS_FRESH_MS              15000
#define GPS_CHECK_INTERVAL_MS     5000
#define GPS_MIN_SWITCH_MS         10000
#define GPS_MIN_ADVANTAGE_KM      2.0f

// ---- 音频 ----
#define AUDIO_DEFAULT_VOLUME    70
#define AUDIO_VOL_MIN           10
#define AUDIO_VOL_MAX           100

/* ---- V1.0.48 音量曲线 (数字域, DAC 固定 0 dB) ----
 * gain_dB(vol) = AUDIO_GAIN_MIN_DB + (vol - AUDIO_VOL_MIN)
 *                * (AUDIO_GAIN_MAX_DB - AUDIO_GAIN_MIN_DB)
 *                / (AUDIO_VOL_MAX - AUDIO_VOL_MIN)
 *   10% -> -45 dB (x0.0056)   70% -> -7.0 dB (x0.447)   100% -> +12 dB (x3.98)
 * 形状与旧曲线一致 (低段手感不变), 整体上移约 6 dB:
 *   100% 的总增益由 +6.02 dB 提到 +12 dB, 正好补上"UI 100% 只有正常音量一半"的缺口;
 *   默认 70% 由 -13.1 dB 提到 -7.0 dB。
 * 旧曲线 60% 以下完全不处理、60% 以上 x1.0~x2.0, 60% 处有折断; 新曲线整条连续。
 */
#define AUDIO_GAIN_MIN_DB        (-45.0f)
#define AUDIO_GAIN_MAX_DB        (12.0f)
#define AUDIO_GAIN_Q12_ONE       (4096)   /* Q12 定点: 4096 = 1.0 */

/* ---- V1.0.33: PCM 环形缓冲 (PSRAM) + 统一 I2S 输出 ----
 * V1.0.35: 容量改为按"时间"定容 (原来固定 384000 帧, 缓冲时长 = 帧数/采样率,
 *   48kHz 是 8 秒、24kHz 变 16 秒, 直播延迟随采样率反比放大)。
 * V1.0.36: 延迟归因 + 档位化 + 延迟统计。
 *   实测归因: 水位顶满**不是**"生产持续快于消费", 而是
 *     (a) 生产者突发: 一次下载的分片解码出好几秒音频, 一口气灌进环形;
 *     (b) 环形没有流控目标: 灌到硬容量才让速;
 *     消费端恒定 1 倍速, 所以稳态 = 环形满 + 生产者等 -> 直播延迟 = 硬容量。
 *   三个概念分开, 互不混淆:
 *     硬容量     PCM_RING_SECONDS       突发/网络抖动吸收余量 (物理上限)
 *     软高水位   PCM_RING_HWM_SECONDS   水位到这里生产者让速 (背压), 决定稳态延迟
 *     起播预缓冲 PCM_RING_PRIME_SECONDS 起播门槛, 与稳态延迟无关
 *   两套档位 (改一个宏即可, 其余自动跟随):
 *     A: 容量 6 秒 + 起播 2 秒 -> 稳态延迟 ~6 秒 (抗抖动余量大)
 *     B: 容量 4 秒 + 起播 2 秒 -> 稳态延迟 ~4 秒
 *   想更低的延迟又不想减容量: 把 HWM 调小 (例 容量 6 秒 / 高水位 5 秒 -> ~5 秒)
 */
/* ============================================================================
 * V1.0.43 定稿: PCM 环形缓冲参数 —— HLS 与 MP3 各用各的, 互不覆盖
 *
 * 实测依据 (不是推算):
 *   - HLS: A/B 干净轮对比 (V1.0.36, 同条件同源)
 *       A 档 (6/6): 累计平均水位 4.93 s, 峰值 5.99 s, 欠载增量 0,
 *                   丢弃/短写/放回/丢失/冲突全 0
 *       B 档 (4/4): 累计平均水位 3.18 s, 峰值 3.99 s, 欠载增量 0,
 *                   丢弃/短写/放回/丢失/冲突全 0
 *       -> HLS 取 B 档: 延迟低 1.75 s 且各项计数同样干净;
 *          C 档没有板测数据, 不采纳 (不推算定档).
 *   - MP3: 首次起播 4 秒 / 断流重连 0.5 秒 (V1.0.40~V1.0.42 实测)
 *       起播门槛必须严格小于软高水位 (留 500 ms 余量),
 *       所以 MP3 用容量 6 秒 / 高水位 6 秒.
 *
 * 三个概念仍然分开, 每条路径各有一套:
 *   硬容量     突发/网络抖动吸收余量   (PCM_RING_CAP_SECONDS_*)
 *   软高水位 水位到这里生产者让速, 决定稳态延迟 (PCM_RING_HWM_SECONDS_*)
 *   起播预缓冲 起播门槛, 与稳态延迟无关 (PCM_HLS_PRIME_MS / PCM_MP3_PRIME_MS)
 * ========================================================================= */
#define PCM_RING_PHYS_SECONDS      (6u)    /* PSRAM 物理分配 = 两条路径里最大的容量 */
#define PCM_RING_CAP_SECONDS_HLS   (4u)    /* HLS 硬容量 (B 档实测) */
#define PCM_RING_HWM_SECONDS_HLS   (4u)    /* HLS 软高水位 (B 档实测) */
#define PCM_HLS_PRIME_MS           (2000u) /* HLS 起播门槛 */
#define PCM_RING_CAP_SECONDS_MP3   (6u)    /* MP3 硬容量 */
#define PCM_RING_HWM_SECONDS_MP3   (6u)    /* MP3 软高水位 (必须 > 4.5 秒, 4 秒门槛才成立) */

/*
 * V1.0.38: MP3 独立起播预缓冲 (毫秒) —— 1 秒 -> 2 秒。
 *   实测反馈 (V1.0.36 零预缓冲): MP3 台卡顿严重, 无法正常收听; HLS 正常。
 *   原因: MP3 生产者实时 (来了就解码就写), 输出端立刻取走 -> 环形水位常年 0.00 秒,
 *   等于完全没有抖动缓冲; 网络一抖 / 解码一拍赶不上, 水位直接见底 -> 断音卡顿。
 *   V1.0.37 先给到 1 秒; V1.0.38 按实机反馈提到 2 秒, 与 HLS 起播门槛一致。
 *   代价: MP3 台直播延迟 ~2 秒。HLS 的 PCM_RING_PRIME_SECONDS 不受影响。
 *
 * V1.0.40: 2 秒 -> 4 秒。依据 V1.0.38 实测 (504 个采样点):
 *   该 MP3 源的实测供给率只有 79% (12,628 B/s vs 128 kbps 实时需求 16,000 B/s),
 *   每秒净亏 21%。预缓冲 N 秒只能撑约 N / 0.21 秒, 所以 2 秒只撑到起播后第 22 秒就欠载。
 *   提到 4 秒可把断音推迟到约 44 秒 —— 治标, 但成本极低 (仅改一个常量)。
 *   **根治仍需换源**: 供给率 < 100% 时, 任何有限缓冲都撑不住长播;
 *   要连续播 8 分钟需要约 101 秒缓冲 (17.8 MB), PSRAM 装不下。
 *   所以 V1.0.40 同时加了"供给率"显示与低供给告警, 让问题可自证。
 */
#define PCM_MP3_PRIME_MS       (4000u)
/*
 * V1.0.41: 断流重连时的起播预缓冲 (毫秒)。
 *   实测两类源的最优值相反:
 *     - 供给亏空但不断流: 长缓冲有用 (2 秒 -> 断音第 22 秒; 4 秒 -> 第 44 秒);
 *     - 亏空 + 频繁断流: 断流时水位本来就接近 0, 长门槛直接叠加在断流静音上
 *       (静音 = 断流时长 + 门槛), 4 秒比 2 秒每次重连多等 2 秒。
 *   所以区分两种情况: 首次起播用长门槛建立抖动缓冲;
 *   断流重连时缓冲已空, 只想尽快恢复声音, 用短门槛。
 */
#define PCM_MP3_RECONNECT_PRIME_MS (500u)
/* 物理分配按这个最高采样率算 (48k x 容量秒数) */
#define PCM_RING_MAX_RATE      (48000u)
/* 环形写满时最多等这么久, 超时丢这一块 (绝不覆盖未播放数据) */
#define PCM_RING_WRITE_WAIT_MS (1500u)
/*
 * V1.0.52: 重连重试间隔阶梯 (毫秒)。按用户 2026-12-23 裁定 (选项 b):
 *   TCP/TLS 建连超时 kConnectTimeoutMs **保持 4000 ms 不动**, 只缩短"重试之间的空等"。
 *   V1.0.51 原值: 已播过 1500 / 3000 / 5000; 未播过 1000 / 2000。
 *   本版按约 1/2 缩短, **保留递增退避的形状** (连续失败时逐步拉长, 避免重连风暴)。
 *   效果: 首次重试等待 1500 -> 800 ms; 连续失败上限 5000 -> 2500 ms。
 *   未改动: 建连超时, 读超时, 预缓冲门槛, 音频链路, 缓冲容量与水位。
 */
#define RETRY_WAIT_1_MS        (800u)    /* 已播过: 第一次重试 */
#define RETRY_WAIT_2_MS        (1500u)   /* 已播过: 第二次 */
#define RETRY_WAIT_3_MS        (2500u)   /* 已播过: 第三次及以后 */
#define RETRY_WAIT_FAST_1_MS   (600u)    /* 未播过: 第一次 */
#define RETRY_WAIT_FAST_2_MS   (1200u)   /* 未播过: 第二次及以后 */

/* I2S 单次搬运帧数 (暂存 1024 帧立体声 = 4KB) */
#define PCM_STAGE_FRAMES        (1024)

// ---- 定时播放 (分钟, 0 = 不定时) ----
#define SLEEP_CHOICES           {0, 15, 30, 60, 90}
#define SLEEP_CHOICE_COUNT      5

// ---- 界面 (V1.0.60: 全局主题 = 熔岩日落 Lava Sunset) ----
#define UI_HEADER_H             32
#define UI_BOTTOM_H             64

/* =====================================================================
 * 全局 UI 主题 —— 熔岩日落 (Lava Sunset)
 * ---------------------------------------------------------------------
 * 全部 UI 颜色**只从 include/ui_theme.h 取**; 下面的 COLOR_* 只是
 * **主题别名**, 保留旧名是为了**不动任何绘制代码**
 * (ui.cpp / ui_visual.cpp / main.cpp / ui_icons.cpp 全部零改动)。
 * 以后要换主题: 只改 ui_theme.h 一个文件。
 *
 * 旧的青蓝 / 冰蓝 / 蓝紫色值 (COLOR_BAR_LOW / MID / TOP / ICE、
 * COLOR_GRID / GRID_DIM / AXIS_DIM、COLOR_SDR_TRACE / SDR_PEAK 等)
 * 已全部删除 —— 那些宏在 V1.0.58 之后已无人引用。
 * ===================================================================== */
#include "ui_theme.h"

#define COLOR_BG               THEME_BG
#define COLOR_PANEL            THEME_PANEL
#define COLOR_PANEL2           THEME_PANEL2
#define COLOR_LINE             THEME_LINE
#define COLOR_SEP_HI           THEME_SEP_HI
#define COLOR_SEP_LO           THEME_SEP_LO
#define COLOR_TEXT             THEME_TEXT
#define COLOR_TEXT_DIM         THEME_TEXT_DIM
#define COLOR_ACCENT           THEME_ACCENT
#define COLOR_ACCENT2          THEME_ACCENT2
#define COLOR_ACCENT3          THEME_ACCENT3
#define COLOR_AMBER            THEME_AMBER
#define COLOR_OK               THEME_OK
#define COLOR_WARN             THEME_WARN
#define COLOR_ERR              THEME_ERR

/* ---- 频谱熔岩 5 档 (定义在 ui_theme.h, 这里只是别名) ---- */
#define COLOR_LAVA_RED          THEME_LAVA_RED
#define COLOR_LAVA_ORANGE       THEME_LAVA_ORANGE
#define COLOR_LAVA_GOLD         THEME_LAVA_GOLD
#define COLOR_LAVA_YELLOW       THEME_LAVA_YELLOW
#define COLOR_LAVA_LIME         THEME_LAVA_LIME

/* ---- 按钮与图标配色 (V1.0.60: 全部走主题) ----
 * 未选中 = 暖黑棕渐变 + 暗金棕描边; 选中(播放键) = 亮黄->金橙渐变 + 深炭黑图标 */
#define COLOR_BTN_TOP          THEME_BTN_TOP
#define COLOR_BTN_BOT          THEME_BTN_BOT
#define COLOR_BTN_EDGE         THEME_BTN_EDGE
#define COLOR_BTN_PRI_TOP      THEME_BTN_PRI_TOP
#define COLOR_BTN_PRI_BOT      THEME_BTN_PRI_BOT
#define COLOR_BTN_PRI_FG       THEME_BTN_PRI_FG

/* ---- V1.0.29 频谱形态: 对称 / 标定 / 色阶 (现场可调, 改完重编即可) ----
 * 目标形态: 常态 (说话/播音) 落在框体高度 15%~55%, 强峰偶尔冲到 75%~85%,
 * 明显峰谷落差, 绝不长期停留在上半截。
 *
 * V1.0.29b **全部重新标定**: V1.0.21~V1.0.28 的 audio_scope.cpp 少做了一次
 * "满刻度归一" (幅度还停留在 int16 LSB 单位就被 clamp 到 1.0), 整条 dB 标尺
 * 偏高 90.31 dB —— 所有有内容的频带一律顶到 0 dBFS。
 * 也就是说: 之前那套 -65/-5、-45/0 全是照着**错刻度**猜的, 必须跟着
 * audio_scope.cpp 的归一化修复一起换掉, 否则照样贴顶。
 *
 * 下面的 -80..0 dBFS 是**真实 dBFS 标尺**(满刻度 0 dBFS = 16bit 32768)。
 * 换算关系: 屏幕高度比 = 0.15 + 0.70 * spec_level(db) */

/* 【对称开关】1 = 中心镜像 (中心=低频主峰, 向两侧展开到高频边缘, 左右严格对称);
 *             0 = 普通对数频率轴 (100Hz 在左, 20kHz 在右)。 */
#define SPEC_SYMMETRIC          (1)

/* 【底噪门限】dBFS, 低于此值的频点压回底噪线 (只留 ±2px 微抖动)。
 *  -80 dBFS 覆盖广播流的本底噪声 (16bit 量化噪声约 -96 dBFS)。 */
#define SPEC_DB_MIN             (-80)
/* 【满量程】dBFS, 高于此值按峰值处理 */
#define SPEC_DB_MAX             (0)
/* 【增益】0.45~0.65, 常态段压缩系数, 越小曲线越低伏
 *  0.55 -> 语音带(-35dBFS)落在框体 41%, 强峰(-10dBFS)落在 77% */
#define SPEC_GAIN               (0.58f)
/* 【底噪压缩】0~0.40, 低段二次压缩: 静音/轻语明显回落, 爆音才冲高
 *  m < 0.25 时按 m*m/0.25 二次压回 (连续, 0.25 处斜率为 1, 无折角) */
#define SPEC_NOISE_CMP          (0.32f)
/* 底噪基准线高度 (框体高度占比, 建议 12%~18%) */
#define SPEC_NOISE_Y            (0.15f)
/* 常态上限 / 峰值上限 (框体高度占比) */
#define SPEC_NORMAL_Y           (0.55f)
#define SPEC_PEAK_Y             (0.85f)
/* 软膝: 常态段压缩后, 峰值段按 KNEE_GAIN 倍继续上冲 (保证峰值能冲到 75%~85%)
 *  3.0 -> -10dBFS 落在 77%, 0dBFS 落在 85% */
#define SPEC_KNEE               (0.28f)
#define SPEC_KNEE_GAIN          (3.0f)
/* 底噪线的微抖动幅度 (像素) */
#define SPEC_NOISE_JIT_PX       (2.0f)
/* 【色阶】瀑布颜色 Gamma: >1 压暗中段 -> 暖色(琥珀/橙红)只留给最强信号,
 * 避免整片暖褐发闷; 1 = 线性 */
#define SPEC_COLOR_GAMMA        (1.45f)

/* ---- 频谱绘图区配色 (V1.0.60: 全部走主题) ----
 * V1.0.57 起已不画折线轮廓线 / 峰值保持线, 原来的 COLOR_SDR_TRACE / COLOR_SDR_PEAK
 * 已无人引用 -> 连同其青蓝/蓝紫色值一并删除。 */
#define COLOR_SDR_BG           THEME_SDR_BG
#define COLOR_SDR_GRID         THEME_SDR_GRID
#define COLOR_SDR_FILL         THEME_SDR_FILL
#define COLOR_SDR_NOISE        THEME_SDR_NOISE
#define COLOR_SDR_AXIS         THEME_SDR_AXIS

/* ---- V1.0.25 SDR 渲染参数 (现场可调, 改完重新编译即可) ---- */
/* 快攻慢放包络: 信号变强立刻冲上去 (0.7~0.9), 回落缓慢下降 (0.15~0.25) */
#define SCOPE_ATTACK            (0.85f)
#define SCOPE_DECAY             (0.20f)
/* 底噪基准线 (dBFS): 与 SPEC_DB_MIN 对齐, 噪声底线正好落在框体 15% 处 */
#define SCOPE_NOISE_DB          (-80.0f)
/* 峰值保持线每秒下落 (dB) */
#define SCOPE_PEAK_DECAY_DB_S   (4.0f)
/* 频率轴: 100Hz~3kHz (人声/音乐谐波集中区) 占横轴 60% */
#define SCOPE_WARP_HZ           (3000.0f)
#define SCOPE_WARP_POS          (0.60f)
/* 帧率: 折线 ~12fps, 瀑布 ~10fps (每次只下滚 1 像素) */
#define SCOPE_TRACE_MS          (84)
#define SCOPE_FALL_MS           (100)
/* 频带聚合: 1 = 取带内峰值 (针状尖峰), 0 = 取带内均值 (保留频谱形状, 不发平) */
#define SCOPE_AGG_MAX           (0)


// ---- NVS 命名空间 ----
// "wifi" 与 Pi-Star 终端固件共用, 两边配好的网络可以直接互相使用
#define NVS_WIFI                "wifi"
#define NVS_RADIO               "radio"
