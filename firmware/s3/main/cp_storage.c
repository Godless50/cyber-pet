#include "cp_storage.h"

#include <stdatomic.h>
#include <string.h>

#include "cp_proto.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#define NVS_NS "cyberpet"
#define KEY_CAL "steer_cal"
#define KEY_LIMIT "thr_limit"
#define CAL_BLOB_VERSION 1u
#define CAL_BLOB_LEN 8u
#define WINDOW_WAIT_MS 2000
#define RETRY_DELAY_MS 500
#define STORAGE_TASK_PRIO 3
#define STORAGE_TASK_STACK 4096

static const char *TAG = "storage";

typedef enum { REQ_CAL, REQ_LIMIT } req_kind_t;

typedef struct {
    req_kind_t kind;
    cp_steer_cal_t cal;
    uint16_t limit;
} req_t;

static QueueHandle_t s_queue;
static atomic_bool s_req;
static atomic_bool s_grant;
static atomic_uint s_gen;

esp_err_t cp_storage_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erase (%s): stored calibration is lost", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init: %s", esp_err_to_name(err));
    }
    return err;
}

/* Blob: [version][lo LE16][hi LE16][polarity][crc16 hi][crc16 lo] (crc over the first 6 bytes). */
static void cal_pack(const cp_steer_cal_t *c, uint8_t b[CAL_BLOB_LEN])
{
    b[0] = CAL_BLOB_VERSION;
    b[1] = (uint8_t)(c->adc_lo & 0xFF);
    b[2] = (uint8_t)(c->adc_lo >> 8);
    b[3] = (uint8_t)(c->adc_hi & 0xFF);
    b[4] = (uint8_t)(c->adc_hi >> 8);
    b[5] = (uint8_t)c->polarity;
    uint16_t crc = cp_crc16(0xFFFF, b, 6);
    b[6] = (uint8_t)(crc >> 8);
    b[7] = (uint8_t)(crc & 0xFF);
}

static bool cal_unpack(const uint8_t b[CAL_BLOB_LEN], cp_steer_cal_t *c)
{
    uint16_t crc = cp_crc16(0xFFFF, b, 6);
    if (b[0] != CAL_BLOB_VERSION || b[6] != (uint8_t)(crc >> 8) || b[7] != (uint8_t)(crc & 0xFF)) {
        return false;
    }
    c->adc_lo = (uint16_t)(b[1] | (b[2] << 8));
    c->adc_hi = (uint16_t)(b[3] | (b[4] << 8));
    c->polarity = (int8_t)b[5];
    return true;
}

bool cp_storage_load_cal(cp_steer_cal_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "no stored data (%s)", esp_err_to_name(err));
        return false;
    }
    uint8_t b[CAL_BLOB_LEN];
    size_t len = sizeof(b);
    err = nvs_get_blob(h, KEY_CAL, b, &len);
    nvs_close(h);
    if (err != ESP_OK || len != CAL_BLOB_LEN) {
        ESP_LOGI(TAG, "no steering calibration stored (%s)", esp_err_to_name(err));
        return false;
    }
    if (!cal_unpack(b, out)) {
        ESP_LOGW(TAG, "stored steering calibration is corrupted: ignored");
        return false;
    }
    return true;
}

bool cp_storage_load_limit(uint16_t *out)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_u16(h, KEY_LIMIT, out);
    nvs_close(h);
    return err == ESP_OK;
}

static esp_err_t do_write(const req_t *r)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (r->kind == REQ_CAL) {
        uint8_t b[CAL_BLOB_LEN];
        cal_pack(&r->cal, b);
        err = nvs_set_blob(h, KEY_CAL, b, sizeof(b));
    } else {
        err = nvs_set_u16(h, KEY_LIMIT, r->limit);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void storage_task(void *arg)
{
    (void)arg;
    req_t r;
    for (;;) {
        if (xQueueReceive(s_queue, &r, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        for (;;) {
            /* A grant left over from the previous window must be withdrawn first. */
            while (atomic_load(&s_grant)) {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
            atomic_store(&s_req, true);
            int waited = 0;
            while (!atomic_load(&s_grant) && waited < WINDOW_WAIT_MS) {
                vTaskDelay(pdMS_TO_TICKS(1));
                waited++;
            }
            if (!atomic_load(&s_grant)) {
                /* Car is moving: try again later, the request is kept. */
                atomic_store(&s_req, false);
                vTaskDelay(pdMS_TO_TICKS(RETRY_DELAY_MS));
                continue;
            }
            esp_err_t err = do_write(&r);
            atomic_fetch_add(&s_gen, 1u);
            atomic_store(&s_req, false);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "NVS write (%s) failed: %s", r.kind == REQ_CAL ? KEY_CAL : KEY_LIMIT,
                         esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "saved %s", r.kind == REQ_CAL ? KEY_CAL : KEY_LIMIT);
            }
            break;
        }
    }
}

esp_err_t cp_storage_start_task(void)
{
    s_queue = xQueueCreate(4, sizeof(req_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(storage_task, "storage", STORAGE_TASK_STACK, NULL, STORAGE_TASK_PRIO, NULL, 0) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static bool request(const req_t *r)
{
    if (s_queue == NULL || xQueueSend(s_queue, r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "save request dropped (queue full)");
        return false;
    }
    return true;
}

bool cp_storage_request_cal_save(const cp_steer_cal_t *cal)
{
    req_t r = {.kind = REQ_CAL, .cal = *cal, .limit = 0};
    return request(&r);
}

bool cp_storage_request_limit_save(uint16_t limit_permille)
{
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = REQ_LIMIT;
    r.limit = limit_permille;
    return request(&r);
}

bool cp_storage_window_requested(void)
{
    return atomic_load(&s_req);
}

void cp_storage_window_grant(bool granted)
{
    atomic_store(&s_grant, granted);
}

bool cp_storage_window_granted(void)
{
    return atomic_load(&s_grant);
}

uint32_t cp_storage_write_generation(void)
{
    return atomic_load(&s_gen);
}
