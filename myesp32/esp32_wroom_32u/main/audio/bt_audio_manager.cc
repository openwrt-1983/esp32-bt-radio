// 经典蓝牙（BR/EDR）A2DP 音频管理（ESP32-WROOM-32U）—— esp32-bt-radio
//
// 角色（配网页「蓝牙」页切换，保存到 NVS namespace "bt" key "mode"）：
//   0 关闭（默认）：不初始化蓝牙协议栈，启动时 esp_bt_mem_release 把预留内存还给内部堆。
//   1 蓝牙发射（A2DP Source）：网络电台解码输出到 AudioCodec::OutputData 的 PCM
//     （48 kHz 单声道）经旁路钩子取一份，重采样成 44.1 kHz 立体声交给 A2DP SBC 发出去；
//     连上耳机/音箱后本地喇叭静音，断开/未播放时本地喇叭照常出声。
//   2 蓝牙音箱（A2DP Sink）：纯蓝牙模式。手机/电脑连本机，A2DP 解出的 PCM
//     （44.1/48/32/16 kHz 立体声）重采样到 48 kHz 立体声，经板载 MAX98357A 播放；
//     不连 Wi-Fi、不播网络电台，长按 BOOT 键（GPIO0）3 秒写回 mode 0 并重启退出。
//
// 切换角色（配网 /bt/mode）保存后重启生效：mode 0 已把蓝牙预留内存归还内部堆，运行期无法再初始化；
// mode 2 是纯蓝牙独立模式，同样需要重启进入。
//
// 对配网组件（components/wifi_config）通过文件末尾的 C 接口通信，对方用 weak 声明调用。

#include "bt_audio_manager.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "cJSON.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"

#include <nvs.h>
#include "audio_codec.h"
#include "oled_display.h"

#include <cstddef>
#include <string>

// Bluedroid 内部 bond 配置存储（NVS namespace "bt_config.conf"）：配对密钥 LinkKey
// 就存在这里。通过 btc_config_* 读写，使配置文件导出/导入可携带配对密钥，刷机后
// 导入配置无需重新配对即可回连。符号来自 IDF bt 组件（libbt.a）。
extern "C" {
struct btc_config_section_iter_t;
bool btc_config_get_int(const char* section, const char* key, int* value);
bool btc_config_set_int(const char* section, const char* key, int value);
bool btc_config_get_bin(const char* section, const char* key, uint8_t* value, size_t* length);
bool btc_config_set_bin(const char* section, const char* key, const uint8_t* value, size_t length);
bool btc_config_exist(const char* section, const char* key);
void btc_config_flush(void);
void btc_config_lock(void);
void btc_config_unlock(void);
const btc_config_section_iter_t* btc_config_section_begin(void);
const btc_config_section_iter_t* btc_config_section_end(void);
const btc_config_section_iter_t* btc_config_section_next(const btc_config_section_iter_t* section);
const char* btc_config_section_name(const btc_config_section_iter_t* section);
}

// main.cc 里的全局对象
extern AudioCodec* g_audio_codec;
extern OledDisplay* g_oled;

// BOOT 键（classic ESP32 DevKit：GPIO0，低电平有效，内部上拉）
#define BOOT_BUTTON_GPIO GPIO_NUM_0

#define TAG "BtAudio"

namespace {

// ---------------------------------------------------------------- NVS 模式存取
int BtModeLoad() {
    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open("bt", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, "mode", &v) != ESP_OK) v = 0;
        nvs_close(h);
    }
    if (v < 0 || v > 2) v = 0;
    return static_cast<int>(v);
}

void BtModeSave(int mode) {
    nvs_handle_t h;
    if (nvs_open("bt", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "mode", mode);
        nvs_commit(h);
        nvs_close(h);
    }
}

// 蓝牙发射增益（百分比 25~400，100 = 1.0× = 0dB，存 NVS bt/gain）
// 与耳机侧 AVRCP 绝对音量（0~127，耳机音量键上报）相乘作为最终 PCM 增益。
std::atomic<int> s_tx_gain{100};
std::atomic<int> s_avrc_vol{127};

int BtGainLoad() {
    nvs_handle_t h;
    int32_t v = 100;
    if (nvs_open("bt", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, "gain", &v) != ESP_OK) v = 100;
        nvs_close(h);
    }
    if (v < 25 || v > 400) v = 100;
    return static_cast<int>(v);
}

void BtGainSave(int percent) {
    nvs_handle_t h;
    if (nvs_open("bt", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "gain", percent);
        nvs_commit(h);
        nvs_close(h);
    }
}

// 增益后的软限幅：峰值越过 0.75 满幅才进入 tanh 平滑压顶，避免硬削顶的"咔"声
static inline int16_t GainClip(float x) {
    constexpr float kLim = 24576.0f;              // 0.75 × 32768
    constexpr float kRange = 32767.0f - kLim;
    if (x > kLim) {
        x = kLim + kRange * tanhf((x - kLim) / kRange * 1.5708f);
    } else if (x < -kLim) {
        x = -kLim - kRange * tanhf((-x - kLim) / kRange * 1.5708f);
    }
    if (x > 32767.0f) x = 32767.0f;
    if (x < -32768.0f) x = -32768.0f;
    return static_cast<int16_t>(x);
}

// ---------------------------------------------------------------- 常量
constexpr int kSinkRingSize = 4096;    // 8192 B，48 kHz 立体声约 43 ms（int16 计数）
// 蓝牙发射环形缓冲：85 ms 已足够吸收网络/A2DP 的抖动，再大只会挤占本来就紧张的
// 内部堆连续块（实测 8192 样本=16KB 时，Helix AAC 解码器要的 20.7KB 连续块直接拿不到）。
constexpr int kSrcRingSize = 4096;     // 8192 B，48 kHz 单声道约 85 ms（只按 mode1 分配）
constexpr int kSrcRingSizeMid = 2048;  // 分配失败回退：约 43 ms
constexpr int kSrcRingSizeMin = 1024;  // 再失败回退：约 21 ms
constexpr int kSinkChunk = 240;        // 每次写 I2S 的帧数（240 帧 = 5 ms @48k，480 个 int16）
constexpr int kMaxDevices = 24;
constexpr int kMaxNameLen = 48;

enum Role : int { ROLE_OFF = 0, ROLE_SOURCE = 1, ROLE_SINK = 2 };
enum RoleState : int {
    RS_NONE = 0,
    RS_INITING,
    RS_READY,
    RS_DEINITING,
};

// 事件类型
enum EvtType : uint8_t {
    EV_SET_MODE = 1,
    EV_SCAN_START,
    EV_SCAN_STOP,
    EV_CONNECT,
    EV_DISCONNECT,
    EV_REMOVE_BOND,
    EV_PROF_STATE,     // arg: 1=INIT 成功, 2=DEINIT 成功
    EV_CONN_STATE,     // arg: esp_a2d_connection_state_t
    EV_AUDIO_STATE,    // arg: esp_a2d_audio_state_t
    EV_MEDIA_ACK,      // arg: cmd, arg2: status
    EV_HEARTBEAT,
};

struct BtEvent {
    uint8_t type;
    uint8_t arg;
    uint8_t arg2;
    uint8_t bda[6];
};

struct SharedInfo {
    int mode = 0;
    bool stack_ok = false;
    bool profile_ready = false;
    bool connected = false;
    bool audio_started = false;
    bool scanning = false;
    char peer_mac[18] = {};
    char peer_name[kMaxNameLen] = {};
    char local_name[32] = {};
    char last_error[48] = {};
};

struct DeviceEntry {
    uint8_t bda[6];
    char name[kMaxNameLen];
    int8_t rssi;
    bool audio;
};

// ---------------------------------------------------------------- 全局状态
QueueHandle_t s_queue = nullptr;
TaskHandle_t s_bt_task = nullptr;
TaskHandle_t s_sink_task = nullptr;
esp_timer_handle_t s_hb_timer = nullptr;
std::atomic<bool> s_started{false};
std::atomic<bool> s_restart_scheduled{false};
std::atomic<int> s_want_mode{0};
std::atomic<int> s_hook_mode{0};   // 0=直通, 1=蓝牙发射旁路取流, 2=蓝牙音箱播放中屏蔽本地输出
std::atomic<bool> s_source_mute_local{false};   // 蓝牙发射已连接且正在放音：本地喇叭静音
thread_local bool t_sink_write = false;

std::mutex s_info_mutex;
SharedInfo s_info;

std::mutex s_dev_mutex;
DeviceEntry s_devices[kMaxDevices];
int s_device_count = 0;

// 仅在 BT worker 任务里访问
bool s_stack_inited = false;
int s_cur_role = ROLE_OFF;
int s_role_state = RS_NONE;
int s_media_state = 0;   // 0 idle, 1 checking src ready, 2 starting, 3 started
bool s_connected = false;
bool s_audio_started = false;
uint8_t s_peer_bda[6] = {};
bool s_disc_running = false;      // GAP inquiry 是否在跑（GAP 回调更新）
bool s_connecting = false;        // A2DP 连接已下发、未收到结果
bool s_autoconn_active = false;   // 当前 s_connecting 是自动回连发起的（可被用户手动连接抢占）
int64_t s_autoconn_start_us = 0;  // 自动回连发起时间（看门狗超时用）
uint8_t s_autofail_bda[6] = {};   // 最近自动回连失败的设备
int64_t s_autofail_us = 0;        // 失败时间（失败后 90s 内不重试同一台）
int64_t s_scan_pause_us = 0;      // 扫描开始后 45s 内不自动回连（paging 抢基带导致搜不到设备）
uint8_t s_pending_bda[6] = {};    // 等发现停止后再连的目标
bool s_pending_connect = false;

// ---------------------------------------------------------------- 音频缓冲
int16_t* s_sink_ring = nullptr;
int s_sink_head = 0, s_sink_tail = 0, s_sink_count = 0;
std::mutex s_sink_mutex;

