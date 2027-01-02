#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
#  esp32_wroom_32u 顶层编译脚本（IDF 版）
#  用法:  ./build.sh           编译 + 输出 + 分发
#         ./build.sh clean     清理后编译
#         ./build.sh flash PORT 编译 + 烧录
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_ROOT="$SCRIPT_DIR/../.."
OUT_DIR="$SCRIPT_DIR/out"

# 向上搜索便携编译环境（env/esp-idf）
ROOT_DIR="$SCRIPT_DIR"
while [[ ! -d "$ROOT_DIR/env/esp-idf" ]]; do
    ROOT_DIR="$(dirname "$ROOT_DIR")"
    if [[ "$ROOT_DIR" == "/" ]]; then
        echo "[ERROR] 未找到便携编译环境 env/esp-idf" >&2
        exit 1
    fi
done
ENV_DIR="$ROOT_DIR/env"
IDF_PATH="$ENV_DIR/esp-idf"
export IDF_TOOLS_PATH="$ENV_DIR/.espressif"
PY312_DIR="$ENV_DIR/python/bin"

export IDF_PATH
export PATH="$PY312_DIR:$PATH"

BUNDLED_CMAKE="$ROOT_DIR/build-tools/build-env/cmake/bin"
if [[ -x "$BUNDLED_CMAKE/cmake" ]]; then
    export PATH="$BUNDLED_CMAKE:$PATH"
fi

source "$IDF_PATH/export.sh" 2>/dev/null || true
if [[ -x "$BUNDLED_CMAKE/cmake" ]]; then
    export PATH="$BUNDLED_CMAKE:$PATH"
fi
if ! command -v idf.py &>/dev/null; then
    echo "[ERROR] ESP-IDF 激活失败" >&2
    exit 1
fi

