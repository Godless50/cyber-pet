#include "cp_control_task.h"

#include <string.h>

#include "cp_config.h"
#include "cp_hw.h"
#include "cp_link.h"
#include "cp_storage.h"
#include "cp_supervisor.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define CONTROL_TASK_STACK 6144
#define CONTROL_TASK_PRIO (configMAX_PRIORITIES - 2)
#define ESC_PERIOD_MS 20u
#define MAX_FRAMES_PER_TICK 16
#define STATS_LOG_PERIOD_MS 60000u

static const char *TAG = "control";

static cp_control_args_t s_args;
static cp_sup_t s_sup; /* large: static, owned by the control task only */

static uint32_t now_ms(void)
{
    return (uint32_t)((uint64_t)esp_timer_get_time() / 1000u);
}

static void send_reply(const cp_reply_t *r, uint8_t link)
{
    uint8_t p[CP_LEN_NACK];
    if (r->kind == CP_REPLY_ACK) {
        cp_ack_t a = {r->type, r->seq};
        cp_ack_encode(&a, p);
        cp_link_send((uint8_t)(1u << link), CP_MSG_ACK, p, CP_LEN_ACK);
    } else if (r->kind == CP_REPLY_NACK) {
        cp_nack_t n = {r->type, r->seq, r->nack_reason};
        cp_nack_encode(&n, p);
        cp_link_send((uint8_t)(1u << link), CP_MSG_NACK, p, CP_LEN_NACK);
    }
}

static void send_info(uint8_t mask)
{
    cp_info_t info = {
        .proto_version = (uint8_t)CP_PROTO_VERSION,
        .fw_major = CP_FW_MAJOR,
        .fw_minor = CP_FW_MINOR,
        .fw_patch = CP_FW_PATCH,
        .git_sha_short = (uint32_t)CP_GIT_SHA,
        .throttle_limit_permille = cp_sup_throttle_limit(&s_sup),
        .reset_reason = cp_sup_reset_reason(&s_sup),
        .board_role = 1,
    };
    uint8_t p[CP_LEN_INFO];
    cp_info_encode(&info, p);
    cp_link_send(mask, CP_MSG_INFO, p, CP_LEN_INFO);
}

static void log_stats(void)
{
    for (uint8_t i = 0; i < CP_LINK_MAX; i++) {
        if ((cp_link_mask_up() & (1u << i)) == 0) {
            continue;
        }
        cp_link_stats_t st;
        cp_link_get_stats(i, &st);
        ESP_LOGI(TAG, "link%u rx %lu B %lu fr crc %lu drop %lu ovf %lu flush %lu tx %lu err %lu", i,
                 (unsigned long)st.rx_bytes, (unsigned long)st.rx_frames, (unsigned long)st.rx_crc_errors,
                 (unsigned long)st.rx_dropped_frames, (unsigned long)st.rx_overflows,
                 (unsigned long)st.idle_flushes, (unsigned long)st.tx_frames, (unsigned long)st.tx_errors);
    }
    ESP_LOGI(TAG, "esc skipped %lu, tx queue drops %lu, log drops %lu, event drops %lu",
             (unsigned long)cp_esc_skipped(), (unsigned long)cp_link_tx_queue_drops(),
             (unsigned long)cp_link_log_drops(), (unsigned long)cp_sup_events_dropped(&s_sup));
}

