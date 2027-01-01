#include "oled_display.h"
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_ssd1306.h>

#define TAG "OLED"

// I2C 误码统计：烧录后看日志里 OLED 报了多少次传输错误。
// 若错误数持续增长 → I2C 链路误码（硬件：上拉/杜邦线/供电/干扰），
// 若错误数恒为 0 但屏仍雪花 → 另找原因，不用再怀疑接线。
static int s_oled_tx_ok = 0;
static int s_oled_tx_err = 0;

static void OledTxDiag(const char* what, esp_err_t ret) {
    if (ret == ESP_OK) { s_oled_tx_ok++; return; }
    s_oled_tx_err++;
    // 每 10 次错误或前 3 次，打一条带累计数的日志
    if (s_oled_tx_err <= 3 || s_oled_tx_err % 10 == 0)
        ESP_LOGE(TAG, "%s tx FAILED err=%d(ret=0x%x) ok=%d", what, s_oled_tx_err, ret, s_oled_tx_ok);
}

// 每 60 秒报告一次累计统计（无错时也报，证明链路干净）；任务在 Init 成功后创建
static void OledStatsTask(void*) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        ESP_LOGI(TAG, "I2C stats: ok=%d err=%d", s_oled_tx_ok, s_oled_tx_err);
    }
}

#define I2C_SDA  GPIO_NUM_13
#define I2C_SCL  GPIO_NUM_14
#define I2C_ADDR 0x3C

static const uint8_t FONT5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x03,0x00,0x03,0x00},
    {0x14,0x7F,0x14,0x7F,0x14}, {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, {0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02}, {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31}, {0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00}, {0x00,0x08,0x14,0x22,0x00}, {0x00,0x14,0x14,0x14,0x00},
    {0x00,0x22,0x14,0x08,0x00}, {0x02,0x01,0x51,0x09,0x06}, {0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x04,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F}, {0x7F,0x20,0x18,0x20,0x7F}, {0x63,0x14,0x08,0x14,0x63},
    {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40}, {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, {0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x0C,0x52,0x52,0x52,0x3E},
    {0x7C,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00},
    {0x00,0x7F,0x10,0x28,0x44}, {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, {0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C}, {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00}, {0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00}, {0x08,0x04,0x08,0x10,0x08},
};

bool OledDisplay::Init() {
    // I2C 总线：与上游 xiaozhi 工程这块板 InitializeI2c() 完全一致
    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port = I2C_NUM_0;
    bus_cfg.sda_io_num = I2C_SDA;
    bus_cfg.scl_io_num = I2C_SCL;
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.intr_priority = 0;
    bus_cfg.trans_queue_depth = 0;
    bus_cfg.flags.enable_internal_pullup = 1;
    i2c_master_bus_handle_t bus_handle;
    if (i2c_new_master_bus(&bus_cfg, &bus_handle) != ESP_OK) return false;

    // 确认总线上 0x3C 真的在应答（不在 = 接线/地址问题，直接打日志）
    esp_err_t probe = i2c_master_probe(bus_handle, I2C_ADDR, 200);
    ESP_LOGI(TAG, "probe 0x%02X: %s", I2C_ADDR, probe == ESP_OK ? "ACK" : "NO ACK");

    // panel IO：与上游 ehradio-cn 本板 InitializeSsd1306Display() 完全一致（dc_bit_offset=6）。
    // 速率 400kHz：参考工程在同一块板/同引脚/同内部上拉下 400k 显示正常，无需降速。
    esp_lcd_panel_io_i2c_config_t io_cfg = {};
    io_cfg.dev_addr = I2C_ADDR;
    io_cfg.scl_speed_hz = 400 * 1000;
    io_cfg.control_phase_bytes = 1;
    io_cfg.dc_bit_offset = 6;
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    io_cfg.on_color_trans_done = nullptr;
    io_cfg.user_ctx = nullptr;
    io_cfg.flags.dc_low_on_data = 0;
    io_cfg.flags.disable_control_phase = 0;
    if (esp_lcd_new_panel_io_i2c(bus_handle, &io_cfg, &panel_io_) != ESP_OK) {
        i2c_del_master_bus(bus_handle);
        return false;
    }

    // 官方 SSD1306 面板驱动：init 序列、寻址、draw_bitmap 分页下发全部由它负责
    esp_lcd_panel_dev_config_t panel_cfg = {};
    panel_cfg.reset_gpio_num = GPIO_NUM_NC;
    panel_cfg.bits_per_pixel = 1;
    esp_lcd_panel_ssd1306_config_t ssd1306_cfg = { .height = 32, .contrast = 128 };
    panel_cfg.vendor_config = &ssd1306_cfg;
    if (esp_lcd_new_panel_ssd1306(panel_io_, &panel_cfg, &panel_) != ESP_OK) {
        esp_lcd_panel_io_del(panel_io_);
        i2c_del_master_bus(bus_handle);
        panel_io_ = nullptr;
        return false;
    }
    if (esp_lcd_panel_reset(panel_) != ESP_OK ||
        esp_lcd_panel_init(panel_) != ESP_OK) {
        ESP_LOGE(TAG, "SSD1306 panel init failed");
        esp_lcd_panel_del(panel_);
        esp_lcd_panel_io_del(panel_io_);
        i2c_del_master_bus(bus_handle);
        panel_ = nullptr;
        panel_io_ = nullptr;
        return false;
    }

    memset(buffer_, 0, sizeof(buffer_));
    Flush();                                  // 清掉上电随机 GDDRAM 再开显示
    esp_lcd_panel_disp_on_off(panel_, true);
    initialized_ = true;
    SetContrast(contrast_);  // 对比度（走 gamma 映射）
    if (flip_) {
        if (esp_lcd_panel_mirror(panel_, true, true) != ESP_OK) {
            SendCmd(0xA0);
            SendCmd(0xC0);
        }
    }
    ESP_LOGI(TAG, "SSD1306 128x32 init OK (esp_lcd)");
    xTaskCreate(OledStatsTask, "oled_stats", 2048, nullptr, 1, nullptr);
    return true;
}

void OledDisplay::SendCmd(uint8_t cmd, const uint8_t* param, size_t param_len) {
    if (!panel_io_) return;
    OledTxDiag("cmd", esp_lcd_panel_io_tx_param(panel_io_, cmd, param, param_len));
}

void OledDisplay::Flush() {
    if (!panel_) return;
    // 对齐 ehradio-cn（LVGL）：内容不变绝不重写 GDDRAM。
    // SSD1306 是保持型显示，不需要周期性刷新；反复整帧重写（尤其误码触发的
    // 强制重发/失败重试）反而会造成肉眼可见的几~十几 Hz 闪烁。
    static uint8_t last[128 * 32 / 8];
    static bool first_flush = true;
    if (!first_flush && memcmp(last, buffer_, sizeof(buffer_)) == 0) return;
    first_flush = false;

    // 官方驱动按 y 窗口自动换算页区间并逐页下发（带页/列地址命令）
    OledTxDiag("flush", esp_lcd_panel_draw_bitmap(panel_, 0, 0, 128, 32, buffer_));
    memcpy(last, buffer_, sizeof(buffer_));
}

void OledDisplay::DrawChar(int x, int y, char ch, bool invert) {
    if (ch < 0x20 || ch > 0x7E) ch = 0x20;
    const uint8_t* glyph = FONT5x7[ch - 0x20];
    for (int col = 0; col < 5; col++) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < 7; row++) {
            if (bits & (1 << row)) {
                int px = x + col, py = y + row;
                if (px < 128 && py < 32)
                    buffer_[py / 8 * 128 + px] |= (1 << (py % 8));
            }
        }
    }
}

