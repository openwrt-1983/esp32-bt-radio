# ESP32-BT-Radio

> **源码来由**：上游源码是开源项目 **esp32-radiko-player-pro** —
> https://github.com/hugochf/esp32-radiko-player-pro
>
> 上游是纯 ESP-IDF 的 Radiko / 网络收音机播放器，原版面向 ESP32-S3 板（lcdwiki ES3C28P）。
> 本仓库**不改上游源码一个字**，只在其根目录新增板型独立文件夹 `myesp32/esp32_wroom_32u/`，
> 把固件适配到 **ESP32-WROOM-32U**（classic ESP32，4MB Flash，无 PSRAM）这块开发板。
> 本项目基于这个版型设计，主要就是利用它的**经典蓝牙（Bluetooth Classic / BR/EDR）**：
> 网络电台推给蓝牙耳机（A2DP Source）、把本机当蓝牙音箱（A2DP Sink）、以及纯本地网络收音机。
>
> 本板型固件与全部说明文档**由 AI 生成**。

## 版本 / 固件

固件发布在 Releases，产物为 4 个固件 + 1 个全量包（烧录地址见文件名）：

- `esp32-bt-radio-bootloader-0x1000.bin`
- `esp32-bt-radio-partition-table-0x8000.bin`
- `esp32-bt-radio-app-0x10000.bin`
- `esp32-bt-radio-littlefs-0x3C0000.bin`
- `esp32-bt-radio-full-0x0.bin` — 全量合并包，一键整片烧录 0x0

## 硬件

- ESP32-WROOM-32U（classic ESP32，520KB SRAM，无 PSRAM，4MB Flash，U.FL 外接天线）
- 0.91" SSD1306 OLED 128×32（I2C SDA=GPIO13 / SCL=GPIO14）
- MAX98357A I2S 功放（DOUT=25 / BCLK=26 / LRC=27）
- 3 按键（PREV=15 / PLAY=2 / NEXT=4）

## 三种模式（主要利用经典蓝牙）

| 模式 | 说明 | 蓝牙 | Wi-Fi |
|------|------|------|-------|
| 0 · 纯网络收音机 | 本地播放，蓝牙彻底关掉、内存全留给网络播放 | 关闭 | 需要 |
| 1 · 蓝牙耳机发射 | 网络电台解码成 PCM，经 A2DP Source 推给蓝牙耳机 | A2DP Source | 需要 |
| 2 · 蓝牙音箱接收 | 手机连它放音，当蓝牙音箱用 | A2DP Sink | 不需要 |

## 板型文件夹（重点）

- **上游源码不动**：根目录 `idf/`、`arduino/`、`docs/`、`tools/`、`test/` 等只读，永不修改。
- **只改板型独立文件夹**：`myesp32/esp32_wroom_32u/`，自包含完整 ESP-IDF 工程（`CMakeLists.txt`、`main/`、`components/`、`data/`、`partitions/`、`sdkconfig.defaults`、`build.sh`、`全量编译.sh`）。
- **可单独使用**：把 `esp32_wroom_32u/` 整个复制到任意位置，配好 ESP-IDF 环境直接 `./build.sh` 即可编出固件。
- **上游大改动时**：只改板型目录里的文件去适配，不改上游源码。
- 详细说明见 [`myesp32/esp32_wroom_32u/readme.md`](myesp32/esp32_wroom_32u/readme.md)。

## 编译

```bash
cd myesp32/esp32_wroom_32u
./build.sh                     # 增量编译 + 输出 + 分发
./全量编译.sh                   # 全量重编
./build.sh flash /dev/ttyUSB0  # 编译 + 整片烧录 0x0
```

- 编译环境：ESP-IDF v6.1 便携环境（脚本向上自动查找 `env/esp-idf`）。
- 产物输出到板型目录 `out/`，文件名统一为 `esp32-bt-radio-<用途>-<烧录地址>.bin` 5 件套。

> AI生成
