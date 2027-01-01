# esp32_wroom_32u

> ## 源码来由
>
> 本仓库的上游源码是开源项目 **esp32-radiko-player-pro**：
> https://github.com/hugochf/esp32-radiko-player-pro
>
> 上游是一个纯 ESP-IDF 的 Radiko / 网络收音机播放器，原版面向 ESP32-S3 板（lcdwiki ES3C28P）。
> 本项目在**完全不改动上游源码**的前提下，在其根目录下新增了一个板型独立文件夹
> `myesp32/esp32_wroom_32u/`，把整套固件适配到 **ESP32-WROOM-32U** 这块 classic ESP32 开发板上。
> 上游根目录的 `idf/`、`arduino/`、`docs/`、`tools/`、`test/` 等保持原样，一个字不动。
>
> 本板型目录以及说明文档**全部由 AI 生成**（全 AI 编写），不含人工手写代码。

ESP32-WROOM-32U 开发板板型目录。本项目基于这个版型设计，并且**主要就是利用它的经典蓝牙（Bluetooth Classic / BR/EDR）**来工作。

---

## 一、这个版型是什么

- **模组丝印**：`ESP32-WROOM-32U`（模块屏蔽罩上可见）。
- **芯片**：classic ESP32（`ESP32-D0WDQ6`），Xtensa LX6 双核 240 MHz，520 KB SRAM，**无 PSRAM**，默认 4 MB SPI Flash。
- **蓝牙**：经典蓝牙 BR/EDR + BLE 双模。**经典蓝牙只存在于初代 ESP32**（ESP32-S3 / C3 / C6 等只支持 BLE，没有 BR/EDR），这正是本项目选这块板的原因——蓝牙耳机（A2DP Source）和蓝牙音箱（A2DP Sink）都必须依赖经典蓝牙。
- **天线**：U 后缀模组**没有板载 PCB 天线**，只有 U.FL / IPEX 天线座，上电前必须外接 U.FL 天线，否则 Wi-Fi 和蓝牙距离极短甚至搜不到。
- **开发板形态**：标准 ESP32 DevKit V1 30 针排针（两侧各 15 针）、Micro-USB 接口、EN 复位键与 BOOT 键（GPIO0）、PWR 指示灯。
- **实际规格以 `esptool flash_id` 实测为准**（Flash 容量默认按 4 MB 配置）。

### 保留脚与注意事项

| 引脚 | 用途 | 说明 |
|------|------|------|
| GPIO6~11 | 内部 SPI Flash | 禁止外接 |
| GPIO1 / GPIO3 | UART0 控制台 | 串口日志 115200 |
| GPIO0 | BOOT 键 | strapping 脚，低电平有效 |
| GPIO2 | 板载蓝灯 LED | strapping 脚，低电平点亮，PWM 调光，不与按键复用 |
| GPIO12 | MTDI strapping | 上电被拉高会把 Flash 电压切到 1.8 V 导致反复重启（`boot:0x33` / `flash read err, 1000`），外设避开 |
| GPIO15 | strapping | 已用作逆时针按键，内部上拉，常态为高 |
| GPIO34~39 | 仅输入 | 本项目未占用 |

---

## 二、硬件与接线（以板型 `main/` 源码为准）

外设套用最小系统：**0.91" SSD1306 OLED（128×32，I2C 地址 0x3C）+ MAX98357A I2S 功放 + 3 个轻触按键（模拟旋转编码器：逆时针 / 点击 / 顺时针）**。

| 信号 | GPIO | 备注 |
|------|------|------|
| OLED SDA | GPIO13 | I2C0，0.91" 128×32 SSD1306（addr 0x3C） |
| OLED SCL | GPIO14 | I2C0（避开 GPIO12 strapping 脚） |
| I2S BCLK / SCK | GPIO26 | MAX98357A BCLK |
| I2S LRC / WS | GPIO27 | MAX98357A LRC |
| I2S DIN / DOUT | GPIO25 | MAX98357A DIN（I2S 音频数据输出） |
| 按键 逆时针（PREV） | GPIO15 | 上一台，低电平有效，内部上拉 |
| 按键 点击（PLAY） | GPIO4 | 播放 / 暂停，低电平有效，内部上拉 |
| 按键 顺时针（NEXT） | GPIO16 | 下一台，低电平有效，内部上拉 |
| 板载蓝灯 LED | GPIO2 | 低电平点亮，LEDC PWM 调光 |
| BOOT 键 | GPIO0 | 串口下载 / 系统保留 |

