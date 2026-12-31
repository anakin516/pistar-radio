# -*- coding: utf-8 -*-
"""构建辅助: 把编译机主目录前缀映射成中性路径。

ESP-IDF / Arduino-ESP32 框架里的 log_e / assert 展开会带 __FILE__,
默认会把编译机的用户目录绝对路径写进固件只读数据段 (例如
"C:\\Users\\<name>\\.platformio\\packages\\...").
这里在编译参数里加 -fmacro-prefix-map / -ffile-prefix-map, 把这些路径
统一映射到 "/builder/...", 让固件里不残留编译机信息, 也不影响任何功能.

在 platformio.ini 里通过 extra_scripts = pre:scripts/pio_clean_paths.py 加载。
"""
import os

Import("env")  # noqa: F821  (PlatformIO extra script 注入)

home = os.environ.get("USERPROFILE") or os.path.expanduser("~")
home = os.path.abspath(home).replace("\\", "/").rstrip("/")
if home and home not in ("/", ""):
    env.Append(
        CCFLAGS=[
            "-fmacro-prefix-map=%s=/builder" % home,
            "-ffile-prefix-map=%s=/builder" % home,
        ]
    )
    print("[pio_clean_paths] path prefix map: %s -> /builder" % home)
