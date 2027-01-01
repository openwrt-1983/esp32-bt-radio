# ESP32-BT-Radio

ESP32-WROOM-32U 蓝牙收音机固件（纯 ESP-IDF 版）。

## 项目说明

从零用纯 ESP-IDF 重写，参照 `xiaozhi-esp32-radio/myesp32/aitver-c3-042-oled/` 板级目录的收音机管线（radio_player / m3u8_player / helix_aac_dec 等）直接搬过来，去掉小智对话框架，换芯片配置（ESP32 无 PSRAM）。

sdkconfig.defaults 里 WiFi buffer / TLS / lwIP 裁剪全部落地——这是换纯 IDF 的意义，Arduino 框架下做不到。

## 硬件

- ESP32-WROOM-32U（classic ESP32，520KB SRAM，无 PSRAM，4MB Flash）
- 0.91" SSD1306 OLED 128×32（I2C SDA=GPIO13 / SCL=GPIO14）
- MAX98357A I2S 功放（DOUT=25 / BCLK=26 / LRC=27）
- 3 按键（PREV=15 / PLAY=2 / NEXT=4）

## 三种模式

| 模式 | 说明 | 内存压力 |
|------|------|----------|
| 0 · 纯 WiFi 收音机 | 本地播放不开蓝牙只开 WiFi | 低，最稳 |
| 1 · 蓝牙耳机发射 + WiFi | 蓝牙发出声音连耳机收听，同时开 WiFi | 极高 |
| 2 · 蓝牙音箱接收 | 手机连接它播放音乐，不需要 WiFi | 中 |

## 目录结构

```
esp32-bt-radio/
├── myesp32/
│   └── esp32_wroom_32u/        ← 板型目录（平铺，和官方源码目录一样）
│       ├── CMakeLists.txt      ← 项目入口（等价官方 platformio.ini）
│       ├── main/               ← 源码（等价官方 src/）
│       │   ├── main.cc         ← 入口：NVS/LittleFS/WiFi/OLED/按键
│       │   ├── audio/          ← 收音机管线（radio_player/m3u8_player/helix_aac_dec）
│       │   └── display/        ← SSD1306 128x32 轻量直写
│       ├── components/         ← 第三方组件（等价官方 src/libraries/）
│       │   ├── libhelix_aac/   ← Helix AAC 定点解码器
│       │   ├── libhelix_mp3/   ← Helix MP3 定点解码器
│       │   └── esp_littlefs/   ← LittleFS 文件系统
│       ├── data/               ← LittleFS 数据（等价官方 data/）
│       ├── partitions/         ← 分区表（等价官方 builds/partitions/）
│       │   └── v2/4m-esp32-wroom-32u.csv
│       ├── sdkconfig.defaults  ← IDF 配置（等价官方 myoptions.h）
│       ├── build.sh            ← 增量编译（顶层直接跑）
│       ├── build_full.sh       ← 全量编译（顶层直接跑）
│       └── out/                ← 编译产物（app + bootloader + partition + full）
├── arduino/                    ← S3_Radiko（Arduino 参考）
├── docs/                       ← 架构文档
├── tools/                      ← 资源生成工具
├── test/                       ← 主机单元测试
└── myesp32/参考资料/           ← 硬件资料与学习笔记
```

目录和官方源码一一对应：main↔src、components↔src/libraries、data↔data、partitions↔builds/partitions、CMakeLists.txt↔platformio.ini、sdkconfig.defaults↔myoptions.h。

## sdkconfig.defaults 内存优化

| 优化项 | 默认值 | 现值 | 省多少 |
|--------|--------|------|--------|
| WiFi STATIC_RX | 8/16 | 4 | ~19KB |
| WiFi DYNAMIC_RX | 32 | 8 | 峰值砍半 |
| WiFi STATIC_TX | 4 | 2 | ~3KB |
| TLS OUT 缓冲 | 16K | 4K | ~12KB |
| lwIP TCP_WND | 5760 | 4096 | ~8KB |
| 蓝牙动态内存 | 关 | 开 | 腾静态占用 |

## 编译方法

```bash
cd myesp32/esp32_wroom_32u
./build.sh              # 增量编译 + 输出 + 分发
./build_full.sh        # 全量重编
./build.sh flash /dev/ttyUSB0  # 编译 + 烧录
```

- 便携编译环境：`/mnt/sdb1/esp32/env/`（esp-idf v6.1 + python 3.12 + cmake）
- 产物输出到 `out/`，全量包分发到 `/mnt/sdb1/esp32/666/` 和 `/mnt/sdc1/xz/esp32-bt-radio/`
- 烧录地址：bootloader 0x1000 / partition 0x8000 / app 0x10000 / full 0x0（整片）
- LittleFS 分区（lfs, 0x3C0000）首次启动自动格式化，无需预生成镜像

## 源码说明

收音机管线参照 `xiaozhi-esp32-radio/myesp32/aitver-c3-042-oled/` 板级目录对接：

- `radio_player.cc` / `m3u8_player.cc` / `helix_aac_dec.cc` — 直接搬 aitver 板级副本，去掉 `board.h` 依赖，改全局 `g_audio_codec` 指针
- `audio_codec.h/cc` — 重写，去掉 board.h/settings.h，直接 I2S + NVS 音量
- `helix_mp3_dec.cc` — ESP32 用 `esp_mp3_dec`（pvmp3），C3 用 Helix HMP3DECODER
- `libhelix_aac` / `libhelix_mp3` / `esp_littlefs` — 从 aitver `components/` 复制，CMakeLists 改支持 ESP32 目标

> AI生成
