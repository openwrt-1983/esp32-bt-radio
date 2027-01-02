#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_littlefs.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <atomic>

#include "audio/audio_codec.h"
#include "audio/radio_player.h"
#include "audio/m3u8_player.h"
#include "audio/bt_audio_manager.h"
#include "display/oled_display.h"
#include "wifi_setup.h"
#include "wifi_configuration_ap.h"
#include "wifi_manager.h"
#include <cstdio>
#include <string>

#define TAG "main"

// 全局 AudioCodec 实例
AudioCodec* g_audio_codec = nullptr;
OledDisplay* g_oled = nullptr;

// 电台列表
struct Station { const char* name; const char* url; };
static const Station STATIONS[] = {
    {"CNR-1",   "http://ngcdn001.cnr.cn/live/gslzxqy/index.m3u8"},
    {"CNR-2",   "http://ngcdn001.cnr.cn/live/gszs/index.m3u8"},
    {"Hit FM",  "http://mp3.longxiaohui.net/gb/hitfm"},
    {"CRI",     "http://mp3.longxiaohui.net/gb/crifm"},
};
static constexpr int NUM_STATIONS = sizeof(STATIONS) / sizeof(STATIONS[0]);

// 按键引脚（3 个轻触按键模拟旋转编码器：逆时针 / 点击 / 顺时针）
// GPIO2 是板载蓝灯（低电平点亮，PWM 调光），因此按键全部避开 GPIO2。
// GPIO15 = 逆时针旋转（上一台）；GPIO4 = 点击（播放/暂停）；GPIO16 = 顺时针旋转（下一台）。
#define BTN_PREV  GPIO_NUM_15   // 逆时针旋转 -> 上一台
#define BTN_PLAY  GPIO_NUM_4    // 点击 -> 播放/暂停
#define BTN_NEXT  GPIO_NUM_16   // 顺时针旋转 -> 下一台
#define LED_GPIO  GPIO_NUM_2

static int current_station = 0;
static std::atomic<bool> playing{false};
static int volume = 70;

// ---------------- OLED 息屏：无操作超过设定分钟自动关屏，按键/网页操作唤醒 ----------------
static int s_screen_off_min = 5;            // NVS ui/screen_off，1..30 分钟
static std::atomic<bool> s_screen_on{true};
static TickType_t s_last_activity_tick = 0;

static void ui_touch() {
    s_last_activity_tick = xTaskGetTickCount();
    if (!s_screen_on) {
        s_screen_on = true;
        if (g_oled) g_oled->SetPower(true);
    }
}

static void ui_render(const char* line1, const char* line2, bool is_playing, int vol) {
    ui_touch();
    if (g_oled) g_oled->Render(line1, line2, is_playing, vol);
}

// WROOM-32U AudioCodec 实现（只有输出，无麦克风）
class WroomAudioCodec : public AudioCodec {
protected:
    int Write(const int16_t* data, int samples) override {
        size_t bytes = samples * sizeof(int16_t);
        size_t written = 0;
        i2s_channel_write(tx_handle_, data, bytes, &written, portMAX_DELAY);
        return written / sizeof(int16_t);
    }
public:
    WroomAudioCodec() : AudioCodec() {}
};

