# CityRadio 城市网络收音机（ESP32-S3）

把 ESP32-S3 4.0 寸触摸屏（LCDWIKI ES3C40P，480×320）变成一台**联网网络收音机**：
开机自动定位所在城市，拉取当地正在热播的电台，触屏换台、播放、定时。

- 最新版本：**V1.0.69**
- 最新固件：`firmware/CityRadio_V1.0.69_app.bin.gz`（gzip 压缩存放，解压后为 `CityRadio_V1.0.69_app.bin`）
- 思路来源：[leo-radio](https://github.com/leo0183/leo-radio)（MIT，作者 Leo）

> **公开版说明**
> 本仓库为公开整理版：与私人版相比，内部标识已改为中性名称（设备名 `CityRadio`、热点前缀 `CITYRADIO`、默认热点密码、各类 User-Agent 与打包生成器标识等），并移除了个人配网信息与运行日志。因标识改名，**旧 NVS 数据 / 旧 TF 卡打包数据不通用**，升级后请重新配网、重新打包 TF 卡载荷。

## 功能概览

- 城市定位与电台目录：ip-api 城市定位 + [Radio Browser](https://www.radio-browser.info/) 公共 API 检索；断网时退回内置兜底台。
- 四层智能选台：本城市级 → 本省省级 → 覆盖当前位置的周边 → 全国级（`src/recommend.cpp`）。
- 全国电台数据库：SPIFFS 上的 `/stations.bin`（独立数据文件，3.5 MB 空闲分区，不动 flash / 分区表），缺省时按省从 Radio Browser 增量补齐并落盘。
- GPS 自动选台：中科微 ATGM336H（NMEA 0183，UART1 RX=GPIO21，9600 8N1），定位后自动匹配最近城市并切换选台；15 秒无有效定位保持当前台。
- 播放：MP3（minimp3，公有领域）、HLS（M3U8 / TS / ADTS，AAC-LC 定点解码 helix），PCM 环形缓冲 + ES8311（I2S std）+ FM8002E 功放。
- 界面：熔岩日落（Lava Sunset）主题、FM 刻度盘、电台列表翻页（每页 9 行）、频谱 / 瀑布、设置页、屏上软键盘。
- 配网：未联网时开配置热点，网页配网 + 屏幕列出周边热点。
- 其它：定时播放、屏幕亮度、电池电量、Wi-Fi 状态、重启到 TF 卡引导程序。

## 硬件适配

板型：**LCDWIKI ES3C40P 4.0 寸 ESP32-S3 显示模块**（ESP32-S3 N16R8：16 MB Flash + 8 MB OPI PSRAM，480×320 ST7796S 屏幕，FT6336U 触摸）

| 功能 | 引脚 / 说明 |
| --- | --- |
| 屏幕 ST7796S（SPI2, 80 MHz） | SCLK 12 / MOSI 11 / MISO 13 / CS 10 / DC 46 / 背光 45 |
| 触摸 FT6336U | SDA 16 / SCL 15 / RST 18（I2C 轮询） |
| I2S 音频 | MCLK 4 / BCLK 5 / DOUT 6 / LRCK 7 / DIN 8 |
| 功放 FM8002E | IO1，低电平使能（SHUTDOWN） |
| ES8311 编解码 | I2C 地址 0x18，与触摸共用 I2C0 |
| 电池 ADC | IO9（分压 ×2.0） |
| GPS（可选） | ATGM336H，模块 TX → 板子扩展口 IO21，9600 8N1 |

音频链路：`MP3/HLS → 解码 → I2S std（16 bit / 立体声，MCLK = 256×fs）→ ES8311 → FM8002E → 喇叭`。
ES8311 的寄存器序列对齐 Espressif 官方 `esp-audio-dev` 的 `es8311.c`；所有 ES8311 I2C 读写都在主线程（与触摸共用 I2C0）。

## 目录结构

```
.
├── platformio.ini              # PlatformIO 工程配置（esp32-s3 / default_16MB.csv）
├── README.md
├── firmware/
│   ├── CityRadio_V1.0.69_app.bin.gz  # gzip 压缩的最新 app0 应用镜像（解压后为 CityRadio_V1.0.69_app.bin）
│   ├── stations.bin                # 可选：全国电台数据库（放到设备 SPIFFS /stations.bin）
│   └── SHA256SUMS.txt
├── docs/
│   └── CHANGELOG.md            # V1.0.66 ~ V1.0.69 变更摘要
├── include/
│   ├── board_pins.h            # 引脚表
│   ├── radio_config.h          # 版本号、配网前缀、目录地址、NVS 命名空间等全局常量
│   └── ui_theme.h              # 全局 UI 主题（熔岩日落）
├── src/
│   ├── main.cpp                # 启动流程与主循环
│   ├── ui.cpp/.h、ui_visual.cpp、ui_font.cpp、ui_icons.cpp   # 触摸界面与字体
│   ├── audio.cpp/.h、hls.cpp、aac_dec.cpp、pcm_ring.cpp、audio_scope.cpp  # 播放链路
│   ├── catalog.cpp/.h          # Radio Browser 目录检索
│   ├── station_db*.cpp/.h、station_classify.*、recommend.*、region.*、admin_tables.inc  # 全国电台库与智能选台
│   ├── gps_receiver.cpp/.h     # GPS NMEA 解析
│   ├── wifi_radio.cpp/.h       # 联网 / 扫描 / 配置热点 / 配网页面
│   ├── store.cpp/.h            # NVS 参数存储
│   ├── fw_menu.cpp/.h          # 切回 TF 卡引导程序
│   ├── fonts/、icons/          # 生成的字库与图标（已随仓库提供）
│   ├── helix/                  # AAC 解码器（Helix，RealNetworks 开源）
│   └── minimp3.h               # MP3 解码器（公有领域）
├── tools/                      # 字库 / 图标 / 行政区划表 / 电台库生成脚本
├── scripts/                    # TF 卡打包脚本
└── _hosttest/                  # 主机侧逻辑测试（t_scenarios.cpp 与回归输出 scenarios.txt）
```

## 构建

需要 PlatformIO（Arduino-ESP32 平台，`espressif32`）：

```powershell
pio run -e esp32-s3
```

产物为 `.pio/build/esp32-s3/firmware.bin`（app0 应用镜像，与 `firmware/` 中的镜像一致）。
首次构建会自动安装依赖（`LovyanGFX`、`ArduinoJson`）。
改过界面中文文案后需重跑字库生成（需要 Pillow 与 Windows 自带微软雅黑字体）：

```powershell
python tools/gen_font.py
```

仓库已带生成好的 `src/fonts/`，一般无需重跑。其中 `src/fonts/font28.c` 约 6.5 MB，超出仓库单文件上传限制，以 `src/fonts/font28.c.gz` 存放；`platformio.ini` 已配置 `extra_scripts` 里的 `scripts/prepare_fonts.py`，构建前会自动解压出 `src/fonts/font28.c`（已列入 `.gitignore`），无需手动处理。

## 刷机

固件是标准 ESP32 应用镜像（app0，`0x10000`），只写 app0，**不要 `erase_flash`、不要动 NVS（0x9000）**。
仓库中的镜像以 gzip 压缩存放，刷写前先解压（Windows 10 及以上自带 `tar`）：

```powershell
tar -xzf firmware/CityRadio_V1.0.69_app.bin.gz
```

解压出 `firmware/CityRadio_V1.0.69_app.bin` 后刷写：

```powershell
esptool --chip esp32s3 --port <串口> --baud 460800 write_flash -z 0x10000 firmware/CityRadio_V1.0.69_app.bin
```

也可以把解压后的 `firmware/CityRadio_V1.0.69_app.bin` 拷到 TF 卡根目录，用卡上的多固件引导程序（app1）选择「城市网络收音机」，
引导程序会写入 app0 并切换启动分区。分区表为 `default_16MB.csv`：
app0 @ `0x10000`（6.25 MB）、app1 @ `0x650000`（引导程序）、NVS @ `0x9000`、SPIFFS @ `0xC90000`（电台库 `/stations.bin`）。

> 刷机只写应用分区，不改 NVS；但公开版改了热点前缀与默认热点密码，升级后建议重新配网（或在设备上重新进配网页）。

## 界面操作

- **主界面**：顶部显示城市与联网状态；中间是 FM 刻度盘（台名里确实带频率时才显示 MHz 读数，否则按台号均匀排布，不编造频率）；右侧 `-` `+` 调音量。
- **底栏**：上一台 / 下一台 / 电台列表 / 播放暂停 / 设置。
- **电台列表**：每页 9 行，底部「上一页 / 下一页」翻页，点任意一台立即播放。
- **设置**：城市电台 / 音量 / 定时播放（0/15/30/60/90 分钟）/ 屏幕亮度 / 网络设置 / 按 GPS 自动选台 / 重启到引导程序 / 返回主界面。
- **网络设置**：未联网时屏幕列出扫描到的热点；加密热点弹出屏上软键盘输密码。
- **配网热点**：`CITYRADIO-XXXX`，默认密码 `CITYRADIO1234`，配网页在设备热点下的默认网关地址（AP 模式）。
- **定时播放**：到点停止播放、关屏、关网并进入深度睡眠（上电唤醒）。

## 网络与存储

- 配网凭据存在 NVS 命名空间 `wifi`（键 `ssid` / `pass` / `appw`）；电台与设置相关数据在 NVS 命名空间 `radio`。这两个命名空间与同机其它固件约定一致。
- 城市定位与电台目录走公网：ip-api（`http://ip-api.com/json/`）与 Radio Browser 公共镜像（`all/de1/de2.api.radio-browser.info`）。
- HTTPS 流使用 `setInsecure`（与上游 leo-radio 相同取舍，不校验证书）。
- 可选电台库：`firmware/stations.bin` 是预生成的全国电台库（1458 条，约 162 KB）。把它放到设备 SPIFFS 的 `/stations.bin` 可跳过首次联网补库；不预置时固件也会自动按省增量补齐。

## 最新固件信息

| 项 | 值 |
| --- | --- |
| 文件 | `firmware/CityRadio_V1.0.69_app.bin.gz`（解压后为 `CityRadio_V1.0.69_app.bin`） |
| 版本 | V1.0.69（`RADIO_VERSION "1.0.69"`） |
| 大小 | 4,563,312 字节（解压后镜像；压缩包 2,561,617 字节） |
| SHA256 | `ebf0a9e94cccdd4d894667902c51c9b0f573390c6d58e6980456906e72dc4e64`（解压后镜像，压缩包校验见 `firmware/SHA256SUMS.txt`） |
| 编译环境 | PlatformIO + `espressif32` 9.0.0 / Arduino-ESP32 4.0.0 / LovyanGFX 1.3.3 / ArduinoJson 7.4.3 |
| 资源占用 | RAM 152,704 B（46.6%），Flash 4,534,367 B（69.2%） |

## 已知限制

- 目录/库里少数电台实际推的是 AAC（非 HLS），无法播放会自动换台。
- 电台目录与定位服务依赖公网；离线时退回内置兜底电台与本地电台库。
- 最低堆余量有限（播放 HLS 时实测最低约 20–25 KB）。
- ES8311 时钟参数按官方驱动表配置。
- 公开版仅对标识字符串做了中性化改名，未更改功能逻辑；固件由公开源码重新编译，未再上机刷写验证（与 V1.0.69 发布版功能等价）。

## 许可与致谢

- `src/minimp3.h`：[lieff/minimp3](https://github.com/lieff/minimp3)（CC0，公有领域）。
- `src/helix/`：Helix AAC 解码器（RealNetworks 开源许可，见文件头注释）。
- 电台目录数据：[Radio Browser](https://www.radio-browser.info/) 公共 API。
- 行政区划数据：GeoNames cities500（CC BY 4.0）。
- 界面/交互思路借鉴 [leo-radio](https://github.com/leo0183/leo-radio)（MIT，作者 Leo）。
- ES8311 寄存器序列参考 Espressif `esp-audio-dev`（LicenseRef-Espressif-Modified-MIT）。
- 中文字库由 `tools/gen_font.py` 用 Windows 微软雅黑生成。

---

变更记录见 `docs/CHANGELOG.md`。
