/*
 * ADC1 oneshot, 12 dB attenuation (about 0..3.1 V), 12 bit, oversampled, curve-fitting calibration
 * to millivolts. 8.4 V through the 100k/33k divider is 2.08 V at the pin: inside the 12 dB range.
 * Control task only.
 */
#include "cp_hw.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

#define CP_ADC_OVERSAMPLE 4
/* Fallback when the chip has no calibration eFuse: nominal full scale of the 12 dB range. */
#define CP_ADC_FALLBACK_FULL_MV 3100

static const char *TAG = "adc";
static adc_oneshot_unit_handle_t s_unit;
static adc_channel_t s_chan[CP_ADC_COUNT];
static adc_cali_handle_t s_cali[CP_ADC_COUNT];

esp_err_t cp_adc_init(int gpio_steer, int gpio_drive, int gpio_logic)
{
    const int pins[CP_ADC_COUNT] = {gpio_steer, gpio_drive, gpio_logic};
    adc_oneshot_unit_init_cfg_t ucfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&ucfg, &s_unit);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_new_unit: %s", esp_err_to_name(err));
        return err;
    }
    for (int i = 0; i < CP_ADC_COUNT; i++) {
        adc_unit_t unit;
        err = adc_oneshot_io_to_channel(pins[i], &unit, &s_chan[i]);
        if (err != ESP_OK || unit != ADC_UNIT_1) {
            ESP_LOGE(TAG, "GPIO%d is not an ADC1 pin", pins[i]);
            return err != ESP_OK ? err : ESP_ERR_INVALID_ARG;
        }
        adc_oneshot_chan_cfg_t ccfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
        err = adc_oneshot_config_channel(s_unit, s_chan[i], &ccfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "adc_oneshot_config_channel(GPIO%d): %s", pins[i], esp_err_to_name(err));
            return err;
        }
        adc_cali_curve_fitting_config_t cal = {
            .unit_id = ADC_UNIT_1,
            .chan = s_chan[i],
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_12,
        };
        err = adc_cali_create_scheme_curve_fitting(&cal, &s_cali[i]);
        if (err != ESP_OK) {
            s_cali[i] = NULL;
            ESP_LOGW(TAG, "GPIO%d: no ADC calibration (%s), using nominal scale", pins[i], esp_err_to_name(err));
        }
    }
    return ESP_OK;
}

static esp_err_t read_avg(cp_adc_ch_t ch, int *avg)
{
    if (s_unit == NULL || ch >= CP_ADC_COUNT) {
        return ESP_ERR_INVALID_STATE;
    }
    int sum = 0;
    for (int i = 0; i < CP_ADC_OVERSAMPLE; i++) {
        int raw = 0;
        esp_err_t err = adc_oneshot_read(s_unit, s_chan[ch], &raw);
        if (err != ESP_OK) {
            return err;
        }
        sum += raw;
    }
    *avg = (sum + CP_ADC_OVERSAMPLE / 2) / CP_ADC_OVERSAMPLE;
    return ESP_OK;
}

esp_err_t cp_adc_read_raw(cp_adc_ch_t ch, uint16_t *raw)
{
    int avg = 0;
    esp_err_t err = read_avg(ch, &avg);
    if (err == ESP_OK) {
        *raw = (uint16_t)(avg < 0 ? 0 : (avg > 4095 ? 4095 : avg));
    }
    return err;
}

esp_err_t cp_adc_read_mv(cp_adc_ch_t ch, uint32_t *mv)
{
    int avg = 0;
    esp_err_t err = read_avg(ch, &avg);
    if (err != ESP_OK) {
        return err;
    }
    if (s_cali[ch] != NULL) {
        int v = 0;
        err = adc_cali_raw_to_voltage(s_cali[ch], avg, &v);
        if (err != ESP_OK) {
            return err;
        }
        *mv = (uint32_t)(v < 0 ? 0 : v);
    } else {
        *mv = (uint32_t)avg * CP_ADC_FALLBACK_FULL_MV / 4095u;
    }
    return ESP_OK;
}

bool cp_adc_calibrated(cp_adc_ch_t ch)
{
    return ch < CP_ADC_COUNT && s_cali[ch] != NULL;
}