int16_t* s_src_ring = nullptr;
int s_src_ring_cap = 0;   // 实际分配到的容量（malloc 失败时逐级回退）
int s_src_head = 0, s_src_tail = 0, s_src_count = 0;
std::mutex s_src_mutex;
std::condition_variable s_src_cv;   // 蓝牙发射静音本地时，用消费节奏给解码线程做背压

std::atomic<int> s_sink_rate{44100};
std::atomic<int> s_sink_ch{2};

// ---------------------------------------------------------------- 前向声明
void GapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param);
void A2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param);
bool InitBtStack();
void WorkerApplyMode();
void StartProfile(int role);
void StopProfile();
void HandleProfState(uint8_t arg);
void HandleConnState(uint8_t state, const uint8_t* bda);
void HandleAudioState(uint8_t state);
void HandleMediaAck(uint8_t cmd, uint8_t status);
void HandleHeartbeat();

// ---------------------------------------------------------------- 小工具
inline int16_t Clamp16(float v) {
    if (v >= 32767.0f) return 32767;
    if (v <= -32768.0f) return -32768;
    return static_cast<int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

void BdaToStr(const uint8_t* bda, char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

bool StrToBda(const char* s, uint8_t out[6]) {
    if (!s) return false;
    int nib_count = 0;
    uint8_t cur = 0;
    for (const char* p = s; *p && nib_count < 12; ++p) {
        int v = -1;
        if (*p >= '0' && *p <= '9') v = *p - '0';
        else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
        else continue;
        if ((nib_count & 1) == 0) {
            cur = static_cast<uint8_t>(v << 4);
        } else {
            out[nib_count >> 1] = static_cast<uint8_t>(cur | v);
        }
        ++nib_count;
    }
    return nib_count == 12;
}

// 严格 hex 字符串 → 二进制，长度必须恰好 maxlen 字节
int HexToBin(const char* s, uint8_t* out, int maxlen) {
    if (!s) return -1;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    int len = 0;
    while (s[0] && s[1] && len < maxlen) {
        int hi = nib(s[0]), lo = nib(s[1]);
        if (hi < 0 || lo < 0) return -1;
        out[len++] = static_cast<uint8_t>((hi << 4) | lo);
        s += 2;
    }
    return (s[0] == '\0' && len == maxlen) ? len : -1;
}

bool PostEvent(uint8_t type, uint8_t arg = 0, uint8_t arg2 = 0, const uint8_t* bda = nullptr) {
    if (!s_queue) return false;
    BtEvent ev = {};
    ev.type = type;
    ev.arg = arg;
    ev.arg2 = arg2;
    if (bda) memcpy(ev.bda, bda, 6);
    return xQueueSend(s_queue, &ev, 0) == pdTRUE;
}

void SetError(const char* msg) {
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snprintf(s_info.last_error, sizeof(s_info.last_error), "%s", msg ? msg : "");
    }
    ESP_LOGE(TAG, "%s", msg ? msg : "");
}

// ---------------------------------------------------------------- JSON 构造
struct JBuf {
    char* p;
    int cap;
    int n;

    void add(const char* s) {
        if (!p || cap <= 1) return;
        while (*s && n < cap - 1) p[n++] = *s++;
        p[n] = '\0';
    }

    void addf(const char* fmt, ...) {
        if (!p || cap <= 1 || n >= cap - 1) return;
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(p + n, static_cast<size_t>(cap - n), fmt, ap);
        va_end(ap);
        if (w > 0) {
            n += w;
            if (n > cap - 1) n = cap - 1;
        }
    }

    void addStr(const char* s) {
        add("\"");
        if (s) {
            for (const unsigned char* c = reinterpret_cast<const unsigned char*>(s); *c; ++c) {
                if (*c == '"' || *c == '\\') {
                    char t[3] = {'\\', static_cast<char>(*c), 0};
                    add(t);
                } else if (*c == '\n') {
                    add("\\n");
                } else if (*c == '\r') {
                    add("\\r");
                } else if (*c == '\t') {
                    add("\\t");
                } else if (*c < 0x20) {
                    char t[8];
                    snprintf(t, sizeof(t), "\\u%04x", *c);
                    add(t);
                } else {
                    char t[2] = {static_cast<char>(*c), 0};
                    add(t);
                }
            }
        }
        add("\"");
    }
};

// ---------------------------------------------------------------- 设备列表
void RecordDevice(const uint8_t* bda, const char* name, int rssi, uint32_t cod) {
    if (!bda) return;
    bool audio = false;
    if (cod != 0) {
        uint32_t srvc = esp_bt_gap_get_cod_srvc(cod);
        uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
        audio = (srvc & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO)) != 0 ||
                major == ESP_BT_COD_MAJOR_DEV_AV;
    }
    const bool has_name = (name && name[0]);
    if (!has_name && !audio) return;   // 没名字也不是音频类设备，不占列表
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    for (int i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].bda, bda, 6) == 0) {
            if (has_name) {
                snprintf(s_devices[i].name, sizeof(s_devices[i].name), "%s", name);
            }
            s_devices[i].rssi = static_cast<int8_t>(rssi);
            if (cod != 0) s_devices[i].audio = audio;
            return;
        }
    }
    if (s_device_count >= kMaxDevices) return;
    DeviceEntry& e = s_devices[s_device_count++];
    memcpy(e.bda, bda, 6);
    snprintf(e.name, sizeof(e.name), "%s", has_name ? name : "");
    e.rssi = static_cast<int8_t>(rssi);
    e.audio = audio;
}

bool LookupSavedName(const uint8_t* bda, char* out, int out_cap);   // 定义在下方（持久化段）

// 仅查扫描缓存，需已持有 s_dev_mutex（BuildDevicesJson 等锁内场景复用）
bool LookupScanListLocked(const uint8_t* bda, char* out, int out_cap) {
    for (int i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].bda, bda, 6) == 0) {
            snprintf(out, static_cast<size_t>(out_cap), "%s", s_devices[i].name);
            return true;
        }
    }
    return false;
}

bool LookupDeviceName(const uint8_t* bda, char* out, int out_cap) {
    {
        std::lock_guard<std::mutex> lock(s_dev_mutex);
        if (LookupScanListLocked(bda, out, out_cap)) return true;
    }
    // 扫描列表里没有（重启后/未扫描过）：查 NVS 持久化的已配对设备名
    return LookupSavedName(bda, out, out_cap);
}

void ClearDevices() {
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    s_device_count = 0;
}

// ------------------------------------------------ 已配对设备名称持久化
// 扫描列表（s_devices）是易失的：重启/每次扫描 ClearDevices 后就没了，
// 已配对设备在网页上会显示成"未知设备"。这里把名字存 NVS（bt/names blob，
// 最多 8 条），并记 last_mac/last_name 供网页在断开/重启后仍显示最近设备。
struct SavedName { uint8_t bda[6]; char name[kMaxNameLen]; };
constexpr int kMaxSavedNames = 8;
SavedName s_saved_names[kMaxSavedNames];
int s_saved_count = 0;
char s_last_mac[18] = {};
char s_last_name[kMaxNameLen] = {};

