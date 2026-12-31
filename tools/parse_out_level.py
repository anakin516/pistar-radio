# -*- coding: utf-8 -*-
"""CityRadio V1.0.51 [OUT]/[LIM] 输出电平日志解析器 (PC 侧参考实现)

用法:
    python parse_out_level.py <日志文件> [<日志文件> ...] [--csv <输出.csv>]

口径 (与固件 src/audio.cpp V1.0.51 逐条对应):
  * 限幅=命中/总数 : 分子分母都是 **int16 样本数 (左右声道合计)**。
        总数 = 本秒送进 apply_output_gain() 的 int16 样本数 = 帧数 x 2
             = 采样率 x 2 (48 kHz 立体声 = 96000 / 秒)
        命中 = 增益后 |v| > 26214 (0.8 FS) 的 int16 样本数 (左右声道各计一次)
        占比 = 命中 / 总数。**与声道口径无关** —— 分子分母同比例缩放,
             所以"每声道口径"与"双声道合计口径"算出的占比%完全相同,
             差 2 倍的只有那两个绝对值。
  * 峰前 / 峰后 : 增益后 / 软限幅后, 左右声道合并的最大绝对值
             -> 对应 PC 侧 astats 的 max(左声道峰值, 右声道峰值)
  * 源峰       : 峰前 - 增益 = 源侧等效峰值 (增益前), 直接与 astats 每声道峰值比
  * RMS        : 增益后、限幅后, 两个声道全部 int16 样本的均方根
             -> 对应 PC 侧 astats 的"两声道功率平均 RMS"

符号口径 (V1.0.54 起):
  * RMS / 峰前 / 源峰 / 峰后 / 增益 五个字段的符号**可选**;
  * 但**数值非 0 时必须带显式符号** (+ / -), 否则该行判"解析失败"。
    - 固件 V1.0.54 起零值打印 "0.00" (不带符号), 非零仍带符号;
    - V1.0.50 的回归 (负值丢符号) 因此仍然会被抓住。

统计口径:
  * 只用"样本数 >= 0.95 x 采样率 x 2"的秒做削波与电平统计 (断流/欠载秒剔除)
  * 断流秒单独计数, 不混进占比分母
"""
import csv, os, re, sys

F_RMS  = re.compile(r"RMS=([+-]?[0-9]+[.][0-9]+) dBFS")
F_PRE  = re.compile(r"峰前=([+-]?[0-9]+[.][0-9]+) dBFS")
F_SRC  = re.compile(r"源峰=([+-]?[0-9]+[.][0-9]+) dBFS")
F_POST = re.compile(r"峰后=([+-]?[0-9]+[.][0-9]+) dBFS")
F_LIM  = re.compile(r"限幅=([0-9]+)/([0-9]+)[(]([0-9]+[.][0-9]+)[%)]")
F_VOL  = re.compile(r"音量=([0-9]+)")
F_GAIN = re.compile(r"增益=([+-]?[0-9]+[.][0-9]+) dB")
F_RATE = re.compile(r"采样率=([0-9]+)")

G_MIN_DB, G_MAX_DB = -45.0, 12.0
V_MIN, V_MAX = 10, 100


def expect_gain_db(vol):
    """按固件音量曲线重算增益 (AUDIO_GAIN_MIN_DB/MAX_DB, 与 radio_config.h 一致)"""
    v = max(V_MIN, min(V_MAX, vol))
    return G_MIN_DB + (v - V_MIN) * (G_MAX_DB - G_MIN_DB) / float(V_MAX - V_MIN)


def num(m):
    return float(m.group(1)) if m else None


def parse_line(line):
    out = {}
    m = F_LIM.search(line)
    if not m:
        return None
    out["hit"] = int(m.group(1))
    out["tot"] = int(m.group(2))
    out["pct"] = float(m.group(3))
    for k, rx in (("rms", F_RMS), ("pre", F_PRE), ("src", F_SRC),
                  ("post", F_POST), ("gain", F_GAIN)):
        mm = rx.search(line)
        if not mm:
            return None
        raw = mm.group(1)
        val = float(raw)
        # V1.0.54 符号口径: 符号**可选**, 但**非零必须带显式符号**。
        #   - 固件 V1.0.54 起零值打 "0.00" (不带符号), 非零仍带 + / -;
        #   - V1.0.50 的回归 (负值丢符号, "-0.44" 打成 "0.44") 仍会被这里抓住
        #     (非零且无符号 -> 判解析失败)。
        if raw[0] not in "+-" and val != 0.0:
            return None
        out[k] = val
    mm = F_VOL.search(line)
    if not mm:
        return None
    out["vol"] = int(mm.group(1))
    mm = F_RATE.search(line)
    out["rate"] = int(mm.group(1)) if mm else 0
    return out


