# -*- coding: utf-8 -*-
"""PC 侧源电平基线生成器 —— 与板端 tools/parse_out_level.py 严格对称

用途: 判据 2 (增益链路自洽) 需要两侧各出一份"逐秒序列"再比 P50/P95。
  · 板端: tools/parse_out_level.py 读设备日志 -> 逐秒 源峰 / RMS / 限幅占比
  · PC 侧: 本脚本读直播流 -> 逐秒 峰值 / RMS, 两侧口径一一对应,
           差值直接就是判据 2 的 dP50 / dP95。

口径 (与固件 src/audio.cpp V1.0.51 逐条对应):
  · 满刻度: 32768 (板端 amp_dbfs_c100: (float)a / 32768.0f;
             RMS: sqrt(sumSq/cnt)/32768)。故 0 dBFS == 32768。
  · 合并峰值(浮点直读 peak_float_dbfs): 该秒内左右声道合并的最大绝对值, 不做钳位。
             与 PC 侧 astats "Peak level dB" 同域 -> **判据 3 的分支列**
             (判据 3 要看"PC 侧该窗口有没有 > 0 dBFS 的瞬态")。
  · 合并峰值(i16 量化 peak_i16_dbfs): round(x*32767) 并钳到 32767, 再除 32768 换 dBFS。
             与板端「源峰」同域 (板端源样本是 int16, 上限即 32767 -> -0.0003 dBFS,
             板端日志显示为 -0.00) -> **判据 2 的比较列**。
  · 合并 RMS (rms_dbfs): sqrt(该秒内全部样本 x^2 之和 / 样本总数), 含两个声道。
             与板端 s_outSumSq/s_outCount 同口径 -> **判据 6 的比较列**。
  · 分位数: 与板端解析器同一个线性插值 pctile (k=(n-1)q), 两边可直接比。

已知口径差 (写进报告, 不要当噪声):
  1) 解码器不同: PC 侧 ffmpeg 浮点解码 -> 钳到 i16; 板端 minimp3/Helix 定点解码 -> int16。
     域相同 (i16, 满刻度 32768) 但解码器不同, 存在符号与幅度都未知的系统性偏差,
     这部分已经包含在 1.0 dB 阈值里。
  2) 样本集合不同: 板端只统计"满样本秒"(tot >= 0.95 x 采样率 x 2), 断流秒被剔除;
     PC 侧每一行都是满样本秒。报告里要同时写板端的"满样本秒数 / 总秒数"(覆盖率)。
  3) samples 列: PC 侧 = 采样率 x 声道数 (单声道源为 x1); 板端 = 采样率 x 2
     (单声道源在固件内复制成 L=R)。**不要拿这一列对表**。
  4) 本工具的"秒"是**样本数秒**(rate x ch 个样本), 不是墙钟秒; 与板端日志对表靠墙钟对齐。
  5) 直播流可能提前结束 (HLS 播放列表发完就断): 本工具会自动续抓, 但续抓前后
     内容可能不连续 -> 对表请用 P50/P95 (分布) 判据, 不要逐秒一一配对。

用法:
    python pc_ref_level.py <URL> [--seconds 300] [--label fm974]
                            [--csv out.csv] [--json out.json]
                            [--rate 48000] [--channels 2] [--ffmpeg PATH]
                            [--no-adts-check] [--no-retry]

输出:
    终端  汇总 (P50/P95/max) + 三列对应到哪个判据 + HE-AAC 告警 + ffmpeg 错误尾
    CSV    逐秒序列 (与板端逐秒序列同粒度)
    JSON   汇总结构化结果

依赖: ffmpeg (便携版在 <脚本所在目录>/tools/ffmpeg/ffmpeg-9.1-essentials_build/bin/ffmpeg.exe,
      亦可用 --ffmpeg 指定或放到 PATH)。
"""
import argparse
import array
import collections
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import time
from operator import mul

FULL = 32768.0
I16MAX = 32767
SR_TABLE = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
            16000, 12000, 11025, 8000, 7350]
MAX_ATTEMPTS = 12