void LoadSavedNames() {
    nvs_handle_t h;
    if (nvs_open("bt", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_saved_names);
    if (nvs_get_blob(h, "names", s_saved_names, &len) == ESP_OK &&
        len >= sizeof(SavedName)) {
        s_saved_count = static_cast<int>(len / sizeof(SavedName));
        if (s_saved_count > kMaxSavedNames) s_saved_count = kMaxSavedNames;
    }
    char mac[18] = {}, name[kMaxNameLen] = {};
    size_t mlen = sizeof(mac), nlen = sizeof(name);
    if (nvs_get_str(h, "last_mac", mac, &mlen) == ESP_OK) {
        snprintf(s_last_mac, sizeof(s_last_mac), "%s", mac);
    }
    if (nvs_get_str(h, "last_name", name, &nlen) == ESP_OK) {
        snprintf(s_last_name, sizeof(s_last_name), "%s", name);
    }
    nvs_close(h);
}

void SaveSavedNamesLocked() {
    nvs_handle_t h;
    if (nvs_open("bt", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "names", s_saved_names, sizeof(SavedName) * s_saved_count);
    nvs_set_str(h, "last_mac", s_last_mac);
    nvs_set_str(h, "last_name", s_last_name);
    nvs_commit(h);
    nvs_close(h);
}

// 记住设备名（配对完成/拿到远端名/连接成功时调用）；同设备更新名，满 8 条挤掉最旧
void RememberPeerName(const uint8_t* bda, const char* name) {
    if (!bda || !name || !name[0]) return;
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    bool changed = false;
    int slot = -1;
    for (int i = 0; i < s_saved_count; ++i) {
        if (memcmp(s_saved_names[i].bda, bda, 6) == 0) { slot = i; break; }
    }
    if (slot >= 0) {
        if (strcmp(s_saved_names[slot].name, name) != 0) {
            snprintf(s_saved_names[slot].name, sizeof(s_saved_names[slot].name), "%s", name);
            changed = true;
        }
    } else if (s_saved_count < kMaxSavedNames) {
        slot = s_saved_count++;
        memcpy(s_saved_names[slot].bda, bda, 6);
        snprintf(s_saved_names[slot].name, sizeof(s_saved_names[slot].name), "%s", name);
        changed = true;
    } else {
        memmove(&s_saved_names[0], &s_saved_names[1],
                sizeof(SavedName) * (kMaxSavedNames - 1));
        memcpy(s_saved_names[kMaxSavedNames - 1].bda, bda, 6);
        snprintf(s_saved_names[kMaxSavedNames - 1].name,
                 sizeof(s_saved_names[kMaxSavedNames - 1].name), "%s", name);
        changed = true;
    }
    BdaToStr(bda, s_last_mac);
    if (strcmp(s_last_name, name) != 0) {
        snprintf(s_last_name, sizeof(s_last_name), "%s", name);
        changed = true;
    }
    if (changed) SaveSavedNamesLocked();
}

bool LookupSavedName(const uint8_t* bda, char* out, int out_cap) {
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    for (int i = 0; i < s_saved_count; ++i) {
        if (memcmp(s_saved_names[i].bda, bda, 6) == 0 && s_saved_names[i].name[0]) {
            snprintf(out, static_cast<size_t>(out_cap), "%s", s_saved_names[i].name);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------ 自动回连（发射模式）
// 已配对/连接过的耳机配对后通常退出可被发现状态，扫描搜不到它；
// 但只要它重新开机进入范围，我们主动发起 ACL 连接就能连上并重新配对。
// 发射模式未连接时每 ~15s 轮询一次记忆的设备，实现"设备一出现就自动连接"。
constexpr int64_t kAutoconnIntervalUs = 15000000LL;        // 15s 一次尝试
constexpr int64_t kManualSuppressUs = 300000000LL;         // 手动断开后 5 分钟内不自动回连
int64_t s_last_autoconn_us = -kAutoconnIntervalUs;         // 负初值：启动后第一次心跳立即尝试
int s_autoconn_idx = 0;                                    // 轮询候选索引
int64_t s_manual_disc_us = 0;                              // 手动断开时间戳（0=无）
uint8_t s_manual_disc_bda[6] = {};

// 回连候选 = 蓝牙协议栈配对表 ∪ NVS 记忆设备（去重）
int CollectReconnectCandidates(uint8_t out[][6], int cap) {
    int n = 0;
    if (s_stack_inited) {
        esp_bd_addr_t bonds[8];
        int nb = esp_bt_gap_get_bond_device_num();
        if (nb > 8) nb = 8;
        if (nb > 0 && esp_bt_gap_get_bond_device_list(&nb, bonds) == ESP_OK) {
            for (int i = 0; i < nb && n < cap; ++i) {
                memcpy(out[n++], bonds[i], 6);
            }
        }
    }
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    for (int i = 0; i < s_saved_count && n < cap; ++i) {
        bool dup = false;
        for (int j = 0; j < n; ++j) {
            if (memcmp(out[j], s_saved_names[i].bda, 6) == 0) { dup = true; break; }
        }
        if (!dup) memcpy(out[n++], s_saved_names[i].bda, 6);
    }
    return n;
}

// ---------------------------------------------------------------- 环形缓冲
void SinkRingPush(const int16_t* d, int n) {
    if (!s_sink_ring || n <= 0) return;
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    for (int i = 0; i < n; ++i) {
        if (s_sink_count >= kSinkRingSize) {
            s_sink_tail = (s_sink_tail + 1) % kSinkRingSize;
            --s_sink_count;
        }
        s_sink_ring[s_sink_head] = d[i];
        s_sink_head = (s_sink_head + 1) % kSinkRingSize;
        ++s_sink_count;
    }
}

int SinkRingPop(int16_t* out, int max_n) {
    if (!s_sink_ring || max_n <= 0) return 0;
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    int n = 0;
    while (n < max_n && s_sink_count > 0) {
        out[n++] = s_sink_ring[s_sink_tail];
        s_sink_tail = (s_sink_tail + 1) % kSinkRingSize;
        --s_sink_count;
    }
    return n;
}

void SinkRingClear() {
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    s_sink_head = s_sink_tail = s_sink_count = 0;
}

void SrcRingPush(const int16_t* d, int n) {
    if (!s_src_ring || s_src_ring_cap <= 0 || n <= 0) return;
    // 蓝牙发射且本地喇叭已静音时，I2S 不再提供 48 kHz 节拍，这里必须由 A2DP 的
    // 44.1 kHz 消费节奏给解码线程做背压；否则解码会按网络到达速度猛跑，把环冲爆后
    // 在两次网络突发之间欠载，表现为“连蓝牙就卡住/很卡”。
    const bool pace = s_source_mute_local.load(std::memory_order_relaxed) &&
                      s_hook_mode.load(std::memory_order_relaxed) == 1;
    std::unique_lock<std::mutex> lock(s_src_mutex, std::defer_lock);
    if (!pace) {
        if (!lock.try_lock()) return;   // 本地还在出声：I2S 是节拍器，这里只做旁路拷贝
    } else {
        lock.lock();
        // 等消费端腾出足够空间（按本帧长度等，避免每次只等 1 个样本又立刻覆盖丢帧）；
        // 200 ms 超时后仍按“满则覆盖最旧”继续，避免耳机暂停时永久卡死。
        const int need = (n < s_src_ring_cap) ? n : s_src_ring_cap;
        s_src_cv.wait_for(lock, std::chrono::milliseconds(200), [&] {
            return s_src_count + need <= s_src_ring_cap ||
                   !s_source_mute_local.load(std::memory_order_relaxed) ||
                   s_hook_mode.load(std::memory_order_relaxed) != 1;
        });
    }
    for (int i = 0; i < n; ++i) {
        if (s_src_count >= s_src_ring_cap) {
            s_src_tail = (s_src_tail + 1) % s_src_ring_cap;
            --s_src_count;
        }
        s_src_ring[s_src_head] = d[i];
        s_src_head = (s_src_head + 1) % s_src_ring_cap;
        ++s_src_count;
    }
}

void SrcRingClear() {
    {
        std::lock_guard<std::mutex> lock(s_src_mutex);
        s_src_head = s_src_tail = s_src_count = 0;
    }
    s_src_cv.notify_all();   // 唤醒可能正等空间的解码线程
}

// ---------------------------------------------------------------- 输出钩子
bool AudioOutputHook(const int16_t* data, int samples) {
    int mode = s_hook_mode.load(std::memory_order_relaxed);
    if (mode == 0) return true;
    if (mode == 2) {
        // 蓝牙音箱播放中：只放行 BT 音箱任务自己的写入，屏蔽电台/本地输出
        return t_sink_write;
    }
    // mode == 1：蓝牙发射，旁路拷一份 PCM 到环形缓冲（AudioCodec 输出是单声道）
    if (data && samples > 0) SrcRingPush(data, samples);
    // 连上蓝牙耳机并开始放音后静音本地喇叭；未连接/未放音时本地照常出声
    return !s_source_mute_local.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------- 蓝牙音箱（Sink）解码回调
// 手机发来的 SBC PCM（44.1/48/32/16 kHz，单/立体声）重采样到板载 I2S 的 48 kHz 立体声。
struct SinkResampler {
    float step = 44100.0f / 48000.0f;   // 每个输出帧前进的输入帧数 = src_rate / 48000
    float t = 0.0f;
    float prevL = 0.0f, prevR = 0.0f;
    bool has_prev = false;
    int channels = 2;

    void Reset(int rate, int ch) {
        step = static_cast<float>(rate) / 48000.0f;
        if (step <= 0.0f) step = 1.0f;
        t = 0.0f;
        prevL = prevR = 0.0f;
        has_prev = false;
        channels = (ch == 1) ? 1 : 2;
    }
};

SinkResampler s_sink_rs;
int s_sink_rs_rate = -1;
int s_sink_rs_ch = -1;

void SinkDataCallback(const uint8_t* buf, uint32_t len) {
    if (!buf || len < 2) return;
    if (s_hook_mode.load(std::memory_order_relaxed) != 2) return;

    int rate = s_sink_rate.load(std::memory_order_relaxed);
    int ch = s_sink_ch.load(std::memory_order_relaxed);
    if (rate != s_sink_rs_rate || ch != s_sink_rs_ch) {
        s_sink_rs.Reset(rate, ch);
        s_sink_rs_rate = rate;
        s_sink_rs_ch = ch;
        ESP_LOGI(TAG, "Sink resampler reset: %d Hz %d ch -> 48000 Hz stereo", rate, ch);
    }

    const int16_t* pcm = reinterpret_cast<const int16_t*>(buf);
    const int c = s_sink_rs.channels;
    const int frames = static_cast<int>(len / (2 * c));
    int16_t tmp[kSinkChunk * 2];
    int n = 0;

    for (int i = 0; i < frames; ++i) {
        const float l = static_cast<float>(pcm[i * c]);
        const float r = (c == 2) ? static_cast<float>(pcm[i * c + 1]) : l;
        if (!s_sink_rs.has_prev) {
            s_sink_rs.prevL = l;
            s_sink_rs.prevR = r;
            s_sink_rs.has_prev = true;
            continue;
        }
        while (s_sink_rs.t < 1.0f) {
            tmp[n++] = Clamp16(s_sink_rs.prevL + (l - s_sink_rs.prevL) * s_sink_rs.t);
            tmp[n++] = Clamp16(s_sink_rs.prevR + (r - s_sink_rs.prevR) * s_sink_rs.t);
            if (n >= static_cast<int>(sizeof(tmp) / sizeof(tmp[0]))) {
                SinkRingPush(tmp, n);
                n = 0;
            }
            s_sink_rs.t += s_sink_rs.step;
        }
        s_sink_rs.t -= 1.0f;
        s_sink_rs.prevL = l;
        s_sink_rs.prevR = r;
    }
    if (n > 0) SinkRingPush(tmp, n);
}

// ---------------------------------------------------------------- 蓝牙发射（Source）取流
// AudioCodec::OutputData 给出的是板载采样率（48 kHz）单声道 PCM，
// 这里线性插值成 44.1 kHz 并复制到左右声道（A2DP Source 默认输出格式）。
int16_t s_src_chunk[64];
int s_src_chunk_len = 0;
int s_src_chunk_pos = 0;
float s_src_t = 0.0f;
float s_src_prev = 0.0f;
float s_src_cur = 0.0f;
bool s_src_init = false;
int s_src_gain_vol = -1;
float s_src_gain = 1.0f;

void SrcResetStream() {
    s_src_chunk_len = 0;
    s_src_chunk_pos = 0;
    s_src_t = 0.0f;
    s_src_prev = 0.0f;
    s_src_cur = 0.0f;
    s_src_init = false;
    SrcRingClear();
}

void SrcRefillChunk() {
    int vol = 100;
    if (g_audio_codec) {
        vol = g_audio_codec->output_volume();
    }
    if (vol != s_src_gain_vol) {
        s_src_gain_vol = vol;
        int v = vol < 0 ? 0 : (vol > 100 ? 100 : vol);
        s_src_gain = (v == 0) ? 0.0f :
            powf(10.0f, (static_cast<float>(v) - 100.0f) * 0.25f / 20.0f);
    }
    int n = 0;
    if (s_src_ring && s_src_ring_cap > 0) {
        {
            std::lock_guard<std::mutex> lock(s_src_mutex);
            while (n < static_cast<int>(sizeof(s_src_chunk) / sizeof(s_src_chunk[0])) && s_src_count > 0) {
                int16_t v = s_src_ring[s_src_tail];
                s_src_tail = (s_src_tail + 1) % s_src_ring_cap;
                --s_src_count;
                s_src_chunk[n++] = Clamp16(static_cast<float>(v) * s_src_gain);
            }
        }
        if (n > 0) s_src_cv.notify_one();   // 已腾出空间，唤醒等背压的解码线程
    }
    s_src_chunk_len = n;
    s_src_chunk_pos = 0;
}

float SrcNextSample() {
    if (s_src_chunk_pos >= s_src_chunk_len) {
        SrcRefillChunk();
        if (s_src_chunk_len == 0) return 0.0f;   // 欠载补静音，不推进重采样位置
    }
    return static_cast<float>(s_src_chunk[s_src_chunk_pos++]);
}

int32_t SourceDataCallback(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return 0;
    const int frames = static_cast<int>(len / 4);   // 44.1 kHz 立体声 16-bit
    int16_t* out = reinterpret_cast<int16_t*>(buf);
    const int src_rate = g_audio_codec ? g_audio_codec->output_sample_rate() : 48000;
    const float step = static_cast<float>(src_rate) / 44100.0f;
    if (!s_src_init) {
        s_src_prev = SrcNextSample();
        s_src_cur = SrcNextSample();
        s_src_t = 0.0f;
        s_src_init = true;
    }
    for (int i = 0; i < frames; ++i) {
        while (s_src_t >= 1.0f) {
            s_src_t -= 1.0f;
            s_src_prev = s_src_cur;
            s_src_cur = SrcNextSample();
        }
        float v = s_src_prev + (s_src_cur - s_src_prev) * s_src_t;
        // 最终增益 = 用户发射增益 × 耳机侧 AVRCP 绝对音量（耳机音量键上报，默认满格）
        v *= s_tx_gain.load(std::memory_order_relaxed) / 100.0f;
        v *= s_avrc_vol.load(std::memory_order_relaxed) / 127.0f;
        int16_t s = GainClip(v);
        out[2 * i] = s;
        out[2 * i + 1] = s;
        s_src_t += step;
    }
    return frames * 4;
}

// ---------------------------------------------------------------- 音箱输出任务
void SinkOutputTask(void*) {
    std::vector<int16_t> chunk(kSinkChunk * 2);   // 立体声交错
    while (true) {
        if (s_hook_mode.load(std::memory_order_relaxed) != 2) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        int got = SinkRingPop(chunk.data(), kSinkChunk * 2);
        if (got == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            got = SinkRingPop(chunk.data(), kSinkChunk * 2);
            if (got == 0) continue;
        }
        for (int i = got; i < kSinkChunk * 2; ++i) chunk[i] = 0;
        auto* codec = g_audio_codec;
        if (codec) {
            if (!codec->output_enabled()) {
                codec->EnableOutput(true);
            }
            // I2S 槽已改为单声道（BOTH 掩码），立体声数据先原地左右平均下混
            int frames = got / 2;
            for (int i = 0; i < frames; ++i) {
                chunk[i] = (int16_t)(((int32_t)chunk[i * 2] + chunk[i * 2 + 1]) / 2);
            }
            chunk.resize(frames);
            t_sink_write = true;   // 钩子放行本次本地输出
            codec->OutputData(chunk);
            t_sink_write = false;
        }
    }
}

// ---------------------------------------------------------------- 状态与角色切换
void UpdateHookMode() {
    int mode = 0;
    if (s_role_state == RS_READY) {
        if (s_cur_role == ROLE_SOURCE) {
            mode = 1;
        } else if (s_cur_role == ROLE_SINK && s_audio_started) {
            mode = 2;
        }
    }
    s_source_mute_local.store(mode == 1 && s_connected && s_audio_started);
    int old = s_hook_mode.exchange(mode);
    s_src_cv.notify_all();   // 静音状态/模式变化后，唤醒可能正等背压的解码线程
    if (old != mode) {
        ESP_LOGI(TAG, "Audio route -> %d (0 off, 1 source tap, 2 sink play)", mode);
    }
}

void SyncInfo() {
    std::lock_guard<std::mutex> lock(s_info_mutex);
    s_info.mode = s_want_mode.load();
    s_info.stack_ok = s_stack_inited;
    s_info.profile_ready = (s_role_state == RS_READY);
    s_info.connected = s_connected;
    s_info.audio_started = s_audio_started;
}

void SetPeerInfo(bool connected, const uint8_t* bda) {
    std::lock_guard<std::mutex> lock(s_info_mutex);
    s_info.connected = connected;
    s_info.audio_started = s_audio_started;
    if (connected && bda) {
        BdaToStr(bda, s_info.peer_mac);
        char name[kMaxNameLen] = {};
        if (LookupDeviceName(bda, name, sizeof(name))) {
            RememberPeerName(bda, name);
        }
        snprintf(s_info.peer_name, sizeof(s_info.peer_name), "%s", name);
    } else {
        // 断开后不清空 peer_mac/peer_name：网页在未连接时仍显示最近一次连接的设备
    }
}

// AVRCP TG：接收耳机/音箱侧的绝对音量命令（音量键、连接时音量同步）。
// 音量 0~127 直接作为发射 PCM 的乘数之一，耳机上按音量加减立即改变音量。
static void AvrcTgCallback(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t* param) {
    if (event == ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT) {
        int vol = param->set_abs_vol.volume;
        s_avrc_vol.store(vol, std::memory_order_relaxed);
        ESP_LOGI(TAG, "AVRC absolute volume: %d%%", vol * 100 / 127);
        esp_avrc_rn_param_t rn = {};
        rn.volume = static_cast<uint8_t>(vol);
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn);
    } else if (event == ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT) {
        if (param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            // 应答 INTERIM（携带当前音量），耳机才知道音量同步已注册
            esp_avrc_rn_param_t rn = {};
            rn.volume = static_cast<uint8_t>(s_avrc_vol.load(std::memory_order_relaxed));
            esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
        }
    }
}

bool InitBtStack() {
    if (s_stack_inited) return true;
    (void)esp_bt_controller_mem_release(ESP_BT_MODE_BLE);   // 只用经典蓝牙，释放 BLE 内存

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&bt_cfg);
    if (err != ESP_OK) {
        SetError("bt controller init failed");
        return false;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller enable failed: %s", esp_err_to_name(err));
        SetError("bt controller enable failed");
        return false;
    }
    ESP_LOGI(TAG, "BT controller up, free_heap=%u", (unsigned)esp_get_free_heap_size());
    esp_bluedroid_config_t bcfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bcfg.ssp_en = true;
    err = esp_bluedroid_init_with_cfg(&bcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid init failed: %s", esp_err_to_name(err));
        SetError("bluedroid init failed");
        return false;
    }
    ESP_LOGI(TAG, "Bluedroid init done, free_heap=%u", (unsigned)esp_get_free_heap_size());
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid enable failed: %s", esp_err_to_name(err));
        SetError("bluedroid enable failed");
        return false;
    }
    ESP_LOGI(TAG, "Bluedroid enabled, free_heap=%u", (unsigned)esp_get_free_heap_size());

    esp_bt_gap_register_callback(GapCallback);
    esp_a2d_register_callback(A2dCallback);
    // AVRCP TG（音量同步）：须在 A2DP profile init 之前初始化
    esp_avrc_tg_register_callback(AvrcTgCallback);
    esp_avrc_tg_init();

    esp_bt_sp_param_t sp = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;   // Just Works，自动配对
    esp_bt_gap_set_security_param(sp, &iocap, sizeof(uint8_t));
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code = {0};
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    char name[32];
    const uint8_t* bda = esp_bt_dev_get_address();
    if (bda) {
        snprintf(name, sizeof(name), "ESP32-BT-Radio-%02X%02X", bda[4], bda[5]);
    } else {
        snprintf(name, sizeof(name), "ESP32-BT-Radio");
    }
    esp_bt_gap_set_device_name(name);

    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snprintf(s_info.local_name, sizeof(s_info.local_name), "%s", name);
        s_info.stack_ok = true;
        s_info.last_error[0] = '\0';
    }
    s_stack_inited = true;

    if (!s_hb_timer) {
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { PostEvent(EV_HEARTBEAT); };
        args.arg = nullptr;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "bt_hb";
        if (esp_timer_create(&args, &s_hb_timer) == ESP_OK) {
            esp_timer_start_periodic(s_hb_timer, 3000 * 1000);
        }
    }
    ESP_LOGI(TAG, "BT stack up, name=%s, free_heap=%u", name, (unsigned)esp_get_free_heap_size());
    return true;
}

void StopProfile() {
    if (s_role_state == RS_READY) {
        if (s_cur_role == ROLE_SOURCE) {
            esp_a2d_source_deinit();
        } else if (s_cur_role == ROLE_SINK) {
            esp_a2d_sink_deinit();
        }
        s_role_state = RS_DEINITING;
    }
    s_src_cv.notify_all();   // 停 profile 时唤醒等背压的线程，避免卡在 SrcRingPush
}

void StartProfile(int role) {
    s_role_state = RS_INITING;
    esp_err_t err = ESP_OK;
    if (role == ROLE_SOURCE) {
        err = esp_a2d_source_init();
        if (err == ESP_OK) {
            err = esp_a2d_source_register_data_callback(SourceDataCallback);
        }
    } else if (role == ROLE_SINK) {
        err = esp_a2d_sink_init();
        if (err == ESP_OK) {
            err = esp_a2d_sink_register_data_callback(SinkDataCallback);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "a2dp profile init failed: %s", esp_err_to_name(err));
        s_role_state = RS_NONE;
        s_cur_role = ROLE_OFF;
        SetError("a2dp init failed");
    }
}

void DisconnectPeer() {
    if (!s_connected) return;
    if (s_cur_role == ROLE_SOURCE) {
        esp_a2d_source_disconnect(s_peer_bda);
    } else if (s_cur_role == ROLE_SINK) {
        esp_a2d_sink_disconnect(s_peer_bda);
    }
}

void WorkerApplyMode() {
    const int want = s_want_mode.load();

    if (want != ROLE_OFF && !s_stack_inited) {
        if (!InitBtStack()) {
            SyncInfo();
            return;
        }
    }

    if (want == ROLE_OFF) {
        if (s_role_state == RS_READY) {
            DisconnectPeer();
            StopProfile();
        }
        UpdateHookMode();
        SyncInfo();
        return;
    }

    if (s_role_state == RS_READY) {
        if (s_cur_role != want) {
            DisconnectPeer();
            StopProfile();
        } else {
            if (s_cur_role == ROLE_SINK) {
                esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            } else {
                esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            }
        }
    } else if (s_role_state == RS_NONE) {
        s_cur_role = want;
        StartProfile(want);
    }
    UpdateHookMode();
    SyncInfo();
}

void HandleProfState(uint8_t arg) {
    if (arg == 1) {
        s_role_state = RS_READY;
        if (s_cur_role == ROLE_SINK) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        } else if (s_cur_role == ROLE_SOURCE) {
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        }
        ESP_LOGI(TAG, "A2DP profile ready (role=%d), free_heap=%u", s_cur_role,
                 (unsigned)esp_get_free_heap_size());
    } else {
        s_role_state = RS_NONE;
        s_cur_role = ROLE_OFF;
        s_connected = false;
        s_audio_started = false;
        s_media_state = 0;
        ESP_LOGI(TAG, "A2DP profile deinitialized");
    }
    UpdateHookMode();
    SyncInfo();
    WorkerApplyMode();
}

void HandleConnState(uint8_t state, const uint8_t* bda) {
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        s_connected = true;
        s_connecting = false;
        s_autoconn_active = false;
        s_autofail_us = 0;      // 连上了，清掉失败抑制
        s_pending_connect = false;
        memcpy(s_peer_bda, bda, 6);
        s_media_state = 0;
        s_audio_started = false;
        s_manual_disc_us = 0;   // 已连上，清掉手动断开抑制
        SetPeerInfo(true, bda);
        char name[kMaxNameLen] = {};
        if (!LookupDeviceName(bda, name, sizeof(name))) {
            if (s_stack_inited) esp_bt_gap_read_remote_name(s_peer_bda);
        }
        if (s_cur_role == ROLE_SOURCE) {
            s_media_state = 1;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        }
        ESP_LOGI(TAG, "A2DP connected");
    } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        const bool was_auto = s_autoconn_active;
        s_connected = false;
        s_connecting = false;
        s_autoconn_active = false;
        s_audio_started = false;
        s_media_state = 0;
        // 自动回连失败（对端不在范围 page 超时）：90s 内不再试同一台，
        // 避免持续 paging 占住基带导致手动扫描搜不到设备
        if (was_auto && bda) {
            memcpy(s_autofail_bda, bda, 6);
            s_autofail_us = esp_timer_get_time();
        }
        if (s_cur_role == ROLE_SINK) SinkRingClear();
        SetPeerInfo(false, nullptr);
        if (s_role_state == RS_READY && s_cur_role == ROLE_SINK) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        }
        // 自动回连被用户手动连接抢占而断开：补发排队的用户连接请求
        if (s_pending_connect) {
            s_pending_connect = false;
            PostEvent(EV_CONNECT, 0, 0, s_pending_bda);
        }
        ESP_LOGI(TAG, "A2DP disconnected");
    }
    UpdateHookMode();
    SyncInfo();
}

