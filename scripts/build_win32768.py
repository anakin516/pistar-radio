# -*- coding: utf-8 -*-
"""V1.0.46 构建包装脚本: 把打过补丁的 liblwip.a (TCP 接收窗口 32768) 注入链接, 编完立即还原框架包。

为什么需要它:
  PlatformIO 的 LDF 不会把工程 lib/ 下的预编译 .a 放进链接行 (第 1、2 轮试过, 都被静默忽略),
  所以直接 pio run 出来的是**未打窗口补丁**的固件, 而且**编译不报错**。
  本脚本的做法: 编译期间临时把框架包里的 liblwip.a 换成我们的补丁版, 编译完在 finally 里还原。
  换机器使用时只需改下面两处路径。

用法:
  python scripts/build_win32768.py            # 默认构建, 输出到工程 .pio
  python scripts/build_win32768.py --out DIR  # 指定 PlatformIO 构建目录
"""
import os
import sys
import shutil
import subprocess
import hashlib

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.dirname(HERE)

# --- 需要按机器修改的两处 ---
PIO_HOME = os.path.join(os.environ.get("USERPROFILE", os.path.expanduser("~")), ".platformio")
FW_LIB = os.path.join(PIO_HOME, "packages", "framework-arduinoespressif32-esp32s3-libs", "lib", "liblwip.a")
PATCHED = os.path.join(PROJ, "lib", "liblwip32k", "liblwip32k.a")
# ------------------------------

PIO = os.path.join(PIO_HOME, "penv", "Scripts", "platformio.exe")
BACKUP = os.path.join(HERE, "_liblwip.a.framework-orig")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    out = None
    if "--out" in sys.argv:
        out = sys.argv[sys.argv.index("--out") + 1]

    for p in (FW_LIB, PATCHED, PIO):
        if not os.path.exists(p):
            print("[lwip] 缺少:", p)
            return 1

    if not os.path.exists(BACKUP):
        shutil.copy2(FW_LIB, BACKUP)
        print("[lwip] 已备份框架原始 liblwip.a ->", BACKUP)
    print("[lwip] 框架原始 sha256:", sha256(BACKUP))
    print("[lwip] 补丁版   sha256:", sha256(PATCHED))

    env = os.environ.copy()
    if out:
        env["PLATFORMIO_BUILD_DIR"] = out

    rc = 1
    try:
        shutil.copy2(PATCHED, FW_LIB)
        print("[lwip] 已注入补丁版, 开始编译")
        proc = subprocess.run([PIO, "run"], cwd=PROJ, env=env)
        rc = proc.returncode
    finally:
        shutil.copy2(BACKUP, FW_LIB)
        print("[lwip] 已还原框架 liblwip.a, sha256:", sha256(FW_LIB))

    if rc == 0:
        print("[lwip] 编译成功。")
        print("       交付前请用 map 确认 tcp.c.obj 来自框架 liblwip.a,")
        print("       并用 objdump 确认 .literal 里是 00008000 而不是 00001680。")
    return rc


if __name__ == "__main__":
    sys.exit(main())
