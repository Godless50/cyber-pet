#include "cph_esp_transport.h"

#include <string.h>

#include "esp_timer.h"

void cph_esp_transport_config_defaults(cph_esp_transport_config_t *cfg)
{
    cph_http1_cfg_t h;
    cph_http1_cfg_defaults(&h);
    memset(cfg, 0, sizeof(*cfg));
    cfg->keep_alive = h.keep_alive;
    cfg->slice_ms = h.slice_ms;
    cfg->connect_timeout_ms = h.connect_timeout_ms;
    cfg->user_agent = h.user_agent;
    cfg->connections = 2;
}

static uint32_t esp_now_ms(void *ctx)
{
    (void)ctx;
    return (uint32_t)(esp_timer_get_time() / 1000);
}

cph_clock_t cph_esp_clock(void)
{
    cph_clock_t c;
    c.now_ms = esp_now_ms;
    c.ctx = NULL;
    return c;
}

esp_err_t cph_esp_transport_init(cph_esp_transport_t *t, const cph_esp_transport_config_t *cfg)
{
    cph_stream_t st[CPH_HTTP1_POOL_MAX];
    cph_http1_cfg_t h;
    size_t i;
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(t, 0, sizeof(*t));
    if (cfg != NULL) {
        t->cfg = *cfg;
    } else {
        cph_esp_transport_config_defaults(&t->cfg);
    }
    if (t->cfg.connections == 0 || t->cfg.connections > CPH_HTTP1_POOL_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    cph_http1_cfg_defaults(&h);
    h.keep_alive = t->cfg.keep_alive;
    h.slice_ms = t->cfg.slice_ms;
    h.connect_timeout_ms = t->cfg.connect_timeout_ms;
    h.user_agent = t->cfg.user_agent;
    for (i = 0; i < t->cfg.connections; i++) {
        cph_esp_stream_init(&t->streams[i]);
        t->streams[i].io_slice_ms = t->cfg.slice_ms;
        st[i] = cph_esp_stream_iface(&t->streams[i]);
    }
    if (cph_http1_pool_init(&t->pool, &h, st, t->cfg.connections, cph_esp_clock()) != CPH_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

void cph_esp_transport_deinit(cph_esp_transport_t *t)
{
    if (t == NULL) {
        return;
    }
    cph_http1_pool_close(&t->pool);
}

cph_transport_t cph_esp_transport_iface(cph_esp_transport_t *t)
{
    return cph_http1_pool_transport(&t->pool);
}
