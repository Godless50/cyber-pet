#include "cph_esp_stream.h"

#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"

static const char *TAG = "cph_esp_st";

void cph_esp_stream_init(cph_esp_stream_t *s)
{
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    s->io_slice_ms = CPH_ESP_STREAM_SLICE_MS;
}

static bool set_io_timeouts(int fd, uint32_t ms)
{
    struct timeval tv;
    tv.tv_sec = (time_t)(ms / 1000u);
    tv.tv_usec = (suseconds_t)((ms % 1000u) * 1000u);
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}

static void st_close(void *ctx)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    if (s->tls != NULL) {
        if (esp_tls_conn_destroy(s->tls) != 0) {
            ESP_LOGW(TAG, "esp_tls_conn_destroy failed");
        }
        s->tls = NULL;
    }
    s->fd = -1;
}

static cph_stream_err_t st_connect(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    esp_tls_cfg_t cfg;
    esp_tls_error_handle_t eh = NULL;
    int ret;
    if (host == NULL || port == 0 || timeout_ms > (uint32_t)INT32_MAX || s->io_slice_ms < 10u ||
        s->io_slice_ms > 5000u) {
        return CPH_ST_BAD_ARG;
    }
    st_close(s);
    memset(&cfg, 0, sizeof(cfg));
    /* esp-tls checks its timeout between handshake steps, each step may block one SO_RCVTIMEO (= this
     * value): half the budget for each keeps connect + handshake within timeout_ms */
    cfg.timeout_ms = (int)(timeout_ms / 2u > 250u ? timeout_ms / 2u : 250u);
    cfg.is_plain_tcp = !tls;
    if (tls) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    s->tls = esp_tls_init();
    if (s->tls == NULL) {
        return CPH_ST_IO;
    }
    ret = esp_tls_conn_new_sync(host, (int)strlen(host), (int)port, &cfg, s->tls);
    if (ret != 1) {
        int code = 0, flags = 0;
        cph_stream_err_t e = CPH_ST_CONNECT;
        if (esp_tls_get_error_handle(s->tls, &eh) == ESP_OK && eh != NULL &&
            esp_tls_get_and_clear_last_error(eh, &code, &flags) == ESP_OK) {
            if (code == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) {
                e = CPH_ST_TIMEOUT;
            } else if (flags != 0 || code == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED || code == ESP_ERR_MBEDTLS_SSL_SETUP_FAILED) {
                e = CPH_ST_TLS;
            }
        }
        st_close(s);
        return e;
    }
    if (esp_tls_get_conn_sockfd(s->tls, &s->fd) != ESP_OK || !set_io_timeouts(s->fd, s->io_slice_ms)) {
        st_close(s);
        return CPH_ST_IO;
    }
    s->is_tls = tls;
    return CPH_ST_OK;
}

/* select() on the socket for readability / writability within timeout_ms. 1 ready, 0 timeout, -1 error. */
static int wait_fd(int fd, bool for_write, uint32_t timeout_ms)
{
    fd_set set;
    struct timeval tv;
    int r;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec = (time_t)(timeout_ms / 1000u);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
    r = select(fd + 1, for_write ? NULL : &set, for_write ? &set : NULL, NULL, &tv);
    return r > 0 ? 1 : (r == 0 ? 0 : -1);
}

static cph_stream_err_t st_read(void *ctx, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    ssize_t n;
    *got = 0;
    if (s->tls == NULL || s->fd < 0) {
        return CPH_ST_IO;
    }
    if (!s->is_tls || esp_tls_get_bytes_avail(s->tls) <= 0) {
        int w = wait_fd(s->fd, false, timeout_ms);
        if (w == 0) {
            return CPH_ST_TIMEOUT;
        }
        if (w < 0) {
            return CPH_ST_IO;
        }
    }
    n = esp_tls_conn_read(s->tls, buf, cap);
    if (n > 0) {
        *got = (size_t)n;
        return CPH_ST_OK;
    }
    if (n == 0) {
        return CPH_ST_CLOSED;
    }
    if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
        return CPH_ST_TIMEOUT;
    }
    return CPH_ST_IO;
}

static cph_stream_err_t st_write(void *ctx, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    ssize_t n;
    int w;
    *written = 0;
    if (s->tls == NULL || s->fd < 0) {
        return CPH_ST_IO;
    }
    w = wait_fd(s->fd, true, timeout_ms);
    if (w == 0) {
        return CPH_ST_TIMEOUT;
    }
    if (w < 0) {
        return CPH_ST_IO;
    }
    n = esp_tls_conn_write(s->tls, buf, len > 1024u ? 1024u : len);
    if (n > 0) {
        *written = (size_t)n;
        return CPH_ST_OK;
    }
    if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
        return CPH_ST_TIMEOUT;
    }
    return CPH_ST_IO;
}

cph_stream_t cph_esp_stream_iface(cph_esp_stream_t *s)
{
    cph_stream_t st;
    st.connect = st_connect;
    st.read = st_read;
    st.write = st_write;
    st.close = st_close;
    st.ctx = s;
    return st;
}

static void rng_fill(void *ctx, uint8_t *buf, size_t n)
{
    (void)ctx;
    esp_fill_random(buf, n);
}

cph_rng_t cph_esp_rng(void)
{
    cph_rng_t r;
    r.fill = rng_fill;
    r.ctx = NULL;
    return r;
}
