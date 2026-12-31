# -*- coding: utf-8 -*-
"""
从 Radio Browser 导出中国区全量电台, 生成 tools/host/gen_station_db.exe 要的 TSV。

用法:
    python tools/host/fetch_stations.py [输出 tsv]

说明:
  - 只做「抓 + 落 TSV」, 分类/去重/序列化全部交给 gen_station_db.exe
    (它复用固件同一份 C++ 代码, 避免 Python 重写一遍导致与设备端不一致)。
  - 抓的是 hidebroken=false 的全量, 由 gen_station_db 自己按 lastcheckok 过滤,
    这样「失效台」的统计才是真的。
  - 每页 1000 条, 翻页之间 sleep 0.6 秒, 遵守 Radio Browser 的公开接口礼仪。
"""
import json
import sys
import time
import urllib.request

UA = {"User-Agent": "CityRadio-Radio-DB/1.0 (station database build; local)"}
MIRRORS = [
    "https://de1.api.radio-browser.info",
    "https://de2.api.radio-browser.info",
    "https://all.api.radio-browser.info",
]


def get(query):
    last = None
    for m in MIRRORS:
        try:
            req = urllib.request.Request(m + "/json/stations/search" + query, headers=UA)
            with urllib.request.urlopen(req, timeout=60) as f:
                return json.loads(f.read().decode("utf-8"))
        except Exception as e:  # noqa
            last = e
            time.sleep(0.8)
    raise RuntimeError("所有镜像都失败: %s (%s)" % (query, last))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "stations_full.tsv"
    rows = []
    off = 0
    while True:
        d = get("?countrycode=CN&hidebroken=false&limit=1000&offset=%d" % off)
        if not d:
            break
        rows += d
        print("offset %5d -> %4d 条, 累计 %d" % (off, len(d), len(rows)), flush=True)
        off += 1000
        if len(d) < 1000:
            break
        time.sleep(0.6)

    with open(out, "w", encoding="utf-8") as f:
        for s in rows:
            url = (s.get("url_resolved") or s.get("url") or "").replace("\t", " ")
            f.write("\t".join([
                s.get("stationuuid") or "",
                (s.get("name") or "").replace("\t", " ").replace("\n", " "),
                (s.get("state") or "").replace("\t", " "),
                (s.get("codec") or "").replace("\t", " "),
                str(s.get("hls") or 0),
                str(s.get("votes") or 0),
                str(s.get("clickcount") or 0),
                str(s.get("bitrate") or 0),
                url,
            ]) + "\n")
    ok = sum(1 for s in rows if s.get("lastcheckok") == 1)
    print("写出 %s: %d 条 (lastcheckok=1 的 %d 条, 失效 %d 条)"
          % (out, len(rows), ok, len(rows) - ok))


if __name__ == "__main__":
    main()