static void control_task(void *arg)
{
    (void)arg;
    cp_sup_config_t cfg;
    cp_config_build(&cfg);

    esp_err_t err = esp_task_wdt_add(NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_task_wdt_add: %s", esp_err_to_name(err));
    }

    uint32_t now = now_ms();
    /* The ESC neutral hold (arming) is counted from here: pulses are generated from this tick on. */
    cp_sup_init(&s_sup, &cfg, now, s_args.reset_reason);
    if (s_args.have_cal) {
        if (cp_sup_load_calibration(&s_sup, &s_args.cal)) {
            ESP_LOGI(TAG, "steering calibration loaded: %u..%u pol %d", s_args.cal.adc_lo, s_args.cal.adc_hi,
                     s_args.cal.polarity);
        } else {
            ESP_LOGW(TAG, "stored steering calibration rejected by sanity checks: uncalibrated");
        }
    }
#if CONFIG_CP_THROTTLE_LIMIT_PERSIST
    if (s_args.have_limit) {
        cp_sup_load_throttle_limit(&s_sup, s_args.limit);
    }
#endif
    ESP_LOGI(TAG, "throttle limit %u (ceiling %u) permille", cp_sup_throttle_limit(&s_sup),
             (unsigned)CONFIG_CP_THROTTLE_LIMIT_CEILING_PERMILLE);
    send_info(CP_LINK_MASK_ALL); /* docs/protocol.md section 3: INFO unprompted once after start-up */

    const TickType_t period = pdMS_TO_TICKS(CONFIG_CP_CONTROL_PERIOD_MS);
    TickType_t last_wake = xTaskGetTickCount();
    int64_t prev_start_us = esp_timer_get_time();
    uint32_t next_esc_ms = now; /* fixed 20 ms grid */
    uint32_t last_telemetry_ms = now;
    uint32_t last_stats_ms = now;
    uint32_t last_gen = cp_storage_write_generation();
    bool window_was_open = false;
    bool granted = false;
    int active_link = -1;
    uint32_t overruns = 0;
    cp_rx_item_t item;
    cp_sup_outputs_t out = {.esc_pulse_us = 1500, .steer_drive_permille = 0};

    for (;;) {
        if (xTaskDelayUntil(&last_wake, period) == pdFALSE) {
            last_wake = xTaskGetTickCount(); /* we were late: do not try to catch up in a burst */
        }
        int64_t start_us = esp_timer_get_time();
        now = (uint32_t)((uint64_t)start_us / 1000u);
        int64_t period_us = start_us - prev_start_us;
        prev_start_us = start_us;

        /* 1. period supervision (a flash write stalls both cores: excused inside the window) */
        uint32_t gen = cp_storage_write_generation();
        bool excused = window_was_open || cp_storage_window_granted() || gen != last_gen;
        last_gen = gen;
        if (period_us > (int64_t)CONFIG_CP_CONTROL_OVERRUN_MS * 1000) {
            overruns++;
            if (!excused) {
                cp_sup_raise_fault(&s_sup, CP_FAULT_LOOP_OVERRUN, now);
                ESP_LOGW(TAG, "control period %lld us > %d ms: LOOP_OVERRUN", (long long)period_us,
                         CONFIG_CP_CONTROL_OVERRUN_MS);
            } else {
                ESP_LOGI(TAG, "control period %lld us during flash write (excused)", (long long)period_us);
            }
        }

        /* 2. link overflow */
        for (uint8_t i = 0; i < CP_LINK_MAX; i++) {
            if (cp_link_take_overflow(i)) {
                if (!excused) {
                    cp_sup_raise_fault(&s_sup, CP_FAULT_LINK_RX_OVERFLOW, now);
                    ESP_LOGW(TAG, "link%u RX overflow: LINK_RX_OVERFLOW", i);
                } else {
                    ESP_LOGI(TAG, "link%u RX overflow during flash write (excused)", i);
                }
            }
        }

        /* 3. received frames */
        for (int k = 0; k < MAX_FRAMES_PER_TICK && xQueueReceive(s_args.rx_queue, &item, 0) == pdTRUE; k++) {
            /* heartbeat watchdog uses the RECEPTION time: a frame that waited in the queue during a
             * stall of this task does not look fresh */
            cp_reply_t r = cp_sup_handle_frame_at(&s_sup, &item.frame, now, item.rx_ms);
            if (item.frame.type == CP_MSG_HEARTBEAT && r.kind == CP_REPLY_NONE) {
                active_link = item.link;
            }
            send_reply(&r, item.link);
            if (r.send_info) {
                send_info((uint8_t)(1u << item.link));
            }
        }

        /* 4. sensors -> supervisor -> actuators */
        cp_sup_inputs_t in = {0};
        err = cp_adc_read_raw(CP_ADC_STEER, &in.steer_adc_raw);
        if (err == ESP_OK) {
            err = cp_adc_read_mv(CP_ADC_VBAT_DRIVE, &in.drive_pin_mv);
        }
        if (err == ESP_OK) {
            err = cp_adc_read_mv(CP_ADC_VBAT_LOGIC, &in.logic_pin_mv);
        }
        if (err != ESP_OK) {
            /* An ADC failure must never look like a valid position: 0 trips the pot range fault and
             * reads as "battery absent". */
            ESP_LOGE(TAG, "ADC read: %s", esp_err_to_name(err));
            in.steer_adc_raw = 0;
            in.drive_pin_mv = 0;
            in.logic_pin_mv = 0;
        }
        /* flash window: the supervisor holds (throttle inhibited, steering loop off) only at rest */
        cp_sup_set_flash_request(&s_sup, cp_storage_window_requested());
        cp_sup_tick(&s_sup, now, &in, &out);

        err = cp_drv8833_set(out.steer_drive_permille);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "drv8833: %s", esp_err_to_name(err));
        }
        if (cp_period_due(&next_esc_ms, now, ESC_PERIOD_MS, 2u * ESC_PERIOD_MS)) {
            err = cp_esc_pulse(out.esc_pulse_us);
            if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
                ESP_LOGE(TAG, "esc pulse: %s", esp_err_to_name(err));
            }
        }

        /* 5. events, telemetry, persistence */
        uint8_t route = CP_LINK_MASK_ALL;
