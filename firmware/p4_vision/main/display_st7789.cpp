#include "display_st7789.hpp"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"

#include "core/eye_engine.hpp"

namespace cp::vision {

namespace {
constexpr const char *kTag = "cp_st7789";
} // namespace

esp_err_t DisplaySt7789::init(const DisplayPins &pins) noexcept {
    if (pins.bl >= 0) {
        gpio_config_t io{};
        io.pin_bit_mask = 1ULL << static_cast<uint32_t>(pins.bl);
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
        gpio_set_level(static_cast<gpio_num_t>(pins.bl), 1);
    }

    spi_bus_config_t buscfg{};
    buscfg.sclk_io_num = pins.sclk;
    buscfg.mosi_io_num = pins.mosi;
    buscfg.miso_io_num = -1;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = static_cast<int>(EyeEngine::kFrameBytes + 64u);

    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "SPI bus init failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_io_handle_t io_handle = nullptr;
    esp_lcd_panel_io_spi_config_t io_cfg{};
    io_cfg.dc_gpio_num = pins.dc;
    io_cfg.cs_gpio_num = pins.cs;
    io_cfg.pclk_hz = 40 * 1000 * 1000; // 40 MHz SPI -> ~18 ms full-frame transfer (~55 FPS ceiling)
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    io_cfg.spi_mode = 0;
    io_cfg.trans_queue_depth = 4;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_cfg, &io_handle));

    esp_lcd_panel_dev_config_t panel_cfg{};
    panel_cfg.reset_gpio_num = pins.rst;
    panel_cfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_cfg.bits_per_pixel = 16;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_cfg, &panel_));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, true, false));
    // Standard 170x320 ST7789 RAM offset (35 px on 240-wide controller)
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, 0, 35));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

    ESP_LOGI(kTag, "ST7789 320x170 ready @ 40 MHz SPI");
    return ESP_OK;
}

void DisplaySt7789::flush(std::span<const uint16_t> fb_rgb565) noexcept {
    if (panel_ != nullptr && fb_rgb565.size() >= static_cast<std::size_t>(EyeEngine::kWidth * EyeEngine::kHeight)) {
        esp_lcd_panel_draw_bitmap(panel_, 0, 0, EyeEngine::kWidth, EyeEngine::kHeight, fb_rgb565.data());
    }
}

} // namespace cp::vision
