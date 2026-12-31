#pragma once

/*
 * =====================================================================
 * CityRadio 全局 UI 主题 —— 熔岩日落 (Lava Sunset)
 * ---------------------------------------------------------------------
 * **全部 UI 颜色只从这一个文件取。** 以后要换主题, 只改这里,
 * 不用去每个控件里改颜色。
 *
 * 配色 (用户 2026-12-23 指定):
 *   主背景      深炭黑   #10100D
 *   卡片 / 面板 暖黑棕   #242016
 *   主强调色    亮黄色   #FFF000
 *   次强调色    金橙色   #FFB000
 *   辅助强调色  烈焰橙   #FF6500
 *   峰值 / 警示 炽热红   #FF3045
 *   主要文字    暖白色   #F5EBD0
 *   次要文字    暖灰色   #B8AD91
 *   普通分隔线  暗金棕   #55452B
 *
 * 层次原则: **频谱是全屏最亮的部分** (熔岩 5 档), 其余控件适当收敛,
 * 保留深色科技感 —— 不大面积铺满黄色, 红色只用于峰值与警示。
 *
 * 约定: 全部是 **RGB565 原生序** (与本工程既有约定一致;
 *       送屏时由调用方 swap565v / swap565 处理)。
 * =====================================================================
 */

/* ---------------- 基础层: 背景 / 卡片 / 线 / 文字 ---------------- */
#define THEME_BG          0x1082   /* #10100D 深炭黑 主背景 */
#define THEME_PANEL       0x2103   /* #242016 暖黑棕 卡片 */
#define THEME_PANEL2      0x18C2   /* #1C1811 暖黑棕 卡片(深) */
#define THEME_LINE        0x5225   /* #55452B 暗金棕 描边 */
#define THEME_SEP_HI      0x7B07   /* #7A6238 细金线 分隔线(亮) */
#define THEME_SEP_LO      0x1081   /* #14110B 分隔线暗描边 */
#define THEME_TEXT        0xF759   /* #F5EBD0 暖白 主要文字 */
#define THEME_TEXT_DIM    0xB572   /* #B8AD91 暖灰 次要文字 */

/* ---------------- 强调层 ---------------- */
#define THEME_ACCENT      0xFF60   /* #FFF000 亮黄 主强调 */
#define THEME_ACCENT2     0xFD60   /* #FFB000 金橙 次强调 */
#define THEME_ACCENT3     0xFB20   /* #FF6500 烈焰橙 辅助强调 */
#define THEME_AMBER       0xED29   /* #F0A64A 暖琥珀 缓冲/提示/选中 */
#define THEME_OK          0x9E27   /* #9BC53D 暖橄榄绿 正常/已连接 */
#define THEME_WARN        0xFD60   /* #FFB000 金橙 信号弱/警告 */
#define THEME_ERR         0xF988   /* #FF3045 炽热红 错误/断流 */

/* ---------------- 按钮 ---------------- */
#define THEME_BTN_TOP     0x2923   /* #2A2418 常规按钮渐变上 */
#define THEME_BTN_BOT     0x18C2   /* #1B1710 常规按钮渐变下 */
#define THEME_BTN_EDGE    0x5225   /* #55452B 常规按钮 1px 描边 */
#define THEME_BTN_PRI_TOP 0xFF60   /* #FFF000 播放键(选中)渐变上 */
#define THEME_BTN_PRI_BOT 0xFD60   /* #FFB000 播放键(选中)渐变下 */
#define THEME_BTN_PRI_FG  0x1082   /* #10100D 深炭黑 播放键内图标/文字 */

/* ---------------- 频谱绘图区 ---------------- */
#define THEME_SDR_BG      0x0841   /* #0A0906 绘图区底色 (比全局底更沉) */
#define THEME_SDR_GRID    0x20E2   /* #241C10 暗金棕 虚线网格 */
#define THEME_SDR_FILL    0x28E1   /* #2A1D0C 半透明填充底色 */
#define THEME_SDR_NOISE   0x49E4   /* #4A3B22 底噪毛刺线 */
#define THEME_SDR_AXIS    0x6AC7   /* #6A5A3A 频率轴刻度 */

/* ---------------- 频谱熔岩 5 档 (全屏最亮) ---------------- */
#define THEME_LAVA_RED    0xF988   /* #FF3045 炽热红 (最弱) */
#define THEME_LAVA_ORANGE 0xFB20   /* #FF6500 烈焰橙 */
#define THEME_LAVA_GOLD   0xFD60   /* #FFB000 金橙色 */
#define THEME_LAVA_YELLOW 0xFF60   /* #FFF000 亮黄色 */
#define THEME_LAVA_LIME   0xD7E0   /* #D7FF00 荧光黄绿 (最强/峰值) */