static void button_task(void* arg) {
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BTN_PREV) | (1ULL << BTN_PLAY) | (1ULL << BTN_NEXT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    // 只在“松开→按下”的边沿动作一次，避免按键一直低电平时反复触发
    bool prev_down = false, play_down = false, next_down = false;
    bool prev_l = false, play_l = false, next_l = false;
    while (true) {
        bool prev_r = gpio_get_level(BTN_PREV) == 0;
        bool play_r = gpio_get_level(BTN_PLAY) == 0;
        bool next_r = gpio_get_level(BTN_NEXT) == 0;
        // 连续两次采样一致才算有效（50ms 消抖）
        bool prev_pressed = prev_r && prev_l;
        bool play_pressed = play_r && play_l;
        bool next_pressed = next_r && next_l;
        prev_l = prev_r; play_l = play_r; next_l = next_r;

        bool prev_edge = prev_pressed && !prev_down;
        bool play_edge = play_pressed && !play_down;
        bool next_edge = next_pressed && !next_down;
        prev_down = prev_pressed; play_down = play_pressed; next_down = next_pressed;

        // 任意按键（含按住）即视为活动，唤醒息屏并重计时
        if (prev_r || play_r || next_r) ui_touch();

        if (prev_edge) {
            current_station = (current_station - 1 + NUM_STATIONS) % NUM_STATIONS;
            ESP_LOGI(TAG, "Prev: %s", STATIONS[current_station].name);
            RadioPlayer::GetInstance().Play(STATIONS[current_station].name, STATIONS[current_station].url);
            playing = true;
            ui_render(STATIONS[current_station].name, "", true, volume);
        }
        if (next_edge) {
            current_station = (current_station + 1) % NUM_STATIONS;
            ESP_LOGI(TAG, "Next: %s", STATIONS[current_station].name);
            RadioPlayer::GetInstance().Play(STATIONS[current_station].name, STATIONS[current_station].url);
            playing = true;
            ui_render(STATIONS[current_station].name, "", true, volume);
        }
        if (play_edge) {
            if (playing) {
                RadioPlayer::GetInstance().Pause();
                playing = false;
                ui_render(STATIONS[current_station].name, "", false, volume);
                ESP_LOGI(TAG, "Paused");
            } else {
                // 待机态（关掉开机自动播放后）从未起播，须 Play 而非 Resume
                auto& rp = RadioPlayer::GetInstance();
                if (rp.IsPaused()) rp.Resume();
                else rp.Play(STATIONS[current_station].name, STATIONS[current_station].url);
                playing = true;
                ui_render(STATIONS[current_station].name, "", true, volume);
                ESP_LOGI(TAG, "Play/Resume");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

static void on_wifi_connected() {
    // 不自动播放：联网后待机（指示灯 1s/1s），由用户按播放键或网页手动点播
    ESP_LOGI(TAG, "WiFi online (idle, no auto play)");
    current_station = 0;
    playing = false;
    ui_render("Ready", "", false, volume);
}


// ---------------- Web 控制回调（配网页：网络播放 / 调试 / 状态） ----------------
static std::string g_web_name;
static std::string g_web_url;
static int s_brightness = 0xCF;
static int s_flip = 0;

static const char* web_display_name() {
    return g_web_name.empty() ? STATIONS[current_station].name : g_web_name.c_str();
}

static void ui_save_int(const char* key, int v) {
    nvs_handle_t nvs;
    if (nvs_open("ui", NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, key, v);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static int ui_load_int(const char* key, int def) {
    nvs_handle_t nvs;
    int32_t v = def;
    if (nvs_open("ui", NVS_READONLY, &nvs) != ESP_OK) return def;
    if (nvs_get_i32(nvs, key, &v) != ESP_OK) v = def;
    nvs_close(nvs);
    return static_cast<int>(v);
}

// 板载蓝灯（GPIO2，LEDC PWM 调光；默认亮度 30，避免刺眼）
static int s_led_brightness = 30;
static std::atomic<bool> s_led_on{false};   // 当前闪烁相位是否点亮，由 led_task 维护
static constexpr uint32_t kLedDutyMax = (1u << 13) - 1;  // 13-bit 满占空比

// 亮度→占空比：滑块调反修正，v=255 最亮、v=0 完全熄灭。
// 实测本板 GPIO2 LED 在 output_invert=1 下 duty 越小越亮，故反向映射。
static uint32_t led_duty(int v) {
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (255u - static_cast<uint32_t>(v)) * kLedDutyMax / 255;
}

static void led_write(bool on) {
    uint32_t duty = on ? led_duty(s_led_brightness) : led_duty(0);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void led_apply_brightness(int v) {
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    s_led_brightness = v;
    if (s_led_on) led_write(true);  // 亮相位下拖动即时生效，灭相位保持熄灭
}

// 指示灯三态闪烁：
//   未联网           ：亮 3s / 灭 3s（周期 6s）
//   联网、未播放     ：亮 1s / 灭 1s（周期 2s）
//   播放网络电台/网络播放：亮 300ms / 灭 300ms（周期 600ms，更急促）
static void led_task(void* arg) {
    constexpr uint32_t kStepMs = 10;
    int last_mode = -1;
    TickType_t phase_start_tick = 0;   // 当前相位起点（绝对 tick），避免累加步长被抢占漂移
    while (true) {
        bool online = WifiManager::GetInstance().IsConnected();
        // 播放态优先于联网态：网络电台播放中 WiFi 假连接瞬时重连(force_reconnect_if_stalled)
        // 会让 IsConnected() 短暂变 false，若先判 !online 就会从 300ms 档掉到 3s/3s 档。
        int mode = playing ? 2 : (!online ? 0 : 1);
        uint32_t period_ms = (mode == 0) ? 6000 : (mode == 1) ? 2000 : 600;
        uint32_t on_ms     = (mode == 0) ? 3000 : (mode == 1) ? 1000 : 300;
        if (mode != last_mode) {
            phase_start_tick = xTaskGetTickCount();  // 状态切换后从亮相位重新开始
            last_mode = mode;
        }
        uint32_t elapsed_ms = pdTICKS_TO_MS(xTaskGetTickCount() - phase_start_tick);
        bool want_on = (elapsed_ms % period_ms) < on_ms;
        if (want_on != s_led_on) {
            s_led_on = want_on;
            led_write(s_led_on);
        }
        // 息屏超时：无按键/网页操作超过设定分钟则关屏（GDDRAM 保持，唤醒即恢复）
        if (s_screen_on && s_screen_off_min > 0 &&
            (xTaskGetTickCount() - s_last_activity_tick) >=
                pdMS_TO_TICKS((uint32_t)s_screen_off_min * 60 * 1000)) {
            s_screen_on = false;
            if (g_oled) g_oled->SetPower(false);
            ESP_LOGI(TAG, "OLED screen off (%d min idle)", s_screen_off_min);
        }
        vTaskDelay(pdMS_TO_TICKS(kStepMs));
    }
}

static void led_init() {
    ledc_timer_config_t timer = {};
    timer.speed_mode = LEDC_LOW_SPEED_MODE;
    timer.duty_resolution = LEDC_TIMER_13_BIT;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = 4000;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t ch = {};
    ch.gpio_num = LED_GPIO;
    ch.speed_mode = LEDC_LOW_SPEED_MODE;
    ch.channel = LEDC_CHANNEL_0;
    ch.timer_sel = LEDC_TIMER_0;
    ch.duty = 0;
    ch.hpoint = 0;
    ch.sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD;
    ch.flags.output_invert = 1;
    ESP_ERROR_CHECK(ledc_channel_config(&ch));

    s_led_brightness = ui_load_int("led_bright", 30);
    s_last_activity_tick = xTaskGetTickCount();
    led_write(false);   // 初始灭，由 led_task 按网络/播放状态点亮
    // 优先级 22：蓝牙发射/WiFi/拉流满载时不被饿死，保证 300/300ms 亮灭边沿准时
    xTaskCreate(led_task, "led_blink", 2048, nullptr, 22, nullptr);
    ESP_LOGI(TAG, "LED init: GPIO2 PWM brightness=%d (3s/1s/300ms blink)", s_led_brightness);
}

// 首次启动：把内置 4 个电台写进网页电台库（/lfs/radio.json），之后以网页增删改为主
static void seed_radio_json_if_missing() {
    FILE* f = fopen("/lfs/radio.json", "r");
    if (f) { fclose(f); return; }
    f = fopen("/lfs/radio.json", "w");
    if (!f) return;
    fprintf(f, "{\"stations\":[");
    for (int i = 0; i < NUM_STATIONS; i++) {
        fprintf(f, "%s{\"name\":\"%s\",\"url\":\"%s\"}", i ? "," : "", STATIONS[i].name, STATIONS[i].url);
    }
    fprintf(f, "],\"podcasts\":[],\"favs\":[],\"podcast_favs\":[]}");
    fclose(f);
}

static void web_control_init() {
    s_brightness = ui_load_int("bright", 0xCF);
    s_flip = ui_load_int("flip", 0);
    s_screen_off_min = ui_load_int("screen_off", 5);
    if (s_screen_off_min < 1) s_screen_off_min = 1;
    if (s_screen_off_min > 30) s_screen_off_min = 30;
    g_oled->SetContrast(s_brightness);
    g_oled->SetFlip(s_flip);

    // 电台播放/控制
    WifiConfigurationAp::SetRadioPlayCallback([](const std::string& name, const std::string& url) {
        g_web_name = name;
        g_web_url = url;
        ESP_LOGI(TAG, "Web play: %s (%s)", name.c_str(), url.c_str());
        RadioPlayer::GetInstance().Play(name, url);
        playing = true;
        ui_render(name.c_str(), "", true, volume);
    });
    WifiConfigurationAp::SetRadioControlCallback([](const std::string& action) {
        auto& rp = RadioPlayer::GetInstance();
        if (action == "pause") {
            if (playing) {
                rp.Pause();
                playing = false;
                ui_render(web_display_name(), "", false, volume);
            }
        } else if (action == "play") {
            if (!g_web_url.empty()) {
                if (rp.IsPaused()) rp.Resume();
                else rp.Play(g_web_name, g_web_url);
            } else {
                rp.Play(STATIONS[current_station].name, STATIONS[current_station].url);
            }
            playing = true;
            ui_render(web_display_name(), "", true, volume);
        } else if (action == "stop") {
            rp.Stop();
            playing = false;
            g_web_name.clear();
            g_web_url.clear();
            ui_render("Stopped", "", false, volume);
        }
    });

    // 音量
    WifiConfigurationAp::SetVolumeCallbacks(
        [](int v) {
            volume = v;
            if (g_audio_codec) {
                if (WifiConfigurationAp::PersistRequested()) g_audio_codec->SetOutputVolume(v);
                else g_audio_codec->SetOutputVolumeLive(v);
            }
            ui_render(web_display_name(), "", playing, volume);
        },
        []() { return volume; });

    // 屏幕亮度（SSD1306 对比度）/ 屏幕 180° 翻转
    WifiConfigurationAp::SetScreenBrightnessCallbacks(
        [](int v) {
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            s_brightness = v;
            ui_touch();
            if (g_oled) g_oled->SetContrast(v);
            if (WifiConfigurationAp::PersistRequested()) ui_save_int("bright", v);
        },
        []() { return s_brightness; });
    WifiConfigurationAp::SetScreenFlipCallbacks(
        [](int v) {
            s_flip = v ? 1 : 0;
            ui_touch();
            if (g_oled) g_oled->SetFlip(s_flip);
            if (WifiConfigurationAp::PersistRequested()) ui_save_int("flip", s_flip);
        },
        []() { return s_flip; });

    // 息屏时间（1..30 分钟，拖动即时生效并重计时，NVS 保存）
    WifiConfigurationAp::SetScreenOffMinutesCallbacks(
        [](int v) {
            if (v < 1) v = 1;
            if (v > 30) v = 30;
            s_screen_off_min = v;
            ui_touch();
            if (WifiConfigurationAp::PersistRequested()) ui_save_int("screen_off", s_screen_off_min);
        },
        []() { return s_screen_off_min; });

    // 板载 LED 亮度（0..255，默认最亮，拖动即时生效并保存）
    WifiConfigurationAp::SetLedBrightnessCallbacks(
        [](int v) {
            ui_touch();
            led_apply_brightness(v);
            if (WifiConfigurationAp::PersistRequested()) ui_save_int("led_bright", s_led_brightness);
        },
        []() { return s_led_brightness; });

    // 状态页设备状态
    WifiConfigurationAp::SetDeviceStateGetter([]() -> std::string {
        if (!playing) return "idle";
        return RadioPlayer::GetInstance().IsPaused() ? "paused" : "playing";
    });

    WifiConfigurationAp::InitLogCapture();
}

// 打印各任务栈的历史最低余量（high-water mark），用来判断哪些栈给大了。
// 需要 CONFIG_FREERTOS_USE_TRACE_FACILITY=y（uxTaskGetSystemState）。
static void log_task_stack_watermarks(void) {
    static TaskStatus_t tasks[20];
    UBaseType_t n = uxTaskGetSystemState(tasks, 20, nullptr);
    char line[256];
    int off = 0;
    for (UBaseType_t i = 0; i < n && off < (int)sizeof(line) - 32; ++i) {
        off += snprintf(line + off, sizeof(line) - off, "%s=%u ",
                        tasks[i].pcTaskName,
                        (unsigned)(tasks[i].usStackHighWaterMark * sizeof(StackType_t)));
    }
    ESP_LOGI(TAG, "task stack free (B): %s", line);
}

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "=== ESP32-BT-Radio IDF boot ===");

    // NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // LittleFS
    esp_vfs_littlefs_conf_t lfs_conf = {
        .base_path = "/lfs",
        .partition_label = "lfs",
        .partition = nullptr,
        .blockdev = nullptr,
        .format_if_mount_failed = true,
        .read_only = false,
        .dont_mount = false,
        .grow_on_mount = false,
    };
    ret = esp_vfs_littlefs_register(&lfs_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS mount failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "LittleFS mounted");
    }

    // OLED
    static OledDisplay oled;
    g_oled = &oled;
    if (oled.Init()) {
        oled.Render("ESP32-BT-Radio", "booting...", false, 0);
    } else {
        ESP_LOGE(TAG, "OLED init failed");
    }

    // 板载 LED（必须在 web_control_init 注册回调前初始化）
    led_init();

    // AudioCodec（必须在联网回调可能触发前启动）
    static WroomAudioCodec codec;
    g_audio_codec = &codec;
    codec.Start();
    // AudioCodec::Start() 已从 NVS "storage"/"vol" 恢复音量；同步到网页/按键用的
    // 全局变量，避免重启后网页显示 70 而实际播放音量是 NVS 里的值（导入配置文件后
    // 页面音量不对的根因）。
    volume = codec.output_volume();
    ESP_LOGI(TAG, "AudioCodec started, volume=%d, free heap: %u", volume, (unsigned)esp_get_free_heap_size());

    // 【内存】在蓝牙栈启动前把 ~20.7KB 的 Helix AAC 解码器常驻下来。
    // 蓝牙 A2DP 一旦连上会吃掉几十 KB 并把最大连续块压到 7~12KB，之后再开必失败，
    // 表现为「连着蓝牙时网络电台完全没声音（Cannot open Helix AAC decoder）」。
    M3u8Player::PrimeAacDecoder();
    ESP_LOGI(TAG, "AAC decoder primed before BT start, free heap: %u, largest: %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    // 蓝牙（配网页「蓝牙」页切换，保存在 NVS bt/mode）：
    //   mode 0 关闭并归还蓝牙预留内存；mode 1 网络电台→蓝牙耳机。
    BtAudioStart();

    // 网页电台库默认值 + Web 控制回调
    seed_radio_json_if_missing();
    web_control_init();

    // 网络
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_setup_set_connected_cb(on_wifi_connected);
    bool wifi_ok = wifi_setup_connect();

    // 按键
    xTaskCreate(button_task, "button", 4096, nullptr, 3, nullptr);

    if (!wifi_ok) {
        ui_render("Config WiFi", "192.168.4.1", false, 0);
    }

    // 主循环
    uint32_t tick = 0;
    while (true) {
        // min = esp_get_minimum_free_heap_size()，开机以来的历史最低点：
        // 页面上看到的瞬时值常常错过最紧那一刻（浏览器拉页面、蓝牙连接瞬间），
        // 这个低水位才是判断"到底还剩多少"的真实依据。
        ESP_LOGI(TAG, "alive, free heap: %u, largest: %u, min ever: %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT),
                 (unsigned)esp_get_minimum_free_heap_size());
        // 每 60s 打一次各任务栈的历史最低余量（单位：word，×4 = 字节），
        // 用来判断哪些栈是按经验给大了、可以安全收紧 —— 这是内部堆里唯一还没量过的池。
        if (++tick % 6 == 0) log_task_stack_watermarks();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
