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

# 补丁 Bluedroid A2DP Source 发送队列深度：IDF 写死 27 包 × 4112B ≈ 111KB 峰值内部堆，
# 经典 ESP32 上蓝牙发射 + WiFi 拉流并存必然把堆吃穿（free 掉到 <1KB、SBC malloc 4112 刷屏）。
# 钉到 6 包 ≈ 24KB（约 540ms 缓冲，听感无差异）。幂等：已补丁则跳过。
# 注意：env/esp-idf 是共享便携环境，但经典蓝牙 A2DP Source 只有本工程编译，不影响其他工程。
patch_btc_source_queue() {
    local rel="components/bt/host/bluedroid/btc/profile/std/a2dp"
    for f in "$IDF_PATH/$rel/btc_a2dp_source.c" "$IDF_PATH/$rel/btc_a2dp_source_ext_codec.c"; do
        [[ -f "$f" ]] || { warn "未找到 $f，跳过 TX 队列补丁"; continue; }
        if grep -q "MAX_OUTPUT_A2DP_SRC_FRAME_QUEUE_SZ[[:space:]]*(27)" "$f"; then
            sed -i 's/\(#define MAX_OUTPUT_A2DP_SRC_FRAME_QUEUE_SZ[[:space:]]*\)(27)/\1(6)/' "$f"
            info "补丁: $(basename "$f") A2DP TX 队列 27 -> 6（省约 86KB 峰值堆）"
        fi
        # 每帧 SBC 缓冲 osi_malloc(4112)（后降 1040）在电台拉流 + 蓝牙发射并存时，
        # 蓝牙协议栈常驻吃掉约 100KB，剩余 ~10KB 堆被电台大分配切碎，largest_block
        # 周期掉到 608~1024 < 1040，导致 prep_sbc_2_send no buffer 刷屏（见日志）。
        # 降到 (512+16)=528：MTU 上限 = 528 - SBC_OFFSET(24) - BT_HDR(8) = 496，仍 > 典型
        # SBC 帧(200~330B)，每包 1~2 帧（A2DP 标准就是 20ms 一帧），且 528 < 日志最低
        # largest_block=608，能穿过碎片窗口；6 包峰值仅 3KB。幂等：从 4096+16 或
        # 1024+16 统一打到 512+16。
        if grep -qE "BTC_MEDIA_AA_BUF_SIZE[[:space:]]*\((4096|1024)\+16\)" "$f"; then
            sed -i -E 's/(#define BTC_MEDIA_AA_BUF_SIZE[[:space:]]*)\((4096|1024)\+16\)/\1(512+16)/' "$f"
            info "补丁: $(basename "$f") BTC_MEDIA_AA_BUF_SIZE -> 512（穿碎片窗口，治 SBC malloc 1040 失败）"
        fi
    done
}
patch_btc_source_queue

# 补丁 Bluedroid A2DP Sink 接收队列深度：IDF 写死 25 帧（~500ms 抖动缓冲），
# 收模式（蓝牙音箱）下 RxSbcQ 每帧按 MTU 占 BT_HDR+SBC 堆，25 帧峰值占十几 KB。
# 用户只用收/发两个功能、单设备，10 帧（~200ms）足够抗链路抖动，省一半峰值堆。
# 幂等：已补丁则跳过。
patch_btc_sink_queue() {
    local rel="components/bt/host/bluedroid/btc/profile/std/a2dp"
    for f in "$IDF_PATH/$rel/btc_a2dp_sink.c" "$IDF_PATH/$rel/btc_a2dp_sink_ext_coedc.c"; do
        [[ -f "$f" ]] || { warn "未找到 $f，跳过 RX 队列补丁"; continue; }
        if grep -q "MAX_OUTPUT_A2DP_SNK_FRAME_QUEUE_SZ[[:space:]]*(25)" "$f"; then
            sed -i 's/\(#define MAX_OUTPUT_A2DP_SNK_FRAME_QUEUE_SZ[[:space:]]*\)(25)/\1(10)/' "$f"
            info "补丁: $(basename "$f") A2DP RX 队列 25 -> 10（省约一半收侧峰值堆）"
        fi
    done
}
patch_btc_sink_queue

