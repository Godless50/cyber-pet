/* ESC servo pulse on RMT (see cp_hw.h for why RMT). Called only from the control task. */
#include <stdatomic.h>

#include "cp_hw.h"
#include "driver/rmt_tx.h"
#include "esp_attr.h"
#include "esp_log.h"

#define ESC_RES_HZ 1000000u /* 1 tick = 1 us */
#define ESC_SLOTS 4u        /* payload buffers, one per transaction that may be in flight */
#define ESC_MAX_IN_FLIGHT 3u

static const char *TAG = "esc";

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;
static rmt_symbol_word_t s_sym[ESC_SLOTS];
static uint32_t s_sent;
static atomic_uint s_done;
static uint32_t s_skipped;

static IRAM_ATTR bool on_done(rmt_channel_handle_t chan, const rmt_tx_done_event_data_t *ev, void *ctx)
{
    (void)chan;
    (void)ev;
    (void)ctx;
    atomic_fetch_add(&s_done, 1u);
    return false;
}

esp_err_t cp_esc_init(int gpio)
{
    rmt_tx_channel_config_t cfg = {
        .gpio_num = (gpio_num_t)gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = ESC_RES_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = ESC_SLOTS,
        .intr_priority = 0,
    };
    esp_err_t err = rmt_new_tx_channel(&cfg, &s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_tx_channel: %s", esp_err_to_name(err));
        return err;
    }
    rmt_tx_event_callbacks_t cbs = {.on_trans_done = on_done};
    err = rmt_tx_register_event_callbacks(s_chan, &cbs, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt callbacks: %s", esp_err_to_name(err));
        return err;
    }
    rmt_copy_encoder_config_t ecfg = {};
    err = rmt_new_copy_encoder(&ecfg, &s_enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_copy_encoder: %s", esp_err_to_name(err));
        return err;
    }
    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_enable: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t cp_esc_pulse(uint16_t pulse_us)
{
    if (s_chan == NULL || s_enc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (pulse_us < 1000u) {
        pulse_us = 1000u;
    } else if (pulse_us > 2000u) {
        pulse_us = 2000u;
    }
    uint32_t in_flight = s_sent - atomic_load(&s_done);
    if (in_flight >= ESC_MAX_IN_FLIGHT) {
        s_skipped++;
        return ESP_ERR_TIMEOUT;
    }
    rmt_symbol_word_t *sym = &s_sym[s_sent % ESC_SLOTS];
    sym->level0 = 1;
    sym->duration0 = pulse_us;
    sym->level1 = 0;
    sym->duration1 = 10;
    rmt_transmit_config_t tcfg = {
        .loop_count = 0,
        .flags = {.eot_level = 0, .queue_nonblocking = 1},
    };
    esp_err_t err = rmt_transmit(s_chan, s_enc, sym, sizeof(*sym), &tcfg);
    if (err != ESP_OK) {
        s_skipped++;
        return err;
    }
    s_sent++;
    return ESP_OK;
}

uint32_t cp_esc_skipped(void)
{
    return s_skipped;
}
