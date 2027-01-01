#include "audio_codec.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <driver/i2s_common.h>
#include <nvs_flash.h>
#include <nvs.h>

#define TAG "AudioCodec"

// ESP32-WROOM-32U I2S 引脚（MAX98357A 功放）
#define I2S_BCLK  GPIO_NUM_26
#define I2S_LRC   GPIO_NUM_27
#define I2S_DOUT  GPIO_NUM_25

AudioCodec::AudioCodec() {
}

AudioCodec::~AudioCodec() {
    if (tx_handle_) {
        i2s_del_channel(tx_handle_);
        tx_handle_ = nullptr;
    }
}

void AudioCodec::Start() {
    // RadioPlayer::Run() 每次 Play 都会调用 Start()，main 启动时也已调过一次；
    // I2S 通道只允许创建一个，重复 i2s_new_channel 会占不到通道直接 abort，
    // 必须幂等。
    if (tx_handle_) {
        // 上一首结束 EnableOutput(false) 会 disable 通道，Start 再进来必须重新
        // enable，否则 i2s_channel_write(portMAX_DELAY) 永久阻塞（无声+解码卡死）。
        // 仅在未使能时调用，避免通道已 RUNNING 时重复 enable 打 IDF error 日志。
        if (!output_enabled_) {
            i2s_channel_enable(tx_handle_);
            output_enabled_ = true;
        }
        return;
    }

    nvs_handle_t nvs;
    if (nvs_open("storage", NVS_READONLY, &nvs) == ESP_OK) {
        int32_t vol = 0;
        if (nvs_get_i32(nvs, "vol", &vol) == ESP_OK && vol >= 0 && vol <= 100) {
            output_volume_ = vol;
        }
        nvs_close(nvs);
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT(0), I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, nullptr));

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(static_cast<uint32_t>(output_sample_rate_)),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK,
            .ws = I2S_LRC,
            .dout = I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {},
        },
    };
    // 单声道槽 + BOTH 掩码：同一采样复制到左右两个时槽，MAX98357A 输出正常电平。
    // 之前立体声槽 + 电台单声道数据 → 被按一半速度播放 = 音调变低的"变声器"效果
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));

    // 【无声根治】IDF 5.x 新 I2S 驱动 init 后通道是 READY 态，必须 enable 才启动
    // DMA；binary 信号量也只在 enable 时 give。漏了这步 i2s_channel_write
    // (portMAX_DELAY) 会永久阻塞 → 解码生产者卡死（日志只有一条 AAC decode ok、
    // 再不拉新分片）、扬声器彻底无声。参考工程 no_audio_codec.cc EnableOutput
    // 同款做法（ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_))）。
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));

    output_enabled_ = true;
    ESP_LOGI(TAG, "Audio codec started: %dHz stereo, vol=%d%%",
             output_sample_rate_, output_volume_);
}

void AudioCodec::OutputData(std::vector<int16_t>& data) {
    // 先走旁路钩子（蓝牙发射取流 / 蓝牙音箱屏蔽本地输出），再做音量缩放与 I2S 写入
    if (output_hook_) {
        if (!output_hook_(data.data(), static_cast<int>(data.size()))) return;
    }
    if (!tx_handle_ || !output_enabled_) return;

    std::lock_guard<std::mutex> lock(write_mutex_);
    if (output_volume_ != 100) {
        float scale = output_volume_ / 100.0f;
        for (auto& s : data) {
            s = (int16_t)(s * scale);
        }
    }
    Write(data.data(), data.size());
}

void AudioCodec::SetOutputVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    output_volume_ = volume;
    ESP_LOGI(TAG, "Set output volume to %d", output_volume_);

    nvs_handle_t nvs;
    if (nvs_open("storage", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_i32(nvs, "vol", output_volume_);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void AudioCodec::SetOutputVolumeLive(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    output_volume_ = volume;
}

void AudioCodec::EnableOutput(bool enable) {
    if (enable == output_enabled_) return;
    // 对齐参考工程 no_audio_codec.cc：enable/disable 也要启停 I2S DMA，
    // 只翻标志位的话 disable 后再 enable，通道仍是 READY 态，write 永久阻塞无声
    if (tx_handle_) {
        std::lock_guard<std::mutex> lock(write_mutex_);
        if (enable) {
            if (i2s_channel_enable(tx_handle_) != ESP_OK) {
                ESP_LOGW(TAG, "i2s_channel_enable failed (already running?)");
            }
        } else {
            if (i2s_channel_disable(tx_handle_) != ESP_OK) {
                ESP_LOGW(TAG, "i2s_channel_disable failed (not enabled?)");
            }
        }
    }
    output_enabled_ = enable;
    ESP_LOGI(TAG, "Set output enable to %s", enable ? "true" : "false");
}