# 真正的内部堆优化：A2DP Source SBC 帧静态池。
# 之前不断缩小 BTC_MEDIA_AA_BUF_SIZE(4112->1040->528) 只是「躲碎片」：
# btc_media_aa_prep_sbc_2_send 每 20ms osi_malloc(528)/osi_free 一次，与电台拉流/
# 网页/解码器的变长分配交错，在无 PSRAM 的 ESP32 上把 TLSF 堆切成碎片，
# largest_block 掉破 528 就报 "no buffer TxCnt 1" 卡顿。
# 这里在蓝牙分配收敛点 allocator.c 给 528B 建 BSS 静态池（12 槽 > TX 队列 6 +
# 在途 2）：蓝牙发射路径零动态堆分配、零碎片、不依赖堆碎片窗口。
# 槽大小必须与 btc_a2dp_source.c 的 BTC_MEDIA_AA_BUF_SIZE(512+16=528) 一致。
# 幂等：检测到 OSI_A2DP_SBC_POOL_BLK 即跳过。
patch_bt_osi_sbc_pool() {
    local rel="components/bt/common/osi/allocator.c"
    local f="$IDF_PATH/$rel"
    [[ -f "$f" ]] || { warn "未找到 $f，跳过 SBC 静态池补丁"; return; }
    if grep -q "OSI_A2DP_SBC_POOL_BLK" "$f"; then
        return 0
    fi
    python3 - "$f" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8').read()

pool = r'''
/* === A2DP Source SBC 帧静态池（esp32-bt-radio 内部堆优化） ===
 * 蓝牙发射每 20ms osi_malloc(528)/osi_free，与电台拉流/网页/解码器变长分配
 * 交错把无 PSRAM 的 TLSF 堆切碎，导致 largest_block 掉破 528 报 no buffer。
 * 把该固定尺寸收敛到静态池：发射路径零动态堆分配、零碎片、零 malloc 失败。
 * 12 槽 > TX 队列 6 + bta_av/avdt 在途 2，留足余量；池空时回退动态堆。
 * 大小须与 BTC_MEDIA_AA_BUF_SIZE(512+16=528) 一致。
 */
#include <stdint.h>
#define OSI_A2DP_SBC_POOL_BLK  528
#define OSI_A2DP_SBC_POOL_N    12
static uint8_t s_a2dp_sbc_pool[OSI_A2DP_SBC_POOL_N][OSI_A2DP_SBC_POOL_BLK]
    __attribute__((aligned(8)));
static uint32_t s_a2dp_sbc_pool_mask;

static void *osi_a2dp_sbc_pool_alloc(void)
{
    for (int i = 0; i < OSI_A2DP_SBC_POOL_N; ++i) {
        if (!(s_a2dp_sbc_pool_mask & (1u << i))) {
            s_a2dp_sbc_pool_mask |= (1u << i);
            return s_a2dp_sbc_pool[i];
        }
    }
    return NULL;
}

static void osi_a2dp_sbc_pool_free(void *p)
{
    uintptr_t addr = (uintptr_t)p;
    uintptr_t base = (uintptr_t)s_a2dp_sbc_pool;
    if (addr >= base && addr < base + sizeof(s_a2dp_sbc_pool)) {
        int idx = (int)((addr - base) / OSI_A2DP_SBC_POOL_BLK);
        s_a2dp_sbc_pool_mask &= ~(1u << idx);
    }
}
/* === end A2DP SBC pool === */
'''

a1 = 'extern void vPortFree(void *pv);\n'
assert a1 in s, 'anchor1 missing'
s = s.replace(a1, a1 + pool, 1)

a2 = 'void *osi_malloc_func(size_t size)\n{\n    void *p = osi_malloc_base(size);'
r2 = '''void *osi_malloc_func(size_t size)
{
    if (size == OSI_A2DP_SBC_POOL_BLK) {
        void *pooled = osi_a2dp_sbc_pool_alloc();
        if (pooled) return pooled;
    }
    void *p = osi_malloc_base(size);'''
assert a2 in s, 'anchor2 missing'
s = s.replace(a2, r2, 1)

a3 = 'void osi_free_func(void *ptr)\n{\n'
r3 = '''void osi_free_func(void *ptr)
{
    if ((uintptr_t)ptr >= (uintptr_t)s_a2dp_sbc_pool &&
        (uintptr_t)ptr <  (uintptr_t)s_a2dp_sbc_pool + sizeof(s_a2dp_sbc_pool)) {
        osi_a2dp_sbc_pool_free(ptr);
        return;
    }
'''
assert a3 in s, 'anchor3 missing'
s = s.replace(a3, r3, 1)

open(p, 'w', encoding='utf-8').write(s)
PY
    info "补丁: $(basename "$f") A2DP SBC 帧静态池 528B×12（蓝牙发射零堆分配、零碎片）"
}
patch_bt_osi_sbc_pool