void OledDisplay::DrawString(int x, int y, const char* s, bool invert) {
    for (int i = 0; s[i] && x + (i+1)*6 <= 128; i++)
        DrawChar(x + i * 6, y, s[i], invert);
}

void OledDisplay::Render(const char* line1, const char* line2, bool playing, int volume) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) return;
    memset(buffer_, 0, sizeof(buffer_));
    DrawString(0, 0, line1, true);
    char status[32];
    snprintf(status, sizeof(status), "%s VOL:%d%s%s", playing ? ">" : "||", volume,
             line2 && line2[0] ? " " : "", line2 && line2[0] ? line2 : "");
    DrawString(0, 8, status, true);
    Flush();
}

void OledDisplay::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    memset(buffer_, 0, sizeof(buffer_));
    Flush();
}

void OledDisplay::SetContrast(int value) {
    if (value < 0) value = 0;
    if (value > 255) value = 255;
    std::lock_guard<std::mutex> lock(mutex_);
    contrast_ = value;
    if (!initialized_) return;
    // SSD1306 0x81 对比度在 128x32 小屏高段（约 150~255）肉眼差异极小，
    // 线性直写滑块值会让人觉得「拖了没效果」。对齐 ehradio-cn 做 gamma 3.0
    // 映射：contrast = level³ / 255²，中段变化明显，255 仍最亮、0 仍黑屏。
    uint32_t v = static_cast<uint32_t>(value) * value * value / (255u * 255u);
    uint8_t contrast = static_cast<uint8_t>(v > 255u ? 255u : v);
    SendCmd(0x81, &contrast, 1);
}

void OledDisplay::SetFlip(int flip) {
    flip_ = flip != 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) return;
    // mirror_x = 0xA0/0xA1（列映射），mirror_y = 0xC0/0xC8（COM 扫描方向），同时翻即 180°
    if (esp_lcd_panel_mirror(panel_, flip_, flip_) != ESP_OK) {
        SendCmd(flip_ ? 0xA0 : 0xA1);
        SendCmd(flip_ ? 0xC0 : 0xC8);
    }
}

void OledDisplay::SetPower(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || power_on_ == on) return;
    // SSD1306 display off/on（0xAE/0xAF），关屏仅关闭显示驱动，GDDRAM 内容保持。
    // Render 始终照常更新 GDDRAM（内容不变时 Flush 自动跳过），故唤醒即显示最新画面。
    OledTxDiag("disp_on_off", esp_lcd_panel_disp_on_off(panel_, on));
    power_on_ = on;
}
