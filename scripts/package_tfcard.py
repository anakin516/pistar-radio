#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
把编译好的网络收音机固件打包进 TF 卡载荷目录
---------------------------------------------------------------
做三件事:
  1. 复制 .pio/build/esp32-s3/firmware.bin -> <payload>/PiStarRadio_V<ver>_<date>.bin
  2. 把新固件登记进 firmwares.json
  3. 重算 SHA256SUMS.txt

用法:
    python scripts/package_tfcard.py [--payload <目录>] [--version 1.0.0]

默认载荷目录: <工程根>/tfcard_payload
"""
import argparse
import hashlib
import json
import os
import shutil
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_PAYLOAD = os.path.join(ROOT, "tfcard_payload")
BUILD_BIN = os.path.join(ROOT, ".pio", "build", "esp32-s3", "firmware.bin")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--payload", default=DEFAULT_PAYLOAD)
    ap.add_argument("--version", default=None)
    ap.add_argument("--title", default="城市网络收音机")
    ap.add_argument("--prune-previous", action="store_true",
                    help="删除载荷目录里旧版本的收音机固件 (只留最新)")
    args = ap.parse_args()

    if not os.path.isfile(BUILD_BIN):
        print("[错误] 找不到编译产物: %s" % BUILD_BIN)
        print("       先执行 platformio run")
        return 1

    payload = os.path.abspath(args.payload)
    if not os.path.isdir(payload):
        os.makedirs(payload, exist_ok=True)

    version = args.version
    if not version:
        ini = os.path.join(ROOT, "include", "radio_config.h")
        with open(ini, "r", encoding="utf-8") as fp:
            for line in fp:
                if line.startswith("#define RADIO_VERSION"):
                    version = line.split('"')[1]
                    break
    version = version or "1.0.0"

    date = time.strftime("%Y%m%d")
    iso_date = time.strftime("%Y-%m-%d")
    fname = "PiStarRadio_V%s_%s.bin" % (version, date)
    target = os.path.join(payload, fname)

    shutil.copyfile(BUILD_BIN, target)
    size = os.path.getsize(target)
    print("[打包] %s  (%d 字节)" % (fname, size))

    # ---- 删除旧版本收音机固件 (卡上只保留一个, 免得菜单里出现两台收音机) ----
    if args.prune_previous:
        for name in sorted(os.listdir(payload)):
            if name.startswith("PiStarRadio_V") and name.endswith(".bin") and name != fname:
                os.remove(os.path.join(payload, name))
                print("[打包] 删除旧版 %s" % name)

    # ---- firmwares.json ----
    jpath = os.path.join(payload, "firmwares.json")
    meta = {}
    if os.path.isfile(jpath):
        with open(jpath, "r", encoding="utf-8") as fp:
            meta = json.load(fp)

    meta.setdefault("schema", 2)
    meta.setdefault("generator", "CityRadio 多固件卡")
    meta.setdefault("board", "LCDWIKI ES3C40P (ESP32-S3 N16R8, 16MB Flash)")
    meta.setdefault("partition_table", "default_16MB.csv")
    meta.setdefault("slots", {
        "ota_0": "0x10000 (6.25 MB) - 业务固件槽 (app0)",
        "ota_1": "0x650000 (6.25 MB) - 引导程序槽 (app1)",
    })
    meta.setdefault("nvs", "0x9000 (20 KB) - 刷固件只写 OTA 槽, NVS 不碰, 配置永久保留")
    meta.setdefault("otadata", "0xe000 (8 KB) - 只用于选择启动槽")
    meta["generated"] = time.strftime("%Y-%m-%dT%H:%M:%S+08:00")

    entry = {
        "file": fname,
        "title": args.title,
        "version": "V" + version,
        "date": iso_date,
        "type": "app",
        "size": size,
        "md5": md5(target),
        "sha256": sha256(target),
        "notes": "网络收音机: Radio Browser 目录 + IP 城市定位 + MP3 流播放 (ES8311 功放输出); 支持 chunked 分帧与 ICY 元数据",
        "install_hint": "由引导程序写入 ota_0 后切换启动分区; 设置里可重启回引导程序换固件",
    }
    items = [f for f in meta.get("firmwares", []) if f.get("file") != fname]
    # 丢掉文件已不存在的条目 (例如被 prune 掉的旧收音机)
    present = set(os.listdir(payload))
    items = [f for f in items if f.get("file") in present]
    items.append(entry)
    meta["firmwares"] = items

    with open(jpath, "w", encoding="utf-8") as fp:
        json.dump(meta, fp, ensure_ascii=False, indent=2)
    print("[打包] firmwares.json 已更新")

    # ---- SHA256SUMS.txt ----
    # 只覆盖"卡上真正存在"的文件: 清单里的固件 + firmwares.json + README.txt
    card_files = [x["file"] for x in items] + ["firmwares.json", "README.txt"]
    lines = []
    for name in card_files:
        p = os.path.join(payload, name)
        if not os.path.isfile(p):
            continue
        lines.append("%s  %s" % (sha256(p), name))
    with open(os.path.join(payload, "SHA256SUMS.txt"), "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines) + "\n")
    print("[打包] SHA256SUMS.txt 已重算 (%d 个文件)" % len(lines))

    print("")
    print("把下面这些文件拷到 TF 卡根目录:")
    print("  %s" % fname)
    print("  firmwares.json")
    print("  SHA256SUMS.txt")
    print("然后插卡上电, 用引导程序选择「%s」即可。" % args.title)
    return 0


if __name__ == "__main__":
    sys.exit(main())