# 致命根因：蓝牙耳机一连上，Bluedroid 一次性分配多个 BT_DEFAULT_BUFFER_SIZE(4096+16)=4112B
# 与 SDP_MAX_LIST_BYTE_COUNT=4096B 的协议缓冲（AVDT/AVRC/AVCT/SDP/L2CAP 全共用这两个宏），
# 在无 PSRAM 的 ESP32 上「蓝牙发射常驻 + 网页 httpd + 电台 PCM 8KB」把 largest 压到 <2KB 后，
# 4112/4096 全部 malloc failed → 蓝牙协议栈瘫掉 + wifi:m f null 刷屏 + httpd 全崩
# （见日志 free 从 23280 一路崩到 140、SDP - no gki buf to save rsp）。
# 本工程只用 A2DP 收/发 + AVRCP 基本播放控制：A2DP 媒体包走独立的 BTC_MEDIA_AA_BUF_SIZE(528B)，
# L2CAP 信令 MTU 672，AVRCP/SDP 协议消息均 <1KB，故把这两个缓冲降到 1040/1024：
# L2CAP_MAX_RX_PAYLOAD = 1040 - L2CAP_PKT_OVERHEAD(4) - HCI_ACL_PREAMBLE(5) - BT_HDR(8) = 1023 >= 672，
# 连接态省约 12KB 且单个 1KB 缓冲能穿过碎片窗口。幂等：已补丁则跳过。
patch_bt_buffer_sizes() {
    local f="$IDF_PATH/components/bt/host/bluedroid/common/include/common/bt_target.h"
    [[ -f "$f" ]] || { warn "未找到 $f，跳过协议缓冲补丁"; return 0; }
    if grep -qE "#define BT_DEFAULT_BUFFER_SIZE[[:space:]]*\(4096[[:space:]]*\+[[:space:]]*16\)" "$f"; then
        sed -i -E 's/(#define BT_DEFAULT_BUFFER_SIZE[[:space:]]*)\(4096[[:space:]]*\+[[:space:]]*16\)/\1(1024 + 16)/' "$f"
        info "补丁: bt_target.h BT_DEFAULT_BUFFER_SIZE (4096+16) -> (1024+16)（省连接态协议缓冲 ~12KB）"
    fi
    if grep -qE "#define SDP_MAX_LIST_BYTE_COUNT[[:space:]]*4096" "$f"; then
        sed -i -E 's/(#define SDP_MAX_LIST_BYTE_COUNT[[:space:]]*)4096/\11024/' "$f"
        info "补丁: bt_target.h SDP_MAX_LIST_BYTE_COUNT 4096 -> 1024（省 SDP 响应缓冲 3KB）"
    fi
}
patch_bt_buffer_sizes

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
ensure_sdkconfig CONFIG_LWIP_TCP_WND_DEFAULT 16384
ensure_sdkconfig CONFIG_LWIP_TCP_SND_BUF_DEFAULT 5760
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
ensure_sdkconfig CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM 12
ensure_sdkconfig CONFIG_ESP_WIFI_RX_BA_WIN 6
# 发包缓冲 8->6：实测连蓝牙后 free heap 只剩 1.4KB、BT_OSI malloc 152B 都失败、
# wifi 打印 "m f null" 丢包，说明收/发+httpd 槽位叠加超了。收发缓冲的收侧保持 12
# （降了会撑满 AMPDU 窗），只砍发侧峰值。
ensure_sdkconfig CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM 6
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
