#include "wifi_setup.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <string>

#include "wifi_manager.h"
#include "ssid_manager.h"

#define TAG "WiFiSetup"
#define CONNECTED_BIT BIT0

static EventGroupHandle_t s_ev;
static std::function<void()> s_connected_cb;

void wifi_setup_set_connected_cb(std::function<void()> cb) {
    s_connected_cb = std::move(cb);
}

bool wifi_setup_connect() {
    auto& wm = WifiManager::GetInstance();
    WifiManagerConfig cfg;
    cfg.ssid_prefix = "ESP32-BT-Radio";
    cfg.language = "zh-CN";
    cfg.station_hostname = "esp32-bt-radio";
    // 高级选项（屏幕/麦克风/音量等）已裁剪，不设置 advanced_groups

    if (!wm.Initialize(cfg)) {
        ESP_LOGE(TAG, "WifiManager init failed");
        return false;
    }

    s_ev = xEventGroupCreate();
    wm.SetEventCallback([](WifiEvent event, const std::string& data) {
        if (event == WifiEvent::Connected) {
            ESP_LOGI(TAG, "WiFi connected: %s", data.c_str());
            if (s_ev) xEventGroupSetBits(s_ev, CONNECTED_BIT);
            if (s_connected_cb) s_connected_cb();
        } else if (event == WifiEvent::ConfigModeExit) {
            // 网页 /exit 或配网结束：切回 STA 用刚保存的账号重连。
            // 不能在事件回调里直接调 WifiManager（内部持锁），丢给独立任务。
            ESP_LOGI(TAG, "config mode exit, reconnecting station...");
            xTaskCreate([](void*) {
                vTaskDelay(pdMS_TO_TICKS(200));
                WifiManager::GetInstance().StartStation();
                vTaskDelete(nullptr);
            }, "wifi_reconn", 3072, nullptr, 3, nullptr);
        } else if (event == WifiEvent::Disconnected) {
            if (s_ev) xEventGroupClearBits(s_ev, CONNECTED_BIT);
        }
    });

    if (!SsidManager::GetInstance().GetSsidList().empty()) {
        wm.StartStation();
        EventBits_t bits = xEventGroupWaitBits(s_ev, CONNECTED_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000));
        if (bits & CONNECTED_BIT) return true;
        ESP_LOGW(TAG, "STA connect timeout, fallback to config AP");
        wm.StopStation();
    } else {
        ESP_LOGW(TAG, "no saved wifi, starting config AP");
    }

    wm.StartConfigAp();
    return false;
}