void HandleAudioState(uint8_t state) {
    const bool started = (state == ESP_A2D_AUDIO_STATE_STARTED);
    s_audio_started = started;
    if (started) {
        if (s_cur_role == ROLE_SINK) {
            SinkRingClear();
        } else if (s_cur_role == ROLE_SOURCE) {
            SrcResetStream();
        }
    } else if (s_cur_role == ROLE_SOURCE) {
        s_media_state = 0;
    }
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        s_info.audio_started = started;
    }
    ESP_LOGI(TAG, "A2DP audio %s", started ? "started" : "suspended");
    UpdateHookMode();
}

void HandleMediaAck(uint8_t cmd, uint8_t status) {
    if (s_cur_role != ROLE_SOURCE) return;
    const bool ok = (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS);
    if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
        if (ok) {
            s_media_state = 2;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        } else {
            s_media_state = 0;
        }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
        if (ok) {
            s_media_state = 3;
        } else {
            s_media_state = 0;
        }
        ESP_LOGI(TAG, "Media START ack: %s", ok ? "success" : "fail");
    }
}

void HandleHeartbeat() {
    const int64_t now_us = esp_timer_get_time();
    // 看门狗：自动回连发出后 20s 还没收到 A2DP 状态回调（对端不在范围内 page 超时），
    // 强制复位连接标志，否则会一直挡住后续扫描/连接
    if (s_connecting && s_autoconn_active &&
        now_us - s_autoconn_start_us > 20000000LL) {
        ESP_LOGW(TAG, "Auto-reconnect watchdog: no callback in 20s, reset");
        s_connecting = false;
        s_autoconn_active = false;
        memcpy(s_autofail_bda, s_peer_bda, 6);
        s_autofail_us = now_us;
    }
    if (s_role_state == RS_READY && s_cur_role == ROLE_SOURCE && s_connected &&
        s_media_state == 0) {
        s_media_state = 1;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    }
    // 自动回连：发射模式、未连接、没在扫描/连接时，轮询记忆的设备发起连接
    if (s_role_state == RS_READY && s_cur_role == ROLE_SOURCE && !s_connected &&
        !s_connecting && !s_pending_connect && !s_disc_running &&
        now_us >= s_scan_pause_us) {
        const int64_t now = esp_timer_get_time();
        if (now - s_last_autoconn_us >= kAutoconnIntervalUs) {
            s_last_autoconn_us = now;
            uint8_t cands[16][6];
            int n = CollectReconnectCandidates(cands, 16);
            if (n > 0) {
                s_autoconn_idx %= n;
                for (int k = 0; k < n; ++k) {
                    int idx = (s_autoconn_idx + k) % n;
                    // 手动断开的设备 5 分钟内不自动回连（避免一断开就又连回去）
                    if (s_manual_disc_us &&
                        memcmp(cands[idx], s_manual_disc_bda, 6) == 0 &&
                        now - s_manual_disc_us < kManualSuppressUs) {
                        continue;
                    }
                    // 刚自动回连失败的设备 90s 内不重试（对端不在范围时持续 paging
                    // 会占住基带，让手动扫描搜不到设备）
                    if (s_autofail_us &&
                        memcmp(cands[idx], s_autofail_bda, 6) == 0 &&
                        now - s_autofail_us < 90000000LL) {
                        continue;
                    }
                    memcpy(s_peer_bda, cands[idx], 6);
                    if (esp_a2d_source_connect(s_peer_bda) == ESP_OK) {
                        s_connecting = true;
                        s_autoconn_active = true;
                        s_autoconn_start_us = now;
                        s_autoconn_idx = (idx + 1) % n;
                        ESP_LOGI(TAG, "Auto-reconnect attempt sent");
                        break;
                    }
                }
                s_autoconn_idx %= (n > 0 ? n : 1);
            }
        }
    }
}

