#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include <cstdint>
#include <cstring>
#include <driver/i2c_master.h>

// SSD1306 128x32 OLED 轻量直写驱动（I2C，无 LVGL）
// 引脚：SDA=GPIO13, SCL=GPIO14, 地址 0x3C
class OledDisplay {
public:
    OledDisplay();
    bool Init();
    void Render(const char* line1, const char* line2, bool playing, int volume);
    void Clear();

private:
    void WriteCmd(uint8_t cmd);
    void WriteData(const uint8_t* data, size_t len);
    void Flush();
    void DrawChar(int x, int y, char ch, bool invert);
    void DrawString(int x, int y, const char* s, bool invert);

    uint8_t buffer_[128 * 32 / 8];  // 512 bytes
    bool initialized_ = false;
    i2c_master_dev_handle_t i2c_dev_ = nullptr;
};

#endif