- 显示：0.91" OLED 只做 128×32 两行文字显示（电台名 / 播放状态 / 音量），不使用 LVGL，省内存。
- 音频：I2S0 标准模式、16 bit、立体声、MAX98357A 直推喇叭，音量存 NVS `storage/vol`。
- 蓝牙：二维码/模组自带的经典蓝牙射频走同一根 U.FL 天线，无需额外接线。

### 与上游原版（ESP32-S3 ES3C28P）的差异

- target `esp32`（Xtensa，UART0 控制台），不是 `esp32s3`。
- **无 PSRAM**：上游大量 `SPIRAM` 缓冲在 520 KB SRAM 上放不下，本板用 `sdkconfig.defaults` 裁剪 Wi-Fi/TLS/lwIP 缓冲，显示换 128×32 OLED 轻量直写，完整去掉 LVGL / 触摸 / ES8311 编解码器。
- **无 OTA**：分区表 `partitions/v2/4m-esp32-wroom-32u.csv` 为 `factory app 3.6875 MB + lfs 256 KB`，整片烧录。
- **经典蓝牙**：框架保留 `bt` 依赖与蓝牙动态内存配置，为蓝牙耳机 / 蓝牙音箱模式预留。

---

## 三、这个项目怎么用它的蓝牙（三种模式）

本项目就是围绕这块板的经典蓝牙来用的，目标是一个固件三种用法：

| 模式 | 说明 | 蓝牙 | Wi-Fi |
|------|------|------|-------|
| 0 · 纯网络收音机 | 网络流本地解码，走 MAX98357A 直接放音 | 彻底关掉（不初始化栈、内存全留给网络播放） | 需要 |
| 1 · 蓝牙耳机 | 网络电台 → 解码成 PCM → A2DP Source 推给蓝牙耳机 | A2DP Source 发射 | 需要（与蓝牙共存，内存最紧） |
| 2 · 蓝牙音箱 | 手机/电脑连上它，把本机当蓝牙音箱放音 | A2DP Sink 接收 | 不需要 |

三种模式切换原则：**蓝牙只在需要它的模式里初始化**；不用蓝牙的模式（0）不启动蓝牙协议栈，把经典蓝牙常驻的约 30 KB 内部 SRAM 全部留给网络播放。

---

## 四、板型文件夹问题（重点：源码不动 + 板型独立）

这是整个仓库最重要的约定：

1. **上游源码一个字不动。**
   根目录的 `idf/`、`arduino/`、`docs/`、`tools/`、`test/`、`PLAN.md` 等属于上游源码，**永远只读、不改**。要加功能、改引脚、改配置，一律在 `myesp32/esp32_wroom_32u/` 里做。

2. **只修改板型独立文件夹。**
   所有本板专属的东西都收在 `myesp32/esp32_wroom_32u/` 里，它是一个**自包含的 ESP-IDF 工程**：
   `CMakeLists.txt`（项目入口）、`main/`（全部源码）、`components/`（解码器 / LittleFS 等组件）、
   `data/`（LittleFS 数据）、`partitions/`（分区表）、`sdkconfig.defaults`（IDF 配置）、
   `build.sh` / `全量编译.sh`（编译脚本）。

3. **板型独立文件夹可以单独拿出来使用。**
   把整个 `esp32_wroom_32u/` 文件夹复制到任意位置（任意层级的目录都行），配好 ESP-IDF 编译环境，直接 `./build.sh` 就能编出对应固件——它不依赖上游 `idf/` 的代码，也不读写其它板型目录。

4. **上游源码更新了怎么办？**
   - 上游只是小改动、不涉及硬件接口：可以直接 `git pull` 同步上游，板型目录不受影响。
   - 上游有**大改动**（接口、组件、内存布局变了）：**只修改板型目录里的文件**去适配（改 `main/`、`components/`、`sdkconfig.defaults`、`partitions/`、`build.sh`），绝不回头去改上游源码。
   - 这样上游怎么演进，克隆新版本 + 盖上本板型目录，仍然是"下载干净上游 → 复制板型文件夹 → 直接编译"的复用方式。

5. **编译隔离。**
   `build.sh` 会把 `myesp32/esp32_wroom_32u/` 同步到仓库根的 `.build/project/` 隔离编译目录里再 `idf.py build`，**不在板型目录里生成构建缓存**；`managed_components` 用软链接指到仓库根统一存放，离线可复用。

### 目录结构