// ---------------------------------------------------------------- GAP / A2DP 回调
void GapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
    switch (event) {
        case ESP_BT_GAP_DISC_RES_EVT: {
            const uint8_t* bda = param->disc_res.bda;
            char name[kMaxNameLen] = {};
            int rssi = -127;
            uint32_t cod = 0;
            uint8_t* eir = nullptr;
            for (int i = 0; i < param->disc_res.num_prop; ++i) {
                const esp_bt_gap_dev_prop_t* p = &param->disc_res.prop[i];
                switch (p->type) {
                    case ESP_BT_GAP_DEV_PROP_EIR:
                        eir = reinterpret_cast<uint8_t*>(p->val);
                        break;
                    case ESP_BT_GAP_DEV_PROP_COD:
                        if (p->len >= 4 && p->val) {
                            memcpy(&cod, p->val, 4);
                        }
                        break;
                    case ESP_BT_GAP_DEV_PROP_RSSI:
                        if (p->len >= 1 && p->val) {
                            rssi = *reinterpret_cast<const int8_t*>(p->val);
                        }
                        break;
                    case ESP_BT_GAP_DEV_PROP_BDNAME:
                        if (p->len > 0 && p->val) {
                            int n = p->len;
                            if (n > kMaxNameLen - 1) n = kMaxNameLen - 1;
                            memcpy(name, p->val, static_cast<size_t>(n));
                            name[n] = '\0';
                        }
                        break;
                    default:
                        break;
                }
            }
            if (eir) {
                uint8_t len = 0;
                uint8_t* p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
                if (!p) {
                    p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
                }
                if (p && len > 0) {
                    int n = len > kMaxNameLen - 1 ? kMaxNameLen - 1 : len;
                    memcpy(name, p, static_cast<size_t>(n));
                    name[n] = '\0';
                }
            }
            RecordDevice(bda, name, rssi, cod);
            break;
        }
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT: {
            const bool scanning = (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED);
            s_disc_running = scanning;
            {
                std::lock_guard<std::mutex> lock(s_info_mutex);
                s_info.scanning = scanning;
            }
            ESP_LOGI(TAG, "Discovery %s", scanning ? "started" : "stopped");
            // 扫描真正停下来了，把之前被搁置的连接请求补上（BTC 上下文，经队列转 worker）
            if (!scanning && s_pending_connect) {
                s_pending_connect = false;
                PostEvent(EV_CONNECT, 0, 0, s_pending_bda);
            }
            break;
        }
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            ESP_LOGI(TAG, "Auth cmpl: stat=%d name=%s", param->auth_cmpl.stat,
                     reinterpret_cast<const char*>(param->auth_cmpl.device_name));
            // 配对完成即持久化设备名（断电/重启后网页仍显示、已配对列表不再显示"未知设备"）
            if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS &&
                param->auth_cmpl.device_name[0]) {
                RememberPeerName(param->auth_cmpl.bda,
                                 reinterpret_cast<const char*>(param->auth_cmpl.device_name));
            }
            break;
        case ESP_BT_GAP_PIN_REQ_EVT: {
            esp_bt_pin_code_t pin = {0};
            if (param->pin_req.min_16_digit) {
                esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin);
            } else {
                pin[0] = '0'; pin[1] = '0'; pin[2] = '0'; pin[3] = '0';
                esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
            }
            ESP_LOGI(TAG, "Legacy PIN reply sent");
            break;
        }
        case ESP_BT_GAP_CFM_REQ_EVT:
            esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
            ESP_LOGI(TAG, "SSP confirm accepted (%06lu)",
                     (unsigned long)param->cfm_req.num_val);
            break;
        case ESP_BT_GAP_KEY_NOTIF_EVT:
            ESP_LOGI(TAG, "SSP passkey: %06lu", (unsigned long)param->key_notif.passkey);
            break;
        case ESP_BT_GAP_KEY_REQ_EVT:
            ESP_LOGW(TAG, "SSP passkey requested but not supported");
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                char mac[18];
                BdaToStr(param->read_rmt_name.bda, mac);
                const char* rname =
                    reinterpret_cast<const char*>(param->read_rmt_name.rmt_name);
                RememberPeerName(param->read_rmt_name.bda, rname);
                std::lock_guard<std::mutex> lock(s_info_mutex);
                if (strcmp(mac, s_info.peer_mac) == 0) {
                    size_t n = strnlen(rname, sizeof(s_info.peer_name) - 1);
                    memcpy(s_info.peer_name, rname, n);
                    s_info.peer_name[n] = '\0';
                }
            }
            break;
        }
        case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
            ESP_LOGI(TAG, "Remove bond: stat=%d", param->remove_bond_dev_cmpl.status);
            break;
        default:
            break;
    }
}

