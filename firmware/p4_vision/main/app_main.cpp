#include <cstdint>
#include <span>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "core/eye_engine.hpp"
#include "core/vision_coordinator.hpp"
#include "display_st7789.hpp"
#include "servo_sg90.hpp"
#include "vision_link.hpp"

namespace {
constexpr const char *kTag = "cp_p4_vis";
constexpr uint32_t kEyeFramePeriodMs = 30u; // ~33 FPS target

cp::vision::EyeEngine g_eyes;
cp::vision::VisionCoordinator g_coord;
cp::vision::DisplaySt7789 g_disp;
cp::vision::ServoSg90 g_servo;
cp::vision::VisionLink g_link;
SemaphoreHandle_t g_mutex = nullptr;
uint16_t *g_fb = nullptr;
} // namespace

extern "C" void app_main(void) {
    ESP_LOGI(kTag, "CyberPet ESP32-P4 #1 Vision & Eyes (Stage 4, C++20) booting...");

    g_mutex = xSemaphoreCreateMutex();
    g_coord.reset();

    // Allocate 320x170 RGB565 framebuffer (108.8 KB) in DMA-capable internal RAM if possible.
    g_fb = static_cast<uint16_t *>(heap_caps_malloc(cp::vision::EyeEngine::kFrameBytes,
                                                    MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (g_fb == nullptr) {
        g_fb = static_cast<uint16_t *>(heap_caps_malloc(cp::vision::EyeEngine::kFrameBytes,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (g_fb == nullptr) {
        ESP_LOGE(kTag, "Failed to allocate %u B framebuffer",
                 static_cast<unsigned>(cp::vision::EyeEngine::kFrameBytes));
        return;
    }

    cp::vision::DisplayPins dpins{};
    dpins.mosi = CONFIG_CP_DISP_MOSI_GPIO;
    dpins.sclk = CONFIG_CP_DISP_SCLK_GPIO;
    dpins.cs = CONFIG_CP_DISP_CS_GPIO;
    dpins.dc = CONFIG_CP_DISP_DC_GPIO;
    dpins.rst = CONFIG_CP_DISP_RST_GPIO;
    dpins.bl = CONFIG_CP_DISP_BL_GPIO;

    const bool disp_ok = (g_disp.init(dpins) == ESP_OK);
    (void)g_servo.init(CONFIG_CP_SERVO_CAM_GPIO);
    (void)g_link.init(CONFIG_CP_VOICE_UART_TX_GPIO, CONFIG_CP_VOICE_UART_RX_GPIO);

    uint32_t frames = 0u;
    int64_t render_sum_us = 0;
    int64_t last_report_ms = esp_timer_get_time() / 1000LL;

    for (;;) {
        const int64_t t0_us = esp_timer_get_time();
        const auto now_ms = static_cast<uint32_t>(t0_us / 1000LL);

        g_link.poll_rx(g_coord, g_mutex);

        xSemaphoreTake(g_mutex, portMAX_DELAY);
        const auto mood = g_coord.mood();
        const uint8_t r = g_coord.eye_r();
        const uint8_t g = g_coord.eye_g();
        const uint8_t b = g_coord.eye_b();
        const float gx = g_coord.gaze_x();
        const float gy = g_coord.gaze_y();
        const float servo_deg = g_coord.servo_angle_deg();
        xSemaphoreGive(g_mutex);

        g_servo.set_angle_deg(servo_deg);
        g_eyes.update(now_ms, mood, r, g, b, gx, gy);
        g_eyes.render({g_fb, static_cast<std::size_t>(cp::vision::EyeEngine::kWidth * cp::vision::EyeEngine::kHeight)});
        if (disp_ok) {
            g_disp.flush({g_fb, static_cast<std::size_t>(cp::vision::EyeEngine::kWidth * cp::vision::EyeEngine::kHeight)});
        }

        render_sum_us += (esp_timer_get_time() - t0_us);
        ++frames;

        const int64_t now_report_ms = esp_timer_get_time() / 1000LL;
        if (now_report_ms - last_report_ms >= 5000LL) {
            const uint32_t avg_us = static_cast<uint32_t>(render_sum_us / frames);
            ESP_LOGI(kTag, "Eyes perf: %u frames / 5s, avg frame=%u us, free_sram=%u KB",
                     static_cast<unsigned>(frames),
                     static_cast<unsigned>(avg_us),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u));
            frames = 0u;
            render_sum_us = 0;
            last_report_ms = now_report_ms;
        }

        vTaskDelay(pdMS_TO_TICKS(kEyeFramePeriodMs));
    }
}