def pctile(vals, q):
    if not vals:
        return None
    s = sorted(vals)
    k = (len(s) - 1) * q
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def main(argv):
    csv_out = None
    files = []
    i = 0
    while i < len(argv):
        if argv[i] == "--csv":
            i += 1
            csv_out = argv[i] if i < len(argv) else None
        else:
            files.append(argv[i])
        i += 1
    if not files:
        print(__doc__)
        return 2

    rows = []
    lim_events = 0
    bad = 0
    for path in files:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for ln in f:
                if "[OUT]" in ln:
                    r = parse_line(ln)
                    if r is None:
                        bad += 1
                        continue
                    r["kind"] = "OUT"
                    r["src_line"] = path
                    r["full"] = 1 if (r["tot"] > 0 and r["rate"] > 0 and
                                     r["tot"] >= 0.95 * r["rate"] * 2) else 0
                    rows.append(r)
                elif "[LIM]" in ln:
                    lim_events += 1

    tot_sec = len(rows)
    valid = [r for r in rows if r["tot"] > 0]
    full = [r for r in valid if r["rate"] > 0 and
            r["tot"] >= 0.95 * r["rate"] * 2]
    partial = [r for r in valid if not r["full"]]

    hit_sum = sum(r["hit"] for r in full)
    tot_sum = sum(r["tot"] for r in full)
    lim_sec = len([r for r in full if r["hit"] > 0])
    over_sec = len([r for r in full if r["pre"] > 0.0])
    srcs = [r["src"] for r in full]
    rmss = [r["rms"] for r in full]

    print("日志文件        :", ", ".join(files))
    print("[OUT] 行        : %d (解析失败 %d)" % (tot_sec, bad))
    print("[LIM] 事件      : %d" % lim_events)
    print("有效秒(有样本) : %d   满样本秒(>=0.95x率x2) %d   断流/欠载秒 %d"
          % (len(valid), len(full), len(partial)))
    if full:
        print("限幅总占比      : %.4f%%  (%d / %d 个 int16 样本, 左右声道合计)"
              % (100.0 * hit_sum / tot_sum, hit_sum, tot_sum))
        print("限幅秒占比      : %.2f%%  (%d / %d 秒)"
              % (100.0 * lim_sec / len(full), lim_sec, len(full)))
        print("过载秒(峰前>0)  : %d / %d" % (over_sec, len(full)))
        print("源峰 P50/P95/max: %.2f / %.2f / %.2f dBFS"
              % (pctile(srcs, 0.50), pctile(srcs, 0.95), max(srcs)))
        print("源峰 min        : %.2f dBFS" % min(srcs))
        print("RMS P50/P95     : %.2f / %.2f dBFS"
              % (pctile(rmss, 0.50), pctile(rmss, 0.95)))
        vols = sorted(set(r["vol"] for r in full))
        print("音量档          :", vols)
        dev = 0.0
        for r in full:
            d = abs(r["gain"] - expect_gain_db(r["vol"]))
            if d > dev:
                dev = d
        print("增益一致性      : 由音量重算 vs 日志, 最大偏差 %.4f dB" % dev)
    else:
        print("无满样本秒, 不做统计")

    if csv_out:
        with open(csv_out, "w", encoding="utf-8", newline="") as f:
            w = csv.writer(f)
            w.writerow(["rms_dbfs", "pre_dbfs", "src_dbfs", "post_dbfs",
                         "lim_hit", "lim_tot", "lim_pct", "vol", "gain_db",
                         "rate", "full_sample"])
            for r in rows:
                w.writerow([r["rms"], r["pre"], r["src"], r["post"],
                            r["hit"], r["tot"], r["pct"], r["vol"],
                            r["gain"], r["rate"], r["full"]])
        print("CSV 已写入      :", csv_out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