void A2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
    switch (event) {
        case ESP_A2D_PROF_STATE_EVT: {
            uint8_t arg = (param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) ? 1 : 2;
            PostEvent(EV_PROF_STATE, arg);
            break;
        }
        case ESP_A2D_CONNECTION_STATE_EVT:
            PostEvent(EV_CONN_STATE, static_cast<uint8_t>(param->conn_stat.state), 0,
                      param->conn_stat.remote_bda);
            break;
        case ESP_A2D_AUDIO_STATE_EVT:
            PostEvent(EV_AUDIO_STATE, static_cast<uint8_t>(param->audio_stat.state));
            break;
        case ESP_A2D_MEDIA_CTRL_ACK_EVT:
            PostEvent(EV_MEDIA_ACK, static_cast<uint8_t>(param->media_ctrl_stat.cmd),
                      static_cast<uint8_t>(param->media_ctrl_stat.status));
            break;
        case ESP_A2D_AUDIO_CFG_EVT: {
            const esp_a2d_mcc_t mcc = param->audio_cfg.mcc;
            if (mcc.type == ESP_A2D_MCT_SBC) {
                esp_a2d_cie_sbc_t sbc = mcc.cie.sbc_info;
                int rate = 44100;
                if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_48K) rate = 48000;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_44K) rate = 44100;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_32K) rate = 32000;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_16K) rate = 16000;
                int ch = (sbc.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
                s_sink_rate.store(rate);
                s_sink_ch.store(ch);
                ESP_LOGI(TAG, "A2DP audio cfg: SBC %d Hz %d ch", rate, ch);
            }
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------- 各命令处理（worker 上下文）
void HandleScanStart() {
    if (!s_stack_inited || s_role_state != RS_READY || s_cur_role != ROLE_SOURCE) return;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        if (s_info.scanning) return;
    }
    // 扫描开始后 45s 内不自动回连：paging 与 inquiry 抢基带会让扫描几乎搜不到设备
    s_scan_pause_us = esp_timer_get_time() + 45000000LL;
    ClearDevices();
    esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 12, 0);
    if (err == ESP_OK) s_disc_running = true;
    ESP_LOGI(TAG, "Start discovery: %s", esp_err_to_name(err));
}

void HandleConnect(const uint8_t* bda) {
    if (s_role_state != RS_READY || s_cur_role != ROLE_SOURCE) return;
    if (s_connected) return;
    if (s_connecting) {
        if (!s_autoconn_active) return;   // 用户自己发起的连接在进行中，不重复下发
        // 自动回连占着连接通道：取消它，把用户的手动连接排队，
        // 等 A2DP DISCONNECTED 回调后自动补发（之前这里是直接丢弃，用户要点好几次）
        memcpy(s_pending_bda, bda, 6);
        s_pending_connect = true;
        esp_a2d_source_disconnect(s_peer_bda);
        ESP_LOGI(TAG, "Manual connect queued, auto-reconnect preempted");
        return;
    }
    // inquiry 没真正停下来就 esp_a2d_source_connect 会内部失败（cancel 是异步的），
    // 之前点一下没反应、要多点几次就是这个原因。先记下目标，等 DISC stopped 事件再连。
    if (s_disc_running) {
        memcpy(s_pending_bda, bda, 6);
        s_pending_connect = true;
        esp_bt_gap_cancel_discovery();
        ESP_LOGI(TAG, "Connect deferred until discovery stops");
        return;
    }
    memcpy(s_peer_bda, bda, 6);
    esp_err_t err = ESP_FAIL;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        err = esp_a2d_source_connect(s_peer_bda);
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "A2DP source connect attempt %d: %s", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (err == ESP_OK) {
        s_connecting = true;
        ESP_LOGI(TAG, "A2DP source connect sent");
    } else {
        SetError("a2dp connect failed");
    }
}

void HandleDisconnect() {
    if (!s_connected) return;
    // 记录手动断开：该设备 5 分钟内不自动回连（用户可能想拿到别处用）
    memcpy(s_manual_disc_bda, s_peer_bda, 6);
    s_manual_disc_us = esp_timer_get_time();
    DisconnectPeer();
}

void BtWorkerTask(void*) {
    BtEvent ev;
    while (true) {
        if (xQueueReceive(s_queue, &ev, portMAX_DELAY) != pdTRUE) continue;
        switch (ev.type) {
            case EV_SET_MODE:
                WorkerApplyMode();
                break;
            case EV_SCAN_START:
                HandleScanStart();
                break;
            case EV_SCAN_STOP:
                if (s_stack_inited) esp_bt_gap_cancel_discovery();
                break;
            case EV_CONNECT:
                HandleConnect(ev.bda);
                break;
            case EV_DISCONNECT:
                HandleDisconnect();
                break;
            case EV_REMOVE_BOND:
                if (s_stack_inited) {
                    esp_bt_gap_remove_bond_device(ev.bda);
                    // 同步清掉 NVS 里保存的名字（取消配对后不再出现在记忆里）
                    {
                        std::lock_guard<std::mutex> lock(s_dev_mutex);
                        for (int i = 0; i < s_saved_count; ++i) {
                            if (memcmp(s_saved_names[i].bda, ev.bda, 6) == 0) {
                                if (i < s_saved_count - 1) {
                                    memmove(&s_saved_names[i], &s_saved_names[i + 1],
                                            sizeof(SavedName) * (s_saved_count - 1 - i));
                                }
                                --s_saved_count;
                                break;
                            }
                        }
                        SaveSavedNamesLocked();
                    }
                }
                break;
            case EV_PROF_STATE:
                HandleProfState(ev.arg);
                break;
            case EV_CONN_STATE:
                HandleConnState(ev.arg, ev.bda);
                break;
            case EV_AUDIO_STATE:
                HandleAudioState(ev.arg);
                break;
            case EV_MEDIA_ACK:
                HandleMediaAck(ev.arg, ev.arg2);
                break;
            case EV_HEARTBEAT:
                HandleHeartbeat();
                break;
            default:
                break;
        }
    }
}

// ---------------------------------------------------------------- JSON 输出
int BuildStatusJson(char* buf, int cap) {
    if (!buf || cap <= 0) return -1;
    SharedInfo snap;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snap = s_info;
    }
    JBuf j{buf, cap, 0};
    j.add("{\"mode\":");
    j.addf("%d", snap.mode);
    j.addf(",\"stack\":%d,\"ready\":%d,\"connected\":%d,\"audio\":%d,\"scanning\":%d",
           snap.stack_ok ? 1 : 0, snap.profile_ready ? 1 : 0, snap.connected ? 1 : 0,
           snap.audio_started ? 1 : 0, snap.scanning ? 1 : 0);
    j.add(",\"peer_mac\":");
    j.addStr(snap.peer_mac);
    j.add(",\"peer_name\":");
    j.addStr(snap.peer_name);
    j.add(",\"local_name\":");
    j.addStr(snap.local_name);
    j.add(",\"error\":");
    j.addStr(snap.last_error);
    j.addf(",\"tx_gain\":%d,\"avrc_vol\":%d",
           s_tx_gain.load(std::memory_order_relaxed), s_avrc_vol.load(std::memory_order_relaxed));
    j.add("}");
    return j.n;
}