def find_ffmpeg(explicit=''):
    """按优先级找 ffmpeg: --ffmpeg > 脚本目录附近的便携版 > PATH。"""
    cands = []
    if explicit:
        cands.append(explicit)
    here = os.path.dirname(os.path.abspath(__file__))
    rel = os.path.join('tools', 'ffmpeg', 'ffmpeg-9.1-essentials_build',
                       'bin', 'ffmpeg.exe')
    for base in (here, os.path.dirname(here), os.path.dirname(os.path.dirname(here))):
        cands.append(os.path.join(base, rel))
    for name in ('ffmpeg.exe', 'ffmpeg'):
        p = shutil.which(name)
        if p:
            cands.append(p)
    for c in cands:
        if c and os.path.isfile(c):
            return c
    return ''


def probe(ff, url):
    """探测采样率/声道/编码名。"""
    import re
    cmd = [ff, '-hide_banner', '-nostats', '-rw_timeout', '20000000',
           '-t', '2', '-i', url, '-f', 'null', '-']
    p = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    rate, ch, codec = 0, 0, ''
    for ln in p.stderr.splitlines():
        s = ln.strip()
        if s.startswith('Stream #') and 'Audio:' in s:
            m = re.search(r'Audio:\s*([A-Za-z0-9_]+)', s)
            if m:
                codec = m.group(1).lower()
            m = re.search('([0-9]{4,6}) Hz', s)
            if m:
                rate = int(m.group(1))
            if 'stereo' in s:
                ch = 2
            elif 'mono' in s:
                ch = 1
            break
    return rate, ch, codec


def adts_core_rate(ff, url, seconds=6):
    """抓一段裸 ADTS, 解析 sampling_frequency_index -> core 采样率。

    返回 (core_rate, frame_cnt, dist)。core_rate == 0 表示不是 ADTS (例如 MP3),
    不做 SBR 检查。
    """
    cmd = [ff, '-hide_banner', '-nostats', '-loglevel', 'error',
           '-rw_timeout', '30000000', '-t', str(seconds), '-i', url,
           '-vn', '-c:a', 'copy', '-f', 'adts', '-']
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=90)
    except Exception:
        return (0, 0, {})
    d = p.stdout or b''
    i = 0
    n = 0
    rates = collections.Counter()
    while i < len(d) - 7 and n < 2000:
        if d[i] == 0xFF and (d[i + 1] & 0xF0) == 0xF0:
            sf = (d[i + 2] >> 2) & 0x0F
            fl = ((d[i + 3] & 0x03) << 11) | (d[i + 4] << 3) | ((d[i + 5] >> 5) & 0x07)
            rates[SR_TABLE[sf] if sf < len(SR_TABLE) else -1] += 1
            n += 1
            i += fl if fl > 7 else 7
        else:
            i += 1
    if not n:
        return (0, 0, {})
    return (rates.most_common(1)[0][0], n, dict(rates))


def pctile(vals, q):
    """与板端 tools/parse_out_level.py 的 pctile 完全一致 (线性插值)。"""
    if not vals:
        return None
    s = sorted(vals)
    k = (len(s) - 1) * q
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def db(v):
    if v <= 0:
        return -100.0
    return 20.0 * math.log10(v)


def db_i16(v):
    """i16 域 dBFS: 满刻度 32768。"""
    if v <= 0:
        return -100.0
    return 20.0 * math.log10(v / FULL)


def to_i16(amp):
    """浮点幅度 -> i16 量化(满刻度 32767), 供与板端同域比较。"""
    q = int(round(amp * I16MAX))
    if q > I16MAX:
        q = I16MAX
    if q < 0:
        q = 0
    return q


