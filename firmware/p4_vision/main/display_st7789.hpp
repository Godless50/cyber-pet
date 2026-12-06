#pragma once

#include <cstdint>
#include <span>

#include "esp_err.h"
#include "esp_lcd_panel_ops.h"

namespace cp::vision {

struct DisplayPins {
    int mosi = 32;
    int sclk = 33;
    int cs = 45;
    int dc = 46;
    int rst = 47;
    int bl = 20;
};

/*
 * SPI ST7789 1.9" 170x320 (landscape 320x170) display driver using ESP-IDF esp_lcd.
 * Framebuffer is allocated in DMA-capable memory (108.8 KB) for tear-free 30+ FPS updates.
 */
class DisplaySt7789 {
public:
    esp_err_t init(const DisplayPins &pins) noexcept;
    void flush(std::span<const uint16_t> fb_rgb565) noexcept;

private:
    esp_lcd_panel_handle_t panel_ = nullptr;
};

} // namespace cp::vision
