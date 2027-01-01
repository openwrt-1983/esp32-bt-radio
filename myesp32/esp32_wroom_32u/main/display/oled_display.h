#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include <cstdint>
#include <cstring>
#include <mutex>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

// SSD1306 128x32 OLED 轻量驱动（I2C，无 LVGL）
// 驱动换成 IDF 官方 esp_lcd 的 SSD1306 面板驱动：与上游 xiaozhi 工程
// 这块板完全相同的代码路径（该路径上屏幕显示正常），整帧一次事务下发。
// 引脚：SDA=GPIO13, SCL=GPIO14, 地址 0x3C
class OledDisplay {
public:
    OledDisplay() {}
    bool Init();
    void Render(const char* line1, const char* line2, bool playing, int volume);
    void Clear();
    void SetContrast(int value);   // 0..255（SSD1306 0x81）
    void SetFlip(int flip);        // 0=正常 1=旋转180°
    void SetPower(bool on);        // 息屏/唤醒（SSD1306 0xAE/0xAF，GDDRAM 内容保持）
    int contrast() const { return contrast_; }
    int flip() const { return flip_ ? 1 : 0; }
    bool power_on() const { return power_on_; }

private:
    void Flush();
    void SendCmd(uint8_t cmd, const uint8_t* param = nullptr, size_t param_len = 0);
    void DrawChar(int x, int y, char ch, bool invert);
    void DrawString(int x, int y, const char* s, bool invert);

    std::mutex mutex_;              // 多任务（按键/网页/蓝牙）会同时调用，保护 buffer_ 与 I2C 总线
    uint8_t buffer_[128 * 32 / 8];  // 512 bytes
    bool initialized_ = false;
    int contrast_ = 0xCF;
    bool flip_ = false;
    bool power_on_ = true;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
};

#endif
