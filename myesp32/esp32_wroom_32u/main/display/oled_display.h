#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include <cstdint>
#include <cstring>
#include <mutex>
#include <driver/i2c_master.h>

// SSD1306 128x32 OLED 轻量直写驱动（I2C，无 LVGL）
// 引脚：SDA=GPIO13, SCL=GPIO14, 地址 0x3C
class OledDisplay {
public:
    OledDisplay();
    bool Init();
    void Render(const char* line1, const char* line2, bool playing, int volume);
    void Clear();
    void SetContrast(int value);   // 0..255（SSD1306 0x81）
    void SetFlip(int flip);        // 0=正常 1=旋转180°
    int contrast() const { return contrast_; }
    int flip() const { return flip_ ? 1 : 0; }

private:
    bool WriteRaw(const uint8_t* data, size_t len);
    bool WriteCmd(uint8_t cmd);
    bool WriteData(const uint8_t* data, size_t len);
    void Flush();
    void DrawChar(int x, int y, char ch, bool invert);
    void DrawString(int x, int y, const char* s, bool invert);

    std::mutex mutex_;              // 多任务（按键/网页/蓝牙）会同时调用，保护 buffer_ 与 I2C 总线
    uint8_t buffer_[128 * 32 / 8];  // 512 bytes
    bool initialized_ = false;
    int contrast_ = 0xCF;
    bool flip_ = false;
    i2c_master_dev_handle_t i2c_dev_ = nullptr;
};

#endif
