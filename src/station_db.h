#pragma once

/*
 * 全国电台数据库 —— 记录结构与磁盘格式 (纯 C++, 不依赖 Arduino / SPIFFS)
 *
 * 落点: SPIFFS 上的 /stations.bin (板载 3.5 MB 空闲分区, 不进 flash, 不动分区表)。
 * 独立性: 数据库是一个独立数据文件, 与主程序代码分离, 后续可单独更新。
 *
 * 硬性口径:
 *   - 记录里**没有**电台自己的经纬度。距离一律用「电台所属市/县的行政驻地坐标」
 *     (region::kAdminPoints), 因为覆盖率审计证实 Radio Browser 的 geo 坐标
 *     78 个里 47 个是同一个占位值、4 个在境外, 不可用。
 *   - coverage (覆盖范围) 只表示「台名/state 明确声明的服务区域」, 不是射频覆盖。
 *     coverage == kCoverNone 时调用方不得自行假设覆盖范围。
 *   - verified 只来自 lastcheckok 与实测, 不自己编状态。
 */

#include <stddef.h>
#include <stdint.h>

namespace sdb {

constexpr uint32_t kMagic      = 0x52334142u;   /* "AB3R" 小端 */
constexpr uint16_t kVersion    = 1;
constexpr uint16_t kNoCity     = 0xFFFF;
constexpr uint8_t  kNoProv     = 0xFF;

enum StreamType : uint8_t {
  kStreamNone   = 0,
  kStreamMp3    = 1,
  kStreamHls    = 2,
  kStreamBoth   = 3,
};

enum Verified : uint8_t {
  kVerifyUnknown  = 0,
  kVerifyLastOk   = 1,   /* 目录 lastcheckok == 1 */
  kVerifyProbed   = 2,   /* 实测 playlist/流地址可取 */
  kVerifyDead     = 3,   /* 已知失效 */
};

enum Coverage : uint8_t {
  kCoverNone     = 0,   /* 未声明 -> 不得假设覆盖范围 */
  kCoverProvince = 1,   /* 明确声明覆盖本省 (省级台) */
  kCoverCity     = 2,   /* 明确声明覆盖本市 (市级台) */
  kCoverCross    = 3,   /* 已核实的跨区覆盖 (只能来自人工白名单) */
};

enum Source : uint8_t {
  kSourceBuiltin = 0,
  kSourceRadioBrowser = 1,
  kSourceOfficialCdn  = 2,
  kSourceCustom       = 3,
};

struct Rec {
  uint32_t idHash;      /* stationuuid 的 FNV-1a */
  uint32_t nameHash;    /* 规范化台名的 FNV-1a */
  uint32_t coreHash;    /* 核心台名 FNV-1a, 去重主键 (见 scl::core_name_hash) */
  int16_t  votes;
  uint16_t click;       /* clickcount, 饱和到 65535 */
  uint16_t city;        /* region::city 索引, kNoCity = 无 */
  uint8_t  prov;        /* region::prov 索引, kNoProv = 无 */
  uint8_t  level;       /* scl::Level */
  uint8_t  flags;       /* scl::Flags */
  uint8_t  streamType;  /* StreamType */
  uint8_t  verified;    /* Verified */
  uint8_t  coverage;    /* Coverage */
  uint8_t  source;      /* Source */
  const char* name;     /* 指向字符串池 (UTF-8) */
  const char* url;      /* MP3, 可为空串 */
  const char* hlsUrl;   /* HLS, 可为空串 */
};

/* ---- 磁盘格式 ----
 * Header (20 B, 小端):
 *   u32 magic | u16 version | u16 count | u32 provMask | u32 timestamp | u32 reserved
 * Record:
 *   u32 idHash | u32 nameHash | u32 coreHash | i16 votes | u16 click | u16 city | u8 prov | u8 level
 *   u8 flags | u8 streamType | u8 verified | u8 coverage | u8 source
 *   u8 nameLen | name bytes | u16 urlLen | url bytes | u16 hlsLen | hls bytes
 */
constexpr size_t kHeaderSize = 20;
constexpr size_t kRecFixed   = 4 + 4 + 4 + 2 + 2 + 2 + 1 + 1 + 1 + 1 + 1 + 1 + 1;

struct Header {
  uint32_t magic = kMagic;
  uint16_t version = kVersion;
  uint16_t count = 0;
  uint32_t provMask = 0;    /* bit i = 省 i 的数据已在库里 */
  uint32_t timestamp = 0;
  uint32_t reserved = 0;
};

/* 一条记录序列化后要多少字节 */
size_t rec_wire_size(const Rec& r);

/* 把一条记录写进 buf (cap 不足返回 0), 返回写入字节数 */
size_t rec_write(const Rec& r, uint8_t* buf, size_t cap);

/*
 * 从 buf 解析一条记录, 返回消耗的字节数, 失败返回 0。
 * 注意: 磁盘格式里字符串**没有 NUL 结尾**, out->name/url/hlsUrl 只是指向 buf 的
 * 临时指针, 长度必须从 WireLens 取, 调用方要自己拷进字符串池。
 */
struct WireLens { size_t name = 0; size_t url = 0; size_t hls = 0; };
size_t rec_read_fixed(const uint8_t* buf, size_t len, Rec* out, WireLens* lens = nullptr);

/* 估算: 把 n 条记录序列化后的总字节数 */
size_t estimate_wire_size(const Rec* recs, int n);

}  // namespace sdb
