/*
 * Build check for the AI harness on ESP-IDF: wires cp_harness to the esp_http_client transport and
 * links everything. It does not bring up a network (Wi-Fi on the P4 needs esp_hosted, out of scope):
 * `s_network_ready` stays false, so the ask() path is compiled and linked but not executed, and the
 * app only reports the memory layout.
 */
#include <stdio.h>
#include <string.h>

#include "cph_esp_transport.h"
#include "cph_harness.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "cph_check";

/* In firmware the key comes from encrypted NVS / flash (ADR-017); never hard-code a real key. */
static const char k_key_placeholder[] = "REPLACE_ME";

static volatile bool s_network_ready = false;
static cph_harness_t s_harness;
static cph_esp_transport_t s_transport;
static cph_result_t s_result;

void app_main(void)
{
    cph_provider_t providers[2];
    cph_harness_config_t hc;
    cph_esp_transport_config_t tc;
    cph_status_t st;
    size_t ws_size;
    void *ws;

    cph_provider_cfg_defaults(&providers[0].cfg);
    providers[0].adapter = &cph_adapter_anthropic;
    providers[0].cfg.name = "claude";
    providers[0].cfg.base_url = "https://api.anthropic.com";
    providers[0].cfg.model = "claude-haiku-5-5";
    providers[0].cfg.api_key = k_key_placeholder;

    cph_provider_cfg_defaults(&providers[1].cfg);
    providers[1].adapter = &cph_adapter_openai_compat;
    providers[1].cfg.name = "deepseek";
    providers[1].cfg.base_url = "https://api.deepseek.com";
    providers[1].cfg.model = "deepseek-chat";
    providers[1].cfg.api_key = k_key_placeholder;

    cph_esp_transport_config_defaults(&tc);
    if (cph_esp_transport_init(&s_transport, &tc) != ESP_OK) {
        ESP_LOGE(TAG, "transport init failed");
        return;
    }
    cph_harness_config_defaults(&hc);
    hc.providers = providers;
    hc.provider_count = 2;
    hc.transport = cph_esp_transport_iface(&s_transport);
    hc.clock = cph_esp_clock();
    ws_size = cph_harness_workspace_size(&hc);
    ws = heap_caps_malloc(ws_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ws == NULL) {
        ws = heap_caps_malloc(ws_size, MALLOC_CAP_8BIT);
    }
    if (ws == NULL) {
        ESP_LOGE(TAG, "no memory for the %u byte workspace", (unsigned)ws_size);
        cph_esp_transport_deinit(&s_transport);
        return;
    }
    hc.workspace = ws;
    hc.workspace_bytes = ws_size;
    st = cph_harness_init(&s_harness, &hc);
    ESP_LOGI(TAG, "harness init: %s; workspace %u B, harness %u B, result %u B, cJSON heap bound %u B",
             cph_status_name(st), (unsigned)ws_size, (unsigned)sizeof(s_harness), (unsigned)sizeof(s_result),
             (unsigned)cph_json_heap_bound(&hc));
    if (st == CPH_OK && s_network_ready) {
        static const char text[] = "Привет! Как дела?";
        cph_context_t ctx = cph_context_default();
        st = cph_harness_ask(&s_harness, &ctx, text, strlen(text), &s_result);
        ESP_LOGI(TAG, "ask: %s, source %d, speech: %s", cph_status_name(st), (int)s_result.source,
                 s_result.reply.speech);
    }
    cph_esp_transport_deinit(&s_transport);
    heap_caps_free(ws);
}