int BuildDevicesJson(char* buf, int cap) {
    if (!buf || cap <= 0) return -1;
    bool stack_ok = false;
    bool scanning = false;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        stack_ok = s_info.stack_ok;
        scanning = s_info.scanning;
    }
    JBuf j{buf, cap, 0};
    j.add("{\"scanning\":");
    j.addf("%d", scanning ? 1 : 0);
    j.add(",\"devices\":[");
    {
        std::lock_guard<std::mutex> lock(s_dev_mutex);
        for (int i = 0; i < s_device_count; ++i) {
            if (i) j.add(",");
            char mac[18];
            BdaToStr(s_devices[i].bda, mac);
            j.add("{\"mac\":");
            j.addStr(mac);
            j.add(",\"name\":");
            j.addStr(s_devices[i].name);
            j.addf(",\"rssi\":%d,\"audio\":%d}", static_cast<int>(s_devices[i].rssi),
                   s_devices[i].audio ? 1 : 0);
        }
    }
    j.add("],\"bonded\":[");
    {
        // 已配对列表 = 协议栈配对表（栈已启时）∪ NVS 记忆设备；
        // 名字优先扫描缓存，其次 NVS 持久化（重启后扫描列表为空也能显示名字）
        uint8_t seen[16][6];
        int nseen = 0;
        bool first = true;
        auto emit = [&](const uint8_t* bda, const char* fallback_name) -> bool {
            bool dup = false;
            for (int i = 0; i < nseen; ++i) {
                if (!memcmp(seen[i], bda, 6)) { dup = true; break; }
            }
            if (dup) return false;
            if (nseen < 16) memcpy(seen[nseen++], bda, 6);
            char nm[kMaxNameLen] = {};
            if (!LookupDeviceName(bda, nm, sizeof(nm)) &&
                fallback_name && fallback_name[0]) {
                snprintf(nm, sizeof(nm), "%s", fallback_name);
            }
            char mac[18];
            BdaToStr(bda, mac);
            if (!first) j.add(",");
            first = false;
            j.add("{\"mac\":");
            j.addStr(mac);
            j.add(",\"name\":");
            j.addStr(nm);
            j.add("}");
            return true;
        };
        if (stack_ok) {
            esp_bd_addr_t bonds[8];
            int nb = esp_bt_gap_get_bond_device_num();
            if (nb > 8) nb = 8;
            if (nb > 0 && esp_bt_gap_get_bond_device_list(&nb, bonds) == ESP_OK) {
                for (int i = 0; i < nb; ++i) emit(bonds[i], nullptr);
            }
        }
        // NVS 记忆设备：锁内拷出快照再发射（emit 里的查询函数会再加锁）
        {
            uint8_t snap_bda[8][6];
            char snap_name[8][kMaxNameLen];
            int snap_n = 0;
            {
                std::lock_guard<std::mutex> lock(s_dev_mutex);
                snap_n = s_saved_count > 8 ? 8 : s_saved_count;
                for (int i = 0; i < snap_n; ++i) {
                    memcpy(snap_bda[i], s_saved_names[i].bda, 6);
                    snprintf(snap_name[i], sizeof(snap_name[i]), "%s", s_saved_names[i].name);
                }
            }
            for (int i = 0; i < snap_n; ++i) emit(snap_bda[i], snap_name[i]);
        }
    }
    j.add("]}");
    return j.n;
}

// 导出 Bluedroid bond 密钥（NVS "bt_config.conf" 里每个 MAC section 的 LinkKey 等字段）
int BuildBondKeysJson(char* buf, int cap) {
    if (!buf || cap <= 0) return -1;
    struct BondKey {
        uint8_t bda[6];
        uint8_t link_key[16];
        uint8_t sc;
        int type;
        int pin;
        int cod;
        bool has_cod;
    };
    BondKey keys[16];
    int n = 0;
    // mode=0（蓝牙 idle）时已 esp_bt_mem_release，Bluedroid 未 init，btc_config 内部
    // osi_mutex 尚未创建，直接 btc_config_lock 会 xQueueSemaphoreTake 野指针 LoadProhibited
    // 崩溃；此时无 bond 可读，返回空 keys 即可。
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        btc_config_lock();
        for (const btc_config_section_iter_t* it = btc_config_section_begin();
             it != btc_config_section_end() && n < 16;
             it = btc_config_section_next(it)) {
            const char* sec = btc_config_section_name(it);
            if (!sec || !StrToBda(sec, keys[n].bda)) continue;  // 只处理 MAC section
            size_t len = sizeof(keys[n].link_key);
            int type = 0, pin = 0, cod = 0;
            uint8_t sc = 0;
            size_t sc_len = 1;
            if (!btc_config_get_bin(sec, "LinkKey", keys[n].link_key, &len) || len != 16) continue;
            if (!btc_config_get_int(sec, "LinkKeyType", &type)) continue;
            btc_config_get_int(sec, "PinLength", &pin);
            btc_config_get_bin(sec, "SCSupport", &sc, &sc_len);
            keys[n].has_cod = btc_config_get_int(sec, "DevClass", &cod);
            keys[n].type = type;
            keys[n].pin = pin;
            keys[n].sc = sc;
            keys[n].cod = cod;
            n++;
        }
        btc_config_unlock();
    }
    JBuf j{buf, cap, 0};
    j.add("{\"keys\":[");
    static const char* kH = "0123456789abcdef";
    for (int i = 0; i < n; ++i) {
        if (i) j.add(",");
        char mac[18];
        BdaToStr(keys[i].bda, mac);
        char hex[33];
        for (int b = 0; b < 16; ++b) {
            hex[b * 2] = kH[keys[i].link_key[b] >> 4];
            hex[b * 2 + 1] = kH[keys[i].link_key[b] & 0x0f];
        }
        hex[32] = '\0';
        j.addf("{\"mac\":\"%s\",\"key\":\"%s\",\"type\":%d,\"pin\":%d,\"sc\":\"%02x\"",
               mac, hex, keys[i].type, keys[i].pin, keys[i].sc);
        if (keys[i].has_cod) j.addf(",\"cod\":%d", keys[i].cod);
        j.add("}");
    }
    j.add("]}");
    return j.n;
}

}  // namespace

// ---------------------------------------------------------------- 对外 C 接口（配网组件 weak 调用）
static void ScheduleRestart();

extern "C" int bt_audio_status_json(char* buf, int cap) {
    return BuildStatusJson(buf, cap);
}

extern "C" int bt_audio_devices_json(char* buf, int cap) {
    return BuildDevicesJson(buf, cap);
}

extern "C" int bt_audio_bond_keys_json(char* buf, int cap) {
    return BuildBondKeysJson(buf, cap);
}

// 配置文件导入 [蓝牙] 段：{"mode":0-2,"last_mac":"...","devices":[{"mac","name"}...],
//                          "gain":25-400,"keys":[{"mac","key","type","pin","sc","cod"}...]}
// 只写 NVS（名字/模式/最近设备/增益/配对密钥），不重启——导入流程末尾统一重启后生效。
// keys 写回 Bluedroid bond 存储（bt_config.conf），重启后协议栈自动加载，无需重新配对。
extern "C" int bt_audio_import_config(const char* json) {
    if (!json) return -1;
    cJSON* root = cJSON_Parse(json);
    if (!root) return -1;
    int rc = -1;
    cJSON* mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    if (cJSON_IsNumber(mode) && mode->valueint >= 0 && mode->valueint <= 2) {
        BtModeSave(mode->valueint);
        std::lock_guard<std::mutex> lock(s_info_mutex);
        s_info.mode = mode->valueint;
        rc = 0;
    } else {
        rc = 0;   // 无 mode 字段也允许只导入设备名
    }
    // devices：逐条写入 NVS 记忆（RememberPeerName 同时刷新最近设备）
    cJSON* devices = cJSON_GetObjectItemCaseSensitive(root, "devices");
    if (cJSON_IsArray(devices)) {
        cJSON* d = nullptr;
        cJSON_ArrayForEach(d, devices) {
            cJSON* mac = cJSON_GetObjectItemCaseSensitive(d, "mac");
            cJSON* name = cJSON_GetObjectItemCaseSensitive(d, "name");
            if (!cJSON_IsString(mac) || !mac->valuestring) continue;
            uint8_t bda[6];
            if (!StrToBda(mac->valuestring, bda)) continue;
            RememberPeerName(bda, cJSON_IsString(name) && name->valuestring ? name->valuestring : "");
        }
        rc = 0;
    }
    // last_mac：恢复"最近连接的设备"（放在 devices 之后处理，保证它是显示的那台）
    cJSON* last = cJSON_GetObjectItemCaseSensitive(root, "last_mac");
    if (cJSON_IsString(last) && last->valuestring) {
        uint8_t bda[6];
        if (StrToBda(last->valuestring, bda)) {
            char name[kMaxNameLen] = {};
            LookupDeviceName(bda, name, sizeof(name));
            RememberPeerName(bda, name);
            std::lock_guard<std::mutex> lock(s_info_mutex);
            BdaToStr(bda, s_info.peer_mac);
            snprintf(s_info.peer_name, sizeof(s_info.peer_name), "%s", name);
        }
        rc = 0;
    }
    // gain：蓝牙发射增益（百分比 25~400），只写 NVS
    cJSON* gain = cJSON_GetObjectItemCaseSensitive(root, "gain");
    if (cJSON_IsNumber(gain) && gain->valueint >= 25 && gain->valueint <= 400) {
        s_tx_gain.store(gain->valueint, std::memory_order_relaxed);
        BtGainSave(gain->valueint);
        rc = 0;
    }
    // keys：恢复配对密钥（LinkKey 等）到 Bluedroid bond NVS，导入末尾重启后协议栈自动加载
    // 同上：mode=0 蓝牙 idle 时不可调 btc_config_*（互斥锁未初始化会崩溃），
    // 此时跳过 bond 写回，其余 NVS 字段（模式/设备/增益）照常导入。
    cJSON* keys = cJSON_GetObjectItemCaseSensitive(root, "keys");
    if (cJSON_IsArray(keys) &&
        esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        btc_config_lock();
        cJSON* k = nullptr;
        cJSON_ArrayForEach(k, keys) {
            cJSON* mac = cJSON_GetObjectItemCaseSensitive(k, "mac");
            cJSON* key = cJSON_GetObjectItemCaseSensitive(k, "key");
            cJSON* type = cJSON_GetObjectItemCaseSensitive(k, "type");
            cJSON* pin = cJSON_GetObjectItemCaseSensitive(k, "pin");
            cJSON* sc = cJSON_GetObjectItemCaseSensitive(k, "sc");
            cJSON* cod = cJSON_GetObjectItemCaseSensitive(k, "cod");
            if (!cJSON_IsString(mac) || !mac->valuestring ||
                !cJSON_IsString(key) || !key->valuestring) continue;
            uint8_t bda[6];
            if (!StrToBda(mac->valuestring, bda)) continue;
            uint8_t link_key[16];
            if (HexToBin(key->valuestring, link_key, 16) != 16) continue;
            uint8_t sc_support = 0;
            if (cJSON_IsString(sc) && sc->valuestring) HexToBin(sc->valuestring, &sc_support, 1);
            char sec[18];
            BdaToStr(bda, sec);  // 与 bdaddr_to_string 一致：小写 xx:xx:xx:xx:xx:xx
            btc_config_set_int(sec, "LinkKeyType", cJSON_IsNumber(type) ? type->valueint : 7);
            btc_config_set_int(sec, "PinLength", cJSON_IsNumber(pin) ? pin->valueint : 0);
            btc_config_set_bin(sec, "LinkKey", link_key, sizeof(link_key));
            btc_config_set_bin(sec, "SCSupport", &sc_support, 1);
            if (cJSON_IsNumber(cod)) btc_config_set_int(sec, "DevClass", cod->valueint);
            rc = 0;
        }
        btc_config_flush();
        btc_config_unlock();
    }
    cJSON_Delete(root);
    return rc;
}

