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

protected:
    i2s_chan_handle_t tx_handle_ = nullptr;

    bool output_enabled_ = false;
    int output_sample_rate_ = 48000;
    int output_channels_ = 2;
    int output_volume_ = 70;

    std::mutex write_mutex_;
    virtual int Write(const int16_t* data, int samples) = 0;
};

#endif // _AUDIO_CODEC_H
