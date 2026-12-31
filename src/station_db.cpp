#include "station_db.h"

#include <string.h>

namespace sdb {

size_t rec_wire_size(const Rec& r) {
  const size_t nl = r.name ? strlen(r.name) : 0;
  const size_t ul = r.url ? strlen(r.url) : 0;
  const size_t hl = r.hlsUrl ? strlen(r.hlsUrl) : 0;
  return kRecFixed + 1 + nl + 2 + ul + 2 + hl;
}

static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t rec_write(const Rec& r, uint8_t* buf, size_t cap) {
  const size_t need = rec_wire_size(r);
  if (!buf || cap < need) return 0;
  uint8_t* p = buf;
  put32(p, r.idHash);        p += 4;
  put32(p, r.nameHash);      p += 4;
  put32(p, r.coreHash);      p += 4;
  put16(p, (uint16_t)r.votes); p += 2;
  put16(p, r.click);         p += 2;
  put16(p, r.city);          p += 2;
  *p++ = r.prov;
  *p++ = r.level;
  *p++ = r.flags;
  *p++ = r.streamType;
  *p++ = r.verified;
  *p++ = r.coverage;
  *p++ = r.source;
  const size_t nl = r.name ? strlen(r.name) : 0;
  const size_t ul = r.url ? strlen(r.url) : 0;
  const size_t hl = r.hlsUrl ? strlen(r.hlsUrl) : 0;
  if (nl > 255) return 0;
  *p++ = (uint8_t)nl;
  if (nl) { memcpy(p, r.name, nl); p += nl; }
  put16(p, (uint16_t)ul); p += 2;
  if (ul) { memcpy(p, r.url, ul); p += ul; }
  put16(p, (uint16_t)hl); p += 2;
  if (hl) { memcpy(p, r.hlsUrl, hl); p += hl; }
  return (size_t)(p - buf);
}

size_t rec_read_fixed(const uint8_t* buf, size_t len, Rec* out, WireLens* lens) {
  if (!buf || !out || len < kRecFixed + 1) return 0;
  const uint8_t* p = buf;
  out->idHash = get32(p);        p += 4;
  out->nameHash = get32(p);      p += 4;
  out->coreHash = get32(p);      p += 4;
  out->votes = (int16_t)get16(p); p += 2;
  out->click = get16(p);         p += 2;
  out->city = get16(p);          p += 2;
  out->prov = *p++;
  out->level = *p++;
  out->flags = *p++;
  out->streamType = *p++;
  out->verified = *p++;
  out->coverage = *p++;
  out->source = *p++;
  const size_t nl = *p++;
  if (len < kRecFixed + 1 + nl + 2) return 0;
  out->name = (const char*)p;
  p += nl;
  const size_t ul = get16(p); p += 2;
  if (len < (size_t)(p - buf) + ul + 2) return 0;
  out->url = (const char*)p;
  p += ul;
  const size_t hl = get16(p); p += 2;
  if (len < (size_t)(p - buf) + hl) return 0;
  out->hlsUrl = (const char*)p;
  p += hl;
  if (lens) { lens->name = nl; lens->url = ul; lens->hls = hl; }
  return (size_t)(p - buf);
}

size_t estimate_wire_size(const Rec* recs, int n) {
  size_t total = kHeaderSize;
  for (int i = 0; i < n; ++i) total += rec_wire_size(recs[i]);
  return total;
}

}  // namespace sdb
