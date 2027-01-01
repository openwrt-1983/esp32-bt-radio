#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_littlefs.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_heap_caps.h>

#include "audio/audio_codec.h"
#include "audio/radio_player.h"
#include "display/oled_display.h"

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

// 按键引脚
#define BTN_PREV  GPIO_NUM_15
#define BTN_PLAY  GPIO_NUM_2
#define BTN_NEXT  GPIO_NUM_4

static int current_station = 0;
static bool playing = false;
static int volume = 70;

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

static void wifi_init_sta() {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_config_t wifi_config = {};
    const char* ssid = "YourWiFi";
    const char* pass = "YourPassword";
    strlcpy((char*)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char*)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "WiFi started, connecting to %s...", ssid);
}

static void button_task(void* arg) {
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BTN_PREV) | (1ULL << BTN_PLAY) | (1ULL << BTN_NEXT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    while (true) {
        bool prev_pressed = gpio_get_level(BTN_PREV) == 0;
        bool play_pressed = gpio_get_level(BTN_PLAY) == 0;
        bool next_pressed = gpio_get_level(BTN_NEXT) == 0;

        if (prev_pressed) {
            current_station = (current_station - 1 + NUM_STATIONS) % NUM_STATIONS;
            ESP_LOGI(TAG, "Prev: %s", STATIONS[current_station].name);
            RadioPlayer::GetInstance().Play(STATIONS[current_station].name, STATIONS[current_station].url);
            g_oled->Render(STATIONS[current_station].name, "", true, volume);
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (next_pressed) {
            current_station = (current_station + 1) % NUM_STATIONS;
            ESP_LOGI(TAG, "Next: %s", STATIONS[current_station].name);
            RadioPlayer::GetInstance().Play(STATIONS[current_station].name, STATIONS[current_station].url);
            g_oled->Render(STATIONS[current_station].name, "", true, volume);
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (play_pressed) {
            if (playing) {
                RadioPlayer::GetInstance().Pause();
                playing = false;
                g_oled->Render(STATIONS[current_station].name, "", false, volume);
                ESP_LOGI(TAG, "Paused");
            } else {
                RadioPlayer::GetInstance().Resume();
                playing = true;
                g_oled->Render(STATIONS[current_station].name, "", true, volume);
                ESP_LOGI(TAG, "Resumed");
            }
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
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

    // 网络
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_sta();

    // AudioCodec
    static WroomAudioCodec codec;
    g_audio_codec = &codec;
    codec.Start();
    ESP_LOGI(TAG, "AudioCodec started, free heap: %u", (unsigned)esp_get_free_heap_size());

    // 按键
    xTaskCreate(button_task, "button", 4096, nullptr, 3, nullptr);

    // 默认电台
    ESP_LOGI(TAG, "Playing: %s", STATIONS[0].name);
    RadioPlayer::GetInstance().Play(STATIONS[0].name, STATIONS[0].url);
    playing = true;
    g_oled->Render(STATIONS[0].name, "", true, volume);

    // 主循环
    while (true) {
        ESP_LOGI(TAG, "alive, free heap: %u, largest: %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
