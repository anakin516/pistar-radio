#pragma once

/*
 * 内置兜底电台表 (纯 C++, 不依赖 Arduino / SPIFFS, 主机侧测试台也要用)
 *
 * V1.0.67: 原先这两张表在 catalog.cpp 里 (kFallback / kNationalBuiltin)。
 *   抽出来是为了让「行政区划完全识别不出来 -> 全国级 + 内置兜底」这条路径
 *   能在主机上断言 (见 recommend.h 的 builtin_supplement)。
 *   内容与顺序与抽出前完全一致。
 */

namespace sbuiltin {

struct Entry {
  const char* name;
  const char* url;   /* MP3 播放地址 */
};

/* 兜底电台: 直接来自 Radio Browser 的热门中文电台 (2026-12 实测), 目录不可用时保证能听 */
inline constexpr Entry kFallback[] = {
  { "CNR-1 中国之声",        "http://lhttp.qtfm.cn/live/15318317/64k.mp3" },
  { "国际新闻",              "http://lhttp.qtfm.cn/live/20500172/64k.mp3" },
  { "第一财经",              "http://lhttp.qingting.fm/live/276/64k.mp3" },
  { "怀集音乐之声",          "http://lhttp.qingting.fm/live/4804/64k.mp3" },
  { "清晨音乐台",            "http://lhttp.qingting.fm/live/4915/64k.mp3" },
  { "两广之声音乐台",        "http://lhttp.qtfm.cn/live/20500149/64k.mp3" },
  { "AsiaFM亚洲经典台",      "http://lhttp.qingting.fm/live/5021912/64k.mp3" },
  { "动听音乐台",            "http://lhttp-hw.qtfm.cn/live/5022107/64k.mp3" },
};
inline constexpr int kFallbackNum = (int)(sizeof(kFallback) / sizeof(kFallback[0]));

/* 内置国家级广播 (= kFallback 的前三条, 单独列出来给国家级路径用) */
inline constexpr Entry kNational[] = {
  { "CNR-1 中国之声", "http://lhttp.qtfm.cn/live/15318317/64k.mp3" },
  { "国际新闻",       "http://lhttp.qtfm.cn/live/20500172/64k.mp3" },
  { "第一财经",       "http://lhttp.qingting.fm/live/276/64k.mp3" },
};
inline constexpr int kNationalNum = (int)(sizeof(kNational) / sizeof(kNational[0]));

}  // namespace sbuiltin
