#ifndef _AUDIO_CODEC_H
#define _AUDIO_CODEC_H

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <driver/i2s_std.h>
#include <esp_idf_version.h>

#include <vector>
#include <string>
#include <functional>
#include <mutex>

#define AUDIO_CODEC_DMA_DESC_NUM 6
#define AUDIO_CODEC_DMA_FRAME_NUM 240

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define I2S_PORT(port) (port)
#else
#define I2S_PORT(port) static_cast<i2s_port_t>(port)
#endif

class AudioCodec {
public:
    AudioCodec();
    virtual ~AudioCodec();

    void SetOutputVolume(int volume);
    void SetOutputVolumeLive(int volume);
    void EnableOutput(bool enable);

    void OutputData(std::vector<int16_t>& data);
    void Start();

    inline int output_sample_rate() const { return output_sample_rate_; }
    inline int output_channels() const { return output_channels_; }
    inline int output_volume() const { return output_volume_; }
    inline bool output_enabled() const { return output_enabled_; }

    // 输出 PCM 旁路钩子（蓝牙音频用）：写 I2S / 音量缩放之前回调；
    // 返回 false 表示拦下本次本地输出（蓝牙音箱模式播放手机音乐时屏蔽电台声）。
    // 钩子运行在调用 OutputData 的音频线程里，内部不得阻塞。
    using OutputHook = std::function<bool(const int16_t* data, int samples)>;
    static void SetOutputHook(OutputHook hook) { output_hook_ = std::move(hook); }

protected:
    static inline OutputHook output_hook_;
    i2s_chan_handle_t tx_handle_ = nullptr;

    bool output_enabled_ = false;
    int output_sample_rate_ = 48000;
    int output_channels_ = 2;
    int output_volume_ = 70;

    std::mutex write_mutex_;
    virtual int Write(const int16_t* data, int samples) = 0;
};

#endif // _AUDIO_CODEC_H