```
esp32_wroom_32u/
├── readme.md               ← 本说明
├── CMakeLists.txt          ← 工程入口（project(esp32-bt-radio-idf)）
├── main/                   ← 全部板型源码
│   ├── main.cc             ← 入口：NVS / LittleFS / Wi-Fi / OLED / 按键
│   ├── audio/              ← 收音机管线（radio_player / m3u8_player / helix_aac_dec / helix_mp3_dec / mp3_player / m4a_player / flac_player / audio_codec）
│   ├── display/            ← SSD1306 128×32 轻量直写
│   ├── CMakeLists.txt      ← 源文件清单与依赖（bt / mbedtls / esp_http_client / esp_littlefs / libhelix_aac / libhelix_mp3 / esp_audio_codec …）
│   └── idf_component.yml   ← 组件托管依赖
├── components/             ← 板型自带第三方便携组件
│   ├── libhelix_aac/       ← Helix AAC-LC 定点解码器
│   ├── libhelix_mp3/       ← Helix MP3 定点解码器（预编译静态库）
│   └── esp_littlefs/       ← LittleFS
├── data/                   ← LittleFS 数据目录（生成 littlefs 镜像用）
├── partitions/v2/4m-esp32-wroom-32u.csv  ← 4MB 分区表
├── sdkconfig.defaults      ← IDF 配置（Wi-Fi/TLS/lwIP 内存裁剪、蓝牙动态内存等）
├── build.sh                ← 增量编译 + 输出 + 分发（可带 flash）
├── 全量编译.sh              ← 全量编译（等价 build.sh clean）
└── out/                    ← 编译产物（不提交 git）
```

---

## 五、编译

```bash
cd myesp32/esp32_wroom_32u
./build.sh                     # 增量编译 + 输出 + 分发
./全量编译.sh                   # 全量重编（清空构建缓存）
./build.sh flash /dev/ttyUSB0  # 编译 + 整片烧录 0x0
```

- 编译环境：ESP-IDF v6.1 便携环境（脚本从当前目录向上自动查找 `env/esp-idf`），`idf.py` 自动激活。
- 编译方式说明：只改 `main/` 源码或 `sdkconfig.defaults` → `./build.sh` 增量即可；改了 `CMakeLists.txt`、组件、分区表或脚本 → 建议 `./全量编译.sh`。

### 产物（4 个固件 + 1 个全量包，共 5 个）

输出到 `out/`，文件名格式 `esp32-bt-radio-<用途>-<烧录地址>.bin`：

| 产物 | 烧录地址 | 说明 |
|------|----------|------|
| `esp32-bt-radio-bootloader-0x1000.bin` | 0x1000 | 二级引导 |
| `esp32-bt-radio-partition-table-0x8000.bin` | 0x8000 | 分区表 |
| `esp32-bt-radio-app-0x10000.bin` | 0x10000 | 主程序 |
| `esp32-bt-radio-littlefs-0x3C0000.bin` | 0x3C0000 | LittleFS 镜像（未烧也可首次启动自动格式化） |
| `esp32-bt-radio-full-0x0.bin` | 0x0 | 全量合并包，一键整片烧录 |

烧录整片只需 `esp32-bt-radio-full-0x0.bin` 写 0x0；分步烧录按上面地址逐个写。

---

## 六、sdkconfig.defaults 内存优化（无 PSRAM 的关键）

| 优化项 | 默认 | 现值 | 省下 |
|--------|------|------|------|
| Wi-Fi STATIC_RX | 8/16 | 4 | ~19 KB |
| Wi-Fi DYNAMIC_RX | 32 | 8 | 峰值砍半 |
| Wi-Fi STATIC_TX | 4 | 2 | ~3 KB |
| mbedTLS OUT 缓冲 | 16 KB | 4 KB | ~12 KB |
| lwIP TCP_WND | 5760 | 4096 | ~8 KB |
| 蓝牙动态内存 | 关 | 开 | 腾静态占用 |

---

## 七、当前状态

- 板型目录已按 classic ESP32（ESP32-WROOM-32U）完成适配：纯 ESP-IDF 工程、Wi-Fi STA 连接、LittleFS、0.91" SSD1306 128×32 显示、MAX98357A I2S 输出、3 按键切台/播放暂停、Helix AAC / MP3 / M3U8 网络电台管线。
- 固件产物统一为 5 件套，随仓库 Releases 发布。
- 蓝牙耳机 / 蓝牙音箱两种模式按本文「三种模式」设计，依托 classic ESP32 的 A2DP Source / Sink。

> AI生成