# 网页资源必须先同步压缩：httpd 只在浏览器带 Accept-Encoding: gzip 时才发 .gz，
# 而浏览器都带。若 .gz 是旧的，改了 .html 在页面上永远看不到新内容（踩过这个坑）。
ASSETS_DIR="$SCRIPT_DIR/components/wifi_config/assets"
if [[ -d "$ASSETS_DIR" ]]; then
    for f in "$ASSETS_DIR"/*.html "$ASSETS_DIR"/*.js; do
        [[ -f "$f" ]] || continue
        gzip -9 -n -c "$f" > "$f.gz"
    done
    echo "[INFO] 网页资源已重新压缩 (.gz)"
fi

DIST_DIRS=("/mnt/sdb1/esp32/666" "/mnt/sdc1/xz/esp32-bt-radio")
DEVICE_NAME="esp32-bt-radio"
FW_NAME="${DEVICE_NAME}-app-0x10000.bin"
BOOTLOADER_NAME="${DEVICE_NAME}-bootloader-0x1000.bin"
PARTITION_NAME="${DEVICE_NAME}-partition-table-0x8000.bin"
LITTLEFS_NAME="${DEVICE_NAME}-littlefs-0x3C0000.bin"
MERGED_NAME="${DEVICE_NAME}-full-0x0.bin"

info()  { echo -e "\033[0;32m[INFO]\033[0m $*"; }
warn()  { echo -e "\033[1;33m[WARN]\033[0m $*"; }
error() { echo -e "\033[0;31m[ERROR]\033[0m $*"; }

# 清理模式
if [[ "${1:-}" == "clean" ]]; then
    info "清理 .build 目录..."
    rm -rf "$SRC_ROOT/.build"
    shift
fi

# 把板型目录内容复制到源码根下的 .build/project/ 编译（板型目录不碰）
BUILD_PROJECT="$SRC_ROOT/.build/project"
mkdir -p "$SRC_ROOT/.build"
info "同步板型目录 → .build/project/ ..."
rsync -a --delete \
    --exclude='.build' --exclude='out' --exclude='build' \
    --exclude='overlay' \
    --exclude='managed_components' --exclude='sdkconfig' --exclude='dependencies.lock' \
    "$SCRIPT_DIR/" "$BUILD_PROJECT/"

cd "$BUILD_PROJECT"

# managed_components 默认生成路径固定在源码根 $SRC_ROOT/managed_components：
# 用软链接把 .build/project/managed_components 指过去，idf.py / 组件管理器
# 直接读写源码根，不再在 .build/project 下留实体目录，也无需编译前后搬来搬去。
MC_REAL="$SRC_ROOT/managed_components"
MC_LINK="$BUILD_PROJECT/managed_components"
mkdir -p "$MC_REAL"
if [[ ! -L "$MC_LINK" ]]; then
    if [[ -d "$MC_LINK" ]]; then
        cp -rn "$MC_LINK/." "$MC_REAL/" 2>/dev/null || true
        rm -rf "$MC_LINK"
    fi
    ln -s "$MC_REAL" "$MC_LINK"
    info "managed_components 软链接 → $MC_REAL"
fi

# sdkconfig 会被持久保留，sdkconfig.defaults 只在首次生成时生效；
# 这里把必须项的当前值钉住，避免老构建目录沿用旧值。
ensure_sdkconfig() {
    local key="$1" val="$2" file="$BUILD_PROJECT/sdkconfig"
    [[ -f "$file" ]] || return 0
    if grep -q "^${key}=" "$file"; then
        if [[ "$(grep "^${key}=" "$file" | tail -1)" != "${key}=${val}" ]]; then
            sed -i "s|^${key}=.*|${key}=${val}|" "$file"
            info "sdkconfig: ${key} -> ${val}"
        fi
    elif grep -q "^# ${key} is not set" "$file"; then
        sed -i "s|^# ${key} is not set|${key}=${val}|" "$file"
        info "sdkconfig: ${key} -> ${val}"
    fi
}

# 把旧 sdkconfig 里的某项关掉（bool 项必须是 "# KEY is not set" 形式）
ensure_sdkconfig_unset() {
    local key="$1" file="$BUILD_PROJECT/sdkconfig"
    [[ -f "$file" ]] || return 0
    if grep -q "^${key}=" "$file"; then
        sed -i "s|^${key}=.*|# ${key} is not set|" "$file"
        info "sdkconfig: ${key} -> (unset)"
    fi
}

# ============================================================================
#  板级 IDF 源码覆盖（overlay）——目录结构与官方源码完全一致
#  overlay/ 就相当于 IDF 源码根目录（$IDF_PATH/）。要改官方哪个文件，就把官方
#  原件按「相同相对路径」复制到 overlay/ 下面（例如官方
#  $IDF_PATH/components/bt/host/bluedroid/common/include/common/bt_target.h
#  → 板级 overlay/components/bt/host/bluedroid/common/include/common/bt_target.h），
#  然后随便改；编译前脚本会按同样的相对路径覆盖到 $IDF_PATH，一一对应、不多一层。
#  官方树永远以板级 overlay 为准；首次覆盖前把官方原件备份为 *.boardorig（只备份一次），
#  升级 IDF 或换机器重建环境后 overlay 依然自动生效，补丁不会丢。
#  当前覆盖内容：
#    components/bt/host/bluedroid/common/include/common/bt_target.h
#                          sink 关闭（A2DP 只留发射端，省 ~15.7KB 静态 RAM）
#                          + BT_DEFAULT_BUFFER_SIZE 4112→1040、SDP 4096→1024
#    components/bt/common/osi/allocator.c
#                          A2DP 发射 SBC 帧 528B 静态池（发射路径零堆分配/零碎片）
#    components/bt/host/bluedroid/btc/profile/std/a2dp/btc_a2dp_source.c
#                          TX 队列 27→6 包、每帧缓冲 4112→528（削峰值堆）
#    components/bt/host/bluedroid/btc/profile/std/a2dp/btc_a2dp_source_ext_codec.c
#                          同上队列宏
#    components/bt/host/bluedroid/btc/profile/std/a2dp/btc_a2dp_sink.c
#    components/bt/host/bluedroid/btc/profile/std/a2dp/btc_a2dp_sink_ext_coedc.c
#                          （sink 已关，保留仅作记录）
#    components/bt/host/bluedroid/bta/av/bta_av_api.c
#                          BTA_GetDelayValue() 补上 BTA_AV_SINK_INCLUDED 守卫
#                          （官方此处漏了守卫，sink 一关就报未声明的事件枚举）
# ============================================================================
apply_idf_overlay() {
    local ov="$SCRIPT_DIR/overlay"
    if [[ ! -d "$ov" ]]; then
        warn "无 overlay 目录，跳过 IDF 源码覆盖"
        return 0
    fi
    local rel src dst n=0
    while IFS= read -r -d '' src; do
        rel="${src#"$ov"/}"
        dst="$IDF_PATH/$rel"
        if [[ -f "$dst" ]] && cmp -s "$src" "$dst"; then
            continue
        fi
        mkdir -p "$(dirname "$dst")"
        if [[ -f "$dst" && ! -f "$dst.boardorig" ]]; then
            cp "$dst" "$dst.boardorig"
        fi
        cp "$src" "$dst"
        info "overlay: $rel"
        n=$((n + 1))
    done < <(find "$ov" -type f -print0)

    if [[ $n -gt 0 ]]; then
        info "IDF overlay 已覆盖 $n 个文件（官方原件备份为 *.boardorig）"
    fi
}
apply_idf_overlay

# 配置 target：只在首次或配置不完整时执行。
# IDF 6.1 新构建系统不生成 build/CMakeCache.txt，已配置的构建目录里有 build.ninja。
# 每次重复 set-target 会因找不到 CMakeCache.txt 而拒绝清理 build 目录并直接报错退出，
# 所以这里用 build.ninja 判断：已配置就直接增量编译。
if [[ ! -f "$BUILD_PROJECT/build/build.ninja" || ! -f "$BUILD_PROJECT/sdkconfig" ]]; then
    if [[ -d "$BUILD_PROJECT/build" ]]; then
        info "构建目录不完整，清理后重新配置 target=esp32 ..."
        rm -rf "$BUILD_PROJECT/build"
    else
        info "配置 target=esp32 ..."
    fi
    idf.py set-target esp32 2>&1 | tail -3
fi

# 编译（失败时把日志末尾打出来，方便定位）
ensure_sdkconfig CONFIG_LWIP_MAX_SOCKETS 12
# TCP 发送缓冲/接收窗口：老构建目录沿用 4096 会导致 57KB 首页传输卡死（页面转圈），
# 与 sdkconfig.defaults 一起钉住参考工程的稳定值
ensure_sdkconfig CONFIG_LWIP_TCP_WND_DEFAULT 5120
ensure_sdkconfig CONFIG_LWIP_TCP_SND_BUF_DEFAULT 4096
# LittleFS 读缓存 4096->2048（省 2KB）；httpd 每会话请求头缓冲 1024->512（省 512B/会话）
ensure_sdkconfig CONFIG_LITTLEFS_CACHE_SIZE 2048
# httpd 请求头缓冲必须 1024：浏览器 GET 头实测 600~900B，512 会直接打不开页面
ensure_sdkconfig CONFIG_HTTPD_MAX_REQ_HDR_LEN 1024
# 任务栈高水位统计（uxTaskGetSystemState 依赖）
ensure_sdkconfig CONFIG_FREERTOS_USE_TRACE_FACILITY y
# CPU 占用率统计（GetCpuUsedPercent 依赖 ulTaskGetIdleRunTimeCounter，不开则网页永远显示已用 0%）
ensure_sdkconfig CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS y
# CPU 主频 240MHz（老构建目录沿用 160 时也要钉住；choice 项 240 要置 y、160 要 unset）
ensure_sdkconfig CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240 y
ensure_sdkconfig CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ 240
ensure_sdkconfig_unset CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160
ensure_sdkconfig_unset CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_80
# 双核：老构建目录可能残留上次的单核+IRAM并堆=y，显式关掉恢复双核
# （单核下蓝牙 SBC 编码霸占唯一 CPU0 触发 IDLE0 WDT，且 IRAM 并堆区蓝牙吃不到）
ensure_sdkconfig_unset CONFIG_FREERTOS_UNICORE
ensure_sdkconfig_unset CONFIG_ESP32_IRAM_AS_8BIT_ACCESSIBLE_MEMORY
ensure_sdkconfig_unset CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
# WiFi 动态缓冲折中 12/8/BA6：4/4/4 会在 m3u8 拉流时 AMPDU 窗撑满，24/16/8 则叠加蓝牙
# 发射时把堆切碎（SBC malloc 1040 刷屏）。折中兼顾两者，老构建目录同样钉住。
ensure_sdkconfig CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM 5
ensure_sdkconfig CONFIG_ESP_WIFI_RX_BA_WIN 5
ensure_sdkconfig CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM 3
# WiFi 代码回 IRAM：实测关掉只把 26KB 变成 IRAM-only 池（蓝牙/普通 malloc 都用不到），
# 内部堆几乎没涨，反而丢了收发时延；A2DP 与拉流共存更需要它
ensure_sdkconfig CONFIG_ESP_WIFI_IRAM_OPT y
ensure_sdkconfig CONFIG_ESP_WIFI_RX_IRAM_OPT y
# 发包缓冲：静态回 2（只剩 1 个时页面发送排不上队，实测浏览器打不开），动态留 2
ensure_sdkconfig CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM 2
ensure_sdkconfig CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM 2
# 蓝牙协议栈省内存（老构建目录沿用旧 sdkconfig 时也要钉住）
ensure_sdkconfig CONFIG_BTDM_CTRL_BR_EDR_MAX_ACL_CONN 1
ensure_sdkconfig CONFIG_BTDM_CTRL_BR_EDR_MAX_SYNC_CONN 0
ensure_sdkconfig CONFIG_BT_ALARM_MAX_NUM 50
ensure_sdkconfig CONFIG_BT_BTU_TASK_STACK_SIZE 3584
ensure_sdkconfig CONFIG_BT_BTC_TASK_STACK_SIZE 2560
ensure_sdkconfig CONFIG_BT_ACL_CONNECTIONS 1
ensure_sdkconfig CONFIG_BT_SMP_MAX_BONDS 2
ensure_sdkconfig_unset CONFIG_BT_AVRCP_CT_COVER_ART_ENABLED
ensure_sdkconfig_unset CONFIG_BT_GOEPC_ENABLED
# 省电全关：WiFi modem sleep 已在代码里 WIFI_PS_NONE，这里关掉蓝牙控制器 modem sleep（default y，需显式 unset）
ensure_sdkconfig_unset CONFIG_BTDM_CTRL_MODEM_SLEEP
ensure_sdkconfig_unset CONFIG_BTDM_CONTROLLER_MODEM_SLEEP

info "编译中..."
if ! idf.py build > "$BUILD_PROJECT/build.log" 2>&1; then
    error "编译失败，日志末尾："
    tail -40 "$BUILD_PROJECT/build.log" >&2
    exit 1
fi
tail -5 "$BUILD_PROJECT/build.log"

BUILD_DIR="$BUILD_PROJECT/build"
FW_SRC="$BUILD_DIR/esp32-bt-radio-idf.bin"
[[ -f "$FW_SRC" ]] || FW_SRC="$BUILD_DIR/esp32-bt-radio.bin"
# 兜底：在 build 目录里找应用固件（排除 bootloader / partition-table）
if [[ ! -f "$FW_SRC" ]]; then
    FW_SRC="$(find "$BUILD_DIR" -maxdepth 2 -name '*.bin' \
        ! -name 'bootloader*.bin' ! -name 'partition-table*.bin' \
        -printf '%s %p\n' 2>/dev/null | sort -rn | head -1 | cut -d' ' -f2-)"
fi

if [[ -z "$FW_SRC" || ! -f "$FW_SRC" ]]; then
    error "应用固件未生成（$BUILD_DIR 下未找到 app bin）"
    exit 1
fi

# 输出
info "输出产物 → $OUT_DIR/ ..."
mkdir -p "$OUT_DIR"
cp "$FW_SRC" "$OUT_DIR/$FW_NAME"

# 自动定位 bootloader / partition-table（IDF 6.x cmakev2 产物路径可能变化）
BOOTLOADER_SRC="$BUILD_DIR/bootloader/bootloader.bin"
[[ -f "$BOOTLOADER_SRC" ]] || BOOTLOADER_SRC="$(find "$BUILD_DIR" -name 'bootloader.bin' -print -quit 2>/dev/null)"
PARTITION_SRC="$BUILD_DIR/partition_table/partition-table.bin"
[[ -f "$PARTITION_SRC" ]] || PARTITION_SRC="$(find "$BUILD_DIR" -name 'partition-table.bin' -print -quit 2>/dev/null)"

# 生成 littlefs 镜像（data 目录只有 .gitkeep 时也生成一个空镜像，保证第 4 个固件存在）
DATA_DIR="$BUILD_PROJECT/data"
LFS_SRC="$BUILD_DIR/littlefs/littlefs.bin"
MKLITTLEFS="/mnt/sdb1/esp32/env/.platformio/packages/tool-mklittlefs/mklittlefs"
if [ -x "$MKLITTLEFS" ]; then
    info "生成 littlefs 镜像 ..."
    mkdir -p "$BUILD_DIR/littlefs"
    "$MKLITTLEFS" -c "$DATA_DIR" -s 262144 "$LFS_SRC" 2>&1 | tail -3
fi

# 缺件直接报错，不再静默跳过
for pair in \
    "bootloader|$BOOTLOADER_SRC" \
    "partition-table|$PARTITION_SRC" \
    "littlefs|$LFS_SRC"; do
    label="${pair%%|*}"; path="${pair#*|}"
    if [[ -z "$path" || ! -f "$path" ]]; then
        error "缺少 $label 产物（$path），无法生成完整 4 固件 + 全量包"
        exit 1
    fi
done

cp "$BOOTLOADER_SRC" "$OUT_DIR/$BOOTLOADER_NAME"
cp "$PARTITION_SRC" "$OUT_DIR/$PARTITION_NAME"
cp "$LFS_SRC" "$OUT_DIR/$LITTLEFS_NAME"

# merge_bin
ESPTOOL=$(command -v esptool.py 2>/dev/null || echo "")
if [[ -z "$ESPTOOL" ]]; then
    error "找不到 esptool.py，无法生成全量包"
    exit 1
fi
# 注意：必须与固件实际镜像头一致（ESPTOOLPY_FLASHMODE="dio"），否则合并包会把
# bootloader 的头改成 QIO；本板 flash 在 QIO 下读段头会拿到乱码（ROM 打印
# load:0x611188e0,len:1192824381 之类），板子直接 RTCWDT 复位循环。
python3 "$ESPTOOL" --chip esp32 merge_bin -o "$OUT_DIR/$MERGED_NAME" \
    --flash_mode dio --flash_freq 40m --flash_size 4MB \
    0x1000 "$BOOTLOADER_SRC" \
    0x8000 "$PARTITION_SRC" \
    0x10000 "$FW_SRC" \
    0x3C0000 "$LFS_SRC" 2>&1 | tail -3

# 分发
for dist_dir in "${DIST_DIRS[@]}"; do
    if [[ ! -d "$dist_dir" ]]; then
        warn "分发目录不存在，跳过: $dist_dir"
        continue
    fi
    cp "$OUT_DIR/$MERGED_NAME" "$dist_dir/$MERGED_NAME.tmp" 2>/dev/null && mv "$dist_dir/$MERGED_NAME.tmp" "$dist_dir/$MERGED_NAME" 2>/dev/null
    info "已分发: $dist_dir/$MERGED_NAME"
done

# 烧录
if [[ "${1:-}" == "flash" ]]; then
    PORT="${2:-}"
    if [[ -z "$PORT" ]]; then
        error "请指定串口: ./build.sh flash /dev/ttyUSB0"
        exit 1
    fi
    info "烧录到 $PORT ..."
    python3 "$ESPTOOL" --chip esp32 -p "$PORT" -b 460800 write_flash 0x0 "$OUT_DIR/$MERGED_NAME"
    info "烧录完成！"
fi

echo ""
info "编译完成！"
info "  输出: $OUT_DIR/"
info "    1. $FW_NAME"
info "    2. $BOOTLOADER_NAME"
info "    3. $PARTITION_NAME"
info "    4. $LITTLEFS_NAME"
info "    5. $MERGED_NAME（全量包，一键烧录 0x0）"