extern "C" int bt_audio_set_mode(int mode) {
    if (mode < 0 || mode > 2) return -1;
    if (!s_started.load()) return -1;
    int cur = 0;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        cur = s_info.mode;
        if (cur == mode) return 0;
        s_info.mode = mode;
    }
    BtModeSave(mode);
    // 模式 0 已把蓝牙预留内存归还堆，无法在运行期重新初始化，统一保存后重启生效。
    ESP_LOGW(TAG, "Mode %d -> %d saved, rebooting to apply", cur, mode);
    ScheduleRestart();
    return 0;
}

extern "C" int bt_audio_start_scan(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_SCAN_START);
    return 0;
}

extern "C" int bt_audio_stop_scan(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_SCAN_STOP);
    return 0;
}

extern "C" int bt_audio_connect_mac(const char* mac) {
    if (!s_started.load() || !mac) return -1;
    uint8_t bda[6];
    if (!StrToBda(mac, bda)) return -1;
    PostEvent(EV_CONNECT, 0, 0, bda);
    return 0;
}

extern "C" int bt_audio_disconnect(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_DISCONNECT);
    return 0;
}

// 蓝牙发射增益（百分比 25~400，100=1.0×）。网页滑条与配置文件导入共用，写 NVS 断电不丢。
extern "C" int bt_audio_set_tx_gain(int percent) {
    if (percent < 25 || percent > 400) return -1;
    s_tx_gain.store(percent, std::memory_order_relaxed);
    BtGainSave(percent);
    ESP_LOGI(TAG, "BT tx gain -> %d%% (%.2fx)", percent, percent / 100.0);
    return 0;
}

extern "C" int bt_audio_remove_bond_mac(const char* mac) {
    if (!s_started.load() || !mac) return -1;
    uint8_t bda[6];
    if (!StrToBda(mac, bda)) return -1;
    PostEvent(EV_REMOVE_BOND, 0, 0, bda);
    return 0;
}

// ---------------------------------------------------------------- 启动入口
static void ScheduleRestart() {
    if (s_restart_scheduled.exchange(true)) return;
    esp_timer_handle_t timer = nullptr;
    esp_timer_create_args_t args = {};
    args.callback = [](void*) { esp_restart(); };
    args.arg = nullptr;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "bt_restart";
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 1200 * 1000);
    } else {
        s_restart_scheduled.store(false);
        ESP_LOGE(TAG, "Restart timer create failed");
    }
}

void BtAudioStart() {
    bool expected = false;
    if (!s_started.compare_exchange_strong(expected, true)) return;

    // 从 NVS 恢复已配对设备名与最近连接的设备（网页在蓝牙关闭/未连接时也显示）
    LoadSavedNames();
    s_tx_gain.store(BtGainLoad(), std::memory_order_relaxed);
    int saved = BtModeLoad();
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        s_info.mode = saved;
        if (s_last_mac[0]) {
            snprintf(s_info.peer_mac, sizeof(s_info.peer_mac), "%s", s_last_mac);
            snprintf(s_info.peer_name, sizeof(s_info.peer_name), "%s", s_last_name);
        }
    }

    if (saved == 0) {
        // 默认关闭蓝牙：不初始化协议栈、不建任务，并把蓝牙控制器/协议栈的静态预留内存
        // 归还给内部堆（不释放的话 Wi-Fi + 网络电台会因内部 DRAM 不足起不来或播不动）。
        // 释放不可逆：之后在配网页开启蓝牙会保存模式并重启，重启后按非 0 模式初始化。
        esp_err_t rel = esp_bt_mem_release(ESP_BT_MODE_BTDM);
        ESP_LOGI(TAG, "BtAudio idle (mode=0), BT mem release: %s, free_heap=%u",
                 esp_err_to_name(rel), (unsigned)esp_get_free_heap_size());
        return;
    }

    // 按角色只分配实际用到的音频环形缓冲：发射(mode1)只要 src 环，音箱(mode2)只要 sink 环。
    // 以前两个 8KB 环无条件同时 malloc，白占 8~12KB 内部堆，给电台播放（无 PSRAM）添堵。
    if (saved == 1) {
        // 优先 85 ms，内部堆紧张时逐级回退到 43 ms / 21 ms，保证蓝牙发射至少能起来。
        int cap = kSrcRingSize;
        s_src_ring = static_cast<int16_t*>(malloc(cap * sizeof(int16_t)));
        if (!s_src_ring) {
            cap = kSrcRingSizeMid;
            s_src_ring = static_cast<int16_t*>(malloc(cap * sizeof(int16_t)));
        }
        if (!s_src_ring) {
            cap = kSrcRingSizeMin;
            s_src_ring = static_cast<int16_t*>(malloc(cap * sizeof(int16_t)));
        }
        if (!s_src_ring) {
            ESP_LOGE(TAG, "Src audio ring alloc failed (%d B)", (int)(kSrcRingSizeMin * sizeof(int16_t)));
            s_started.store(false);
            return;
        }
        s_src_ring_cap = cap;
        ESP_LOGI(TAG, "Src audio ring: %d samples (%d ms @48k)", cap, cap * 1000 / 48000);
    } else if (saved == 2) {
        s_sink_ring = static_cast<int16_t*>(malloc(kSinkRingSize * sizeof(int16_t)));
        if (!s_sink_ring) {
            ESP_LOGE(TAG, "Sink audio ring alloc failed (%d B)", (int)(kSinkRingSize * sizeof(int16_t)));
            s_started.store(false);
            return;
        }
    }

    AudioCodec::SetOutputHook(AudioOutputHook);

    s_queue = xQueueCreate(16, sizeof(BtEvent));
    if (!s_queue) {
        ESP_LOGE(TAG, "Event queue create failed");
        return;
    }
    // bt_mgr 栈 4096→3584（只跑事件循环/协议栈回调）；bt_sink 仅音箱模式需要，栈 3072
    xTaskCreate(BtWorkerTask, "bt_mgr", 3584, nullptr, 4, &s_bt_task);
    if (saved == 2) {
        xTaskCreate(SinkOutputTask, "bt_sink", 3072, nullptr, 5, &s_sink_task);
    }

    s_want_mode.store(saved);
    PostEvent(EV_SET_MODE, static_cast<uint8_t>(saved));
    ESP_LOGI(TAG, "BtAudio started (saved mode=%d, free_heap=%u)", saved,
             (unsigned)esp_get_free_heap_size());
}

// ---------------------------------------------------------------- 纯蓝牙模式（mode 2 蓝牙音箱）
int BtAudioSavedMode() {
    return BtModeLoad();
}

void BtAudioRunStandalone() {
    const int role = BtAudioSavedMode();
    ESP_LOGW(TAG,
             "Standalone BT speaker mode %d: WiFi/radio disabled. Hold BOOT 3s to return to WiFi radio mode.",
             role);

    if (g_audio_codec) {
        g_audio_codec->Start();
        g_audio_codec->EnableOutput(true);
    }

    // BOOT 键（GPIO0）：长按 3 秒写回 mode 0 并重启，回到网络电台模式
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);

    int64_t press_us = 0;
    while (true) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
            if (press_us == 0) {
                press_us = esp_timer_get_time();
            } else if (esp_timer_get_time() - press_us >= 3000000) {
                ESP_LOGW(TAG, "BOOT held 3s: bt mode -> 0, reboot to WiFi radio mode");
                BtModeSave(0);
                vTaskDelay(pdMS_TO_TICKS(50));
                esp_restart();
            }
        } else {
            press_us = 0;
        }

        SharedInfo snap;
        {
            std::lock_guard<std::mutex> lock(s_info_mutex);
            snap = s_info;
        }

        std::string line1;
        bool playing = snap.audio_started;
        if (!snap.stack_ok || !snap.profile_ready) {
            line1 = "BT init...";
            playing = false;
        } else if (snap.connected) {
            line1 = snap.peer_name[0] ? snap.peer_name : (snap.peer_mac[0] ? snap.peer_mac : "Connected");
        } else {
            line1 = snap.local_name[0] ? snap.local_name : "ESP32-BT-Radio";
        }

        if (g_oled) {
            int vol = g_audio_codec ? g_audio_codec->output_volume() : 0;
            g_oled->Render(line1.c_str(), "", playing, vol);
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