#if CONFIG_CP_TELEMETRY_ROUTE_ACTIVE
        if (active_link >= 0) {
            route = (uint8_t)(1u << active_link);
        }
#else
        (void)active_link; /* only used for CONFIG_CP_TELEMETRY_ROUTE_ACTIVE */
#endif
        cp_event_t ev;
        while (cp_sup_pop_event(&s_sup, &ev)) {
            uint8_t p[CP_LEN_EVENT];
            cp_event_encode(&ev, p);
            /* BOOT goes to every link (protocol section 3) regardless of routing. */
            cp_link_send(ev.event_id == CP_EVT_BOOT ? CP_LINK_MASK_ALL : route, CP_MSG_EVENT, p, CP_LEN_EVENT);
        }
        if (cp_elapsed(now, last_telemetry_ms) >= cp_sup_telemetry_period(&s_sup)) {
            last_telemetry_ms = now;
            cp_telemetry_t t;
            uint8_t p[CP_LEN_TELEMETRY];
            cp_sup_fill_telemetry(&s_sup, now, &t);
            cp_telemetry_encode(&t, p);
            cp_link_send(route, CP_MSG_TELEMETRY, p, CP_LEN_TELEMETRY);
        }
        cp_steer_cal_t cal;
        if (cp_sup_take_cal_save(&s_sup, &cal)) {
            cp_storage_request_cal_save(&cal);
        }
        uint16_t limit;
        if (cp_sup_take_limit_save(&s_sup, &limit)) {
#if CONFIG_CP_THROTTLE_LIMIT_PERSIST
            cp_storage_request_limit_save(limit);
#endif
        }
        if (cp_elapsed(now, last_stats_ms) >= STATS_LOG_PERIOD_MS) {
            last_stats_ms = now;
            ESP_LOGI(TAG, "overruns (incl. excused) %lu", (unsigned long)overruns);
            log_stats();
        }

        /* 6. flash window: granted by the supervisor (hold active and outputs at rest this tick) */
        window_was_open = granted;
        granted = cp_sup_flash_granted(&s_sup);
        cp_storage_window_grant(granted);

        err = esp_task_wdt_reset();
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            ESP_LOGE(TAG, "esp_task_wdt_reset: %s", esp_err_to_name(err));
        }
    }
}

esp_err_t cp_control_task_start(const cp_control_args_t *args)
{
    s_args = *args;
    if (xTaskCreatePinnedToCore(control_task, "control", CONTROL_TASK_STACK, NULL, CONTROL_TASK_PRIO, NULL,
                                CONFIG_CP_CONTROL_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