def capture(ff, url, seconds, rate, ch, start_sec, max_samples=0):
    """抓一段音频, 返回 (逐秒行, stderr 文本, ffmpeg 返回码)。

    · stderr 落临时文件: 绝不能用 PIPE 却不读 —— 分段失败刷屏会把管道写满, 死锁。
    · -t 放在 -i **之前** (输入时长限制)。2026-12-23 受控实验 (BRTV fm974,
      双方独立复现, E3/E4/C1 逐字节一致):
        前置 + 解码 -> 6.000 s 读满;   后置 + 解码 -> 2.880 s 提前结束;
        前置/后置 + copy -> 都只有 ~2.8~2.9 s (与 -t 位置无关)。
      根因: 直播沿时间戳不连续 (ffmpeg 报 "non monotonically increasing dts"),
      输出时间轴跳变会让**后置**的输出时长限制提前触发, 输入侧不受影响。
      另: 前置 -t 同样生效, 两种写法都不会多读 —— 我方早前"前置会多读 3~4 倍"
      的结论是统计脚本 total 累加 bug 造成的假象, 已撤回 (板测方 2026-12-23 指出)。
      另加 max_samples 硬上限, 即使输入侧限制失效也不会多算行。
    · f32le = 4 字节/样本, 余数留到下一块, 否则 frombytes 会抛异常。
    """
    cmd = [ff, '-hide_banner', '-nostats', '-loglevel', 'error',
           '-rw_timeout', '30000000', '-t', str(seconds), '-i', url,
           '-f', 'f32le', '-acodec', 'pcm_f32le', '-']
    efd, errpath = tempfile.mkstemp(prefix='pc_ref_err_', suffix='.log')
    os.close(efd)
    errf = open(errpath, 'wb')
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errf)

    spf = rate * ch
    rows = []
    buf = array.array('f')
    pending = b''
    sec = start_sec
    over = False
    while True:
        chunk = p.stdout.read(65536)
        if not chunk:
            break
        pending += chunk
        n_use = len(pending) - (len(pending) % 4)
        if n_use:
            buf.frombytes(pending[:n_use])
            pending = pending[n_use:]
        n = len(buf)
        off = 0
        if max_samples and len(rows) * spf > max_samples:
            over = True
            break
        while off + spf <= n:
            seg = buf[off:off + spf]
            off += spf
            mx = max(seg)
            mn = min(seg)
            peak = mx if mx > -mn else -mn
            sq = sum(map(mul, seg, seg))
            rms = math.sqrt(sq / spf) if spf else 0.0
            c0 = seg[0::ch]
            ch0 = max(max(c0), -min(c0)) if len(c0) else 0.0
            c1 = seg[1::ch] if ch > 1 else array.array('f')
            ch1 = (max(max(c1), -min(c1))) if len(c1) else None
            rows.append({
                'sec': sec,
                'peak_float_dbfs': db(peak),
                'peak_i16_dbfs': db_i16(to_i16(peak)),
                'rms_dbfs': db(rms),
                'ch0_dbfs': db(ch0),
                'ch1_dbfs': (db(ch1) if ch1 is not None else None),
                'samples': spf,
            })
            sec += 1
        if off < n:
            del buf[:off]
        else:
            del buf[:]
    p.stdout.close()
    try:
        p.wait(timeout=10)
    except Exception:
        try:
            p.kill()
        except OSError:
            pass
        p.wait()
    errf.close()
    try:
        err = open(errpath, 'rb').read().decode('utf-8', 'replace')
        os.unlink(errpath)
    except OSError:
        err = ''
    nsamp = len(rows) * spf + len(buf) + (len(pending) // 4)
    if pending:
        err += ('\n[pc_ref_level] 末尾丢弃 %d 字节 (非整样本)\n' % len(pending))
    if over:
        err += '\n[pc_ref_level] 达到样本上限, 主动结束本次抓取\n'
    return rows, nsamp, err, p.returncode, over


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('url')
    ap.add_argument('--seconds', type=int, default=300)
    ap.add_argument('--label', default='')
    ap.add_argument('--csv', default='')
    ap.add_argument('--json', default='')
    ap.add_argument('--rate', type=int, default=0, help='已知采样率时可跳过探测')
    ap.add_argument('--channels', type=int, default=0)
    ap.add_argument('--ffmpeg', default='')
    ap.add_argument('--no-adts-check', action='store_true',
                    help='跳过 HE-AAC/SBR 防护 (只做 AAC 源时一般不需要关)')
    ap.add_argument('--no-retry', action='store_true',
                    help='直播流提前结束时不续抓')
    a = ap.parse_args()

    ff = find_ffmpeg(a.ffmpeg)
    if not ff:
        print('找不到 ffmpeg: 请用 --ffmpeg 指定, 或把便携版放到 '
              '<脚本目录>/tools/ffmpeg/... 或 PATH')
        return 2

    rate, ch, codec = a.rate, a.channels, ''
    if not rate or not ch:
        rate, ch, codec = probe(ff, a.url)
    if not rate or not ch:
        print('探测失败: 采样率/声道未知, 请用 --rate/--channels 指定')
        return 2

    print('源: %s' % a.url)
    if a.label:
        print('标签: %s' % a.label)
    print('ffmpeg: %s' % ff)
    print('采样率 %d Hz / %d 声道%s / 目标时长 %d 秒'
          % (rate, ch, (' / 编码 ' + codec if codec else ''), a.seconds))

    # ---- HE-AAC / SBR 防护: 板端 Helix 不开 SBR, HE-AAC 源与板端不是同一信号 ----
    sbr_mismatch = False
    adts_core = 0
    if not a.no_adts_check and (codec.startswith('aac') or
                                '.m3u8' in a.url.lower() or '.aac' in a.url.lower()):
        core, nfr, dist = adts_core_rate(ff, a.url)
        if core:
            adts_core = core
            print('ADTS 探测: core 采样率 %d Hz (%d 帧 = %.2f s, 分布 %s)'
                  % (core, nfr, nfr * 1024.0 / float(core), dist))
            if core != rate:
                sbr_mismatch = True
                print('')
                print('  !! 警告: 该源是 HE-AAC/SBR —— ADTS core = %d Hz, '
                      'ffmpeg 输出 = %d Hz' % (core, rate))
                print('  !! 板端 Helix **不开 SBR** (V1.0.15 显式决策), 板端只解 '
                      '%d Hz core;' % core)
                print('  !! 两侧不是同一个信号 -> 本结果 **不可** 用于判据 2 / 判据 6,')
                print('  !! 只能作非严格补充参考。请换纯 AAC-LC 源 (如 BRTV fm974)。')
                print('')
            else:
                print('ADTS core 与 ffmpeg 输出采样率一致 -> 纯 AAC-LC, 与板端同一信号')
        else:
            print('ADTS 探测: 未取到 ADTS 帧 (非 AAC 源, 跳过 SBR 检查)')

    spf = rate * ch
    t0 = time.time()
    print('开始时刻(本地): %s' % time.strftime('%Y-%m-%d %H:%M:%S',
                                           time.localtime(t0)))
    rows = []
    attempts = 0
    empty = 0
    segs = 0
    err_tail = []
    while len(rows) < a.seconds and attempts < MAX_ATTEMPTS:
        need = a.seconds - len(rows)
        # 每次至少请求 12 秒: 直播沿有时只能给出不到 1 秒的音频,
        # 请求太小会凑不满一整秒行, 被误判成"空抓取"。
        req = need if need >= 12 else 12
        ta = time.time()
        new_rows, nsamp, err, rc, over = capture(
            ff, a.url, req, rate, ch, len(rows),
            max_samples=(need * spf) + spf)
        attempts += 1
        if err.strip():
            err_tail.extend(err.splitlines()[-8:])
        if nsamp <= 0:
            empty += 1
            print('  抓取 %d: 没有拿到样本 (ffmpeg rc=%s), 等 10 秒重试 (%d/4)'
                  % (attempts, rc, empty))
            if empty >= 4:
                print('  连续 %d 次空抓取, 停止重试 (直播沿暂时没有新分片)' % empty)
                break
            time.sleep(10)
            continue
        empty = 0
        segs += 1
        rows.extend(new_rows[:need])
        print('  抓取 %d: 本次 %d 秒 (取 %d 行), 累计 %d/%d 秒 (墙钟 %.1f s, rc=%s%s)'
              % (attempts, len(new_rows), len(new_rows[:need]), len(rows),
                 a.seconds, time.time() - ta, rc,
                 ', 达样本上限' if over else ''))
        if not a.no_retry and len(rows) < a.seconds:
            print('    (直播流提前结束, 续抓下一段)')
    t1 = time.time()

    if not rows:
        print('未取到样本')
        if err_tail:
            print('ffmpeg 错误尾:')
            for ln in err_tail[-15:]:
                print('   ', ln)
        return 3

    spf = rate * ch
    total = len(rows) * spf
    pf = [r['peak_float_dbfs'] for r in rows]
    pi = [r['peak_i16_dbfs'] for r in rows]
    rm = [r['rms_dbfs'] for r in rows]
    over_f = len([v for v in pf if v > 0.0])
    over_i = len([r for r in rows if r['peak_i16_dbfs'] >= -0.001])
    audio_sec = total / float(rate * ch) if rate and ch else 0.0
    drift = (t1 - t0) - audio_sec

    print('')
    print('实际取样 %d 个样本 / %d 秒 (音频 %.1f s, 墙钟 %.1f s, 抓取 %d 次)'
          % (total, len(rows), audio_sec, t1 - t0, attempts))
    print('结束时刻(本地): %s' % time.strftime('%Y-%m-%d %H:%M:%S',
                                           time.localtime(t1)))
    if segs > 1:
        print('  注: 本次抓流被切成 %d 段 (直播源提前结束), 段与段之间内容可能不连续'
              ' -> 对表请用 P50/P95 分布判据, 不要逐秒一一配对' % segs)
    if drift > max(3.0, 0.05 * audio_sec):
        print('  注: 墙钟比音频时长多 %.1f s (等新分片), 本工具的"秒"是样本数秒, '
              '与板端日志对表请按墙钟对齐' % drift)
    elif audio_sec > 10 and drift < -0.2 * audio_sec:
        print('  !! 抓流快于实时 %.1f s (墙钟 %.1f s vs 音频 %.1f s) —— 该源是 VOD/'
              '带积压的播放列表, 读到的是**较早的内容**, 与板端时间窗可能不对齐。'
              % (-drift, t1 - t0, audio_sec))
        print('     对表时请确保 PC 侧抓的是直播沿 (live edge) 的内容。')
    if err_tail:
        print('ffmpeg 错误尾 (最后 %d 行):' % len(err_tail[-8:]))
        for ln in err_tail[-8:]:
            print('   ', ln)

    print('')
    print('  [判据 2 比较列] i16 量化峰值 P50/P95/max : %.3f / %.3f / %.3f dBFS'
          % (pctile(pi, 0.5), pctile(pi, 0.95), max(pi)))
    print('  [判据 3 分支列] 浮点峰值   P50/P95/max : %.3f / %.3f / %.3f dBFS'
          % (pctile(pf, 0.5), pctile(pf, 0.95), max(pf)))
    print('  [判据 6 比较列] 合并 RMS   P50/P95     : %.3f / %.3f dBFS'
          % (pctile(rm, 0.5), pctile(rm, 0.95)))
    print('')
    print('  浮点峰值 > 0 dBFS 的秒数            : %d / %d  (PC 侧源是否超过满刻度)'
          % (over_f, len(rows)))
    print('  i16 量化峰值已达满刻度的秒数        : %d / %d  (板端源峰应读到 -0.00)'
          % (over_i, len(rows)))
    if sbr_mismatch:
        print('')
        print('  ** 本次结果是 HE-AAC/SBR 源, 与板端不是同一信号, '
              '不可用于判据 2 / 判据 6 **')

    if a.csv:
        import csv
        with open(a.csv, 'w', encoding='utf-8', newline='') as f:
            w = csv.writer(f)
            w.writerow(['sec', 'peak_float_dbfs', 'peak_i16_dbfs', 'rms_dbfs',
                        'ch0_dbfs', 'ch1_dbfs', 'samples'])
            for r in rows:
                w.writerow([r['sec'], '%.4f' % r['peak_float_dbfs'],
                            '%.4f' % r['peak_i16_dbfs'], '%.4f' % r['rms_dbfs'],
                            '%.4f' % r['ch0_dbfs'],
                            ('%.4f' % r['ch1_dbfs']) if r['ch1_dbfs'] is not None else '',
                            r['samples']])
        print('CSV 已写入: %s' % a.csv)

    if a.json:
        out = {
            'label': a.label,
            'url': a.url,
            'rate': rate,
            'channels': ch,
            'codec': codec,
            'adts_core_rate': adts_core,
            'sbr_mismatch': sbr_mismatch,
            'seconds': len(rows),
            'attempts': attempts,
            'start_local': time.strftime('%Y-%m-%d %H:%M:%S',
                                        time.localtime(t0)),
            'end_local': time.strftime('%Y-%m-%d %H:%M:%S',
                                      time.localtime(t1)),
            'wall_drift_sec': round(drift, 2),
            'peak_i16_dbfs': {'p50': pctile(pi, 0.5), 'p95': pctile(pi, 0.95),
                              'max': max(pi), 'min': min(pi)},
            'peak_float_dbfs': {'p50': pctile(pf, 0.5), 'p95': pctile(pf, 0.95),
                                'max': max(pf), 'min': min(pf)},
            'rms_dbfs': {'p50': pctile(rm, 0.5), 'p95': pctile(rm, 0.95)},
            'over_0dbfs_seconds': over_f,
            'full_scale_seconds': over_i,
        }
        with open(a.json, 'w', encoding='utf-8') as f:
            json.dump(out, f, ensure_ascii=False, indent=2)
        print('JSON 已写入: %s' % a.json)
    return 0


if __name__ == '__main__':
    sys.exit(main())
