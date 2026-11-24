#include "cph_esp_transport.h"

#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"

static const char *TAG = "cph_esp_tr";

void cph_esp_transport_config_defaults(cph_esp_transport_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->keep_alive = true;
    cfg->rx_buffer_size = 2048;
    cfg->tx_buffer_size = 2048;
    cfg->user_agent = "cyberpet-harness/1";
}

esp_err_t cph_esp_transport_init(cph_esp_transport_t *t, const cph_esp_transport_config_t *cfg)
{
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(t, 0, sizeof(*t));
    if (cfg != NULL) {
        t->cfg = *cfg;
    } else {
        cph_esp_transport_config_defaults(&t->cfg);
    }
    if (t->cfg.rx_buffer_size < 512 || t->cfg.tx_buffer_size < 512 || t->cfg.user_agent == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static void conn_drop(cph_esp_conn_t *c)
{
    if (c->handle != NULL) {
        esp_err_t e = esp_http_client_cleanup(c->handle);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "cleanup failed: %s", esp_err_to_name(e));
        }
    }
    memset(c, 0, sizeof(*c));
}

void cph_esp_transport_deinit(cph_esp_transport_t *t)
{
    size_t i;
    if (t == NULL) {
        return;
    }
    for (i = 0; i < CPH_ESP_MAX_CONNECTIONS; i++) {
        conn_drop(&t->conn[i]);
    }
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

/* "scheme://host[:port]" prefix of url (up to the first '/' after "://"). false if malformed. */
static bool host_key(const char *url, char *out, size_t cap)
{
    const char *p = strstr(url, "://");
    size_t n;
    if (p == NULL || (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0)) {
        return false;
    }
    p += 3;
    while (*p != '\0' && *p != '/' && *p != '?' && *p != '#') {
        p++;
    }
    n = (size_t)(p - url);
    if (n >= cap || n <= 8) {
        return false;
    }
    memcpy(out, url, n);
    out[n] = '\0';
    return true;
}

static bool header_ok(const cph_header_t *h)
{
    const char *s;
    if (h->name == NULL || h->value == NULL || h->name[0] == '\0') {
        return false;
    }
    for (s = h->name; *s != '\0'; s++) {
        if ((unsigned char)*s <= 0x20u || (unsigned char)*s >= 0x7Fu || *s == ':') {
            return false;
        }
    }
    for (s = h->value; *s != '\0'; s++) {
        if (*s == '\r' || *s == '\n') {
            return false;
        }
    }
    return true;
}

static esp_err_t on_event(esp_http_client_event_t *evt)
{
    cph_esp_transport_t *t = (cph_esp_transport_t *)evt->user_data;
    cph_http_response_t *r;
    if (t == NULL || t->resp == NULL) {
        return ESP_OK;
    }
    r = t->resp;
    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (evt->header_key != NULL && evt->header_value != NULL && strcasecmp(evt->header_key, "Retry-After") == 0) {
            r->retry_after_ms = cph_parse_retry_after_ms(evt->header_value, strlen(evt->header_value));
        }
        break;
    case HTTP_EVENT_ON_DATA:
        if (!t->manual && evt->data != NULL && evt->data_len > 0) {
            size_t room = r->body_cap - 1u - r->body_len;
            size_t n = (size_t)evt->data_len;
            t->got_data = true;
            if (n > room) {
                n = room;
                r->truncated = true;
            }
            memcpy(r->body + r->body_len, evt->data, n);
            r->body_len += n;
            r->body[r->body_len] = '\0';
        }
        break;
    case HTTP_EVENT_ERROR:
    case HTTP_EVENT_ON_CONNECTED:
    case HTTP_EVENT_HEADERS_SENT:
    case HTTP_EVENT_ON_FINISH:
    case HTTP_EVENT_DISCONNECTED:
    case HTTP_EVENT_REDIRECT:
        break;
    }
    return ESP_OK;
}

/* Finds the cached connection for key, or prepares a slot (evicting the least recently used). */
static cph_esp_conn_t *conn_for(cph_esp_transport_t *t, const char *key)
{
    size_t i, victim = 0;
    for (i = 0; i < CPH_ESP_MAX_CONNECTIONS; i++) {
        if (t->conn[i].handle != NULL && strcmp(t->conn[i].host_key, key) == 0) {
            return &t->conn[i];
        }
    }
    for (i = 0; i < CPH_ESP_MAX_CONNECTIONS; i++) {
        if (t->conn[i].handle == NULL) {
            victim = i;
            break;
        }
        if (t->conn[i].last_used < t->conn[victim].last_used) {
            victim = i;
        }
    }
    conn_drop(&t->conn[victim]);
    return &t->conn[victim];
}

static esp_err_t conn_open(cph_esp_transport_t *t, cph_esp_conn_t *c, const char *key, const char *url, int timeout_ms)
{
    esp_http_client_config_t hc;
    memset(&hc, 0, sizeof(hc));
    hc.url = url;
    hc.method = HTTP_METHOD_POST;
    hc.timeout_ms = timeout_ms;
    hc.disable_auto_redirect = true;
    hc.max_authorization_retries = -1;
    hc.event_handler = on_event;
    hc.user_data = t;
    hc.buffer_size = t->cfg.rx_buffer_size;
    hc.buffer_size_tx = t->cfg.tx_buffer_size;
    hc.keep_alive_enable = t->cfg.keep_alive;
    hc.user_agent = t->cfg.user_agent;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    c->handle = esp_http_client_init(&hc);
    if (c->handle == NULL) {
        return ESP_ERR_NO_MEM;
    }
    strncpy(c->host_key, key, sizeof(c->host_key) - 1u);
    c->host_key[sizeof(c->host_key) - 1u] = '\0';
    c->requests = 0;
    return ESP_OK;
}

static void delete_headers(esp_http_client_handle_t h, const cph_http_request_t *req)
{
    size_t i;
    for (i = 0; i < req->header_count; i++) {
        esp_err_t e = esp_http_client_delete_header(h, req->headers[i].name);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "delete header failed: %s", esp_err_to_name(e));
        }
    }
}

static cph_transport_err_t map_error(esp_http_client_handle_t h, esp_err_t err)
{
    int tls_code = 0, tls_flags = 0;
    esp_err_t te;
    if (err == ESP_ERR_HTTP_EAGAIN) {
        return CPH_TR_TIMEOUT;
    }
    if (err == ESP_ERR_NO_MEM) {
        return CPH_TR_NO_MEM;
    }
    if (err == ESP_ERR_HTTP_CONNECT) {
        te = esp_http_client_get_and_clear_last_tls_error(h, &tls_code, &tls_flags);
        if (te == ESP_OK && (tls_flags != 0 || tls_code == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED ||
                             tls_code == ESP_ERR_MBEDTLS_SSL_SETUP_FAILED)) {
            return CPH_TR_TLS;
        }
        if (te == ESP_OK && tls_code == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) {
            return CPH_TR_TIMEOUT;
        }
        return CPH_TR_CONNECT;
    }
    if (err == ESP_ERR_HTTP_INVALID_TRANSPORT || err == ESP_ERR_INVALID_ARG) {
        return CPH_TR_BAD_ARG;
    }
    return CPH_TR_IO; /* ESP_ERR_HTTP_WRITE_DATA, FETCH_HEADER, CONNECTION_CLOSED, ESP_FAIL, ... */
}

/* One perform on connection c. Returns ESP_OK or the esp_err_t of the failing step. */
static esp_err_t perform_once(cph_esp_conn_t *c, const cph_http_request_t *req, int timeout_ms)
{
    esp_err_t err;
    size_t i;
    if (req->body_len > (size_t)INT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    err = esp_http_client_set_url(c->handle, req->url);
    if (err == ESP_OK) {
        err = esp_http_client_set_method(c->handle, HTTP_METHOD_POST);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_timeout_ms(c->handle, timeout_ms);
    }
    for (i = 0; err == ESP_OK && i < req->header_count; i++) {
        err = esp_http_client_set_header(c->handle, req->headers[i].name, req->headers[i].value);
    }
    /* after the headers, so that our Content-Type wins over the form-urlencoded default */
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(c->handle, req->body, (int)req->body_len);
    }
    if (err == ESP_OK) {
        err = esp_http_client_perform(c->handle);
    }
    delete_headers(c->handle, req);
    return err;
}

/* Streamed request on connection c (low-level API). Always drops the connection afterwards. */
static cph_transport_err_t streamed(cph_esp_transport_t *t, cph_esp_conn_t *c, const cph_http_request_t *req,
                                    cph_http_response_t *resp, int64_t t0)
{
    esp_err_t err;
    size_t i, sent = 0;
    int64_t clen;
    cph_transport_err_t res = CPH_TR_OK;
    int timeout_ms = (int)req->timeout_ms;
    if (req->body_len > (size_t)INT32_MAX) {
        return CPH_TR_BAD_ARG;
    }
    t->manual = true;
    t->resp = resp;
    err = esp_http_client_set_url(c->handle, req->url);
    if (err == ESP_OK) {
        err = esp_http_client_set_method(c->handle, HTTP_METHOD_POST);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_timeout_ms(c->handle, timeout_ms);
    }
    for (i = 0; err == ESP_OK && i < req->header_count; i++) {
        err = esp_http_client_set_header(c->handle, req->headers[i].name, req->headers[i].value);
    }
    if (err == ESP_OK) {
        err = esp_http_client_open(c->handle, (int)req->body_len);
    }
    if (err != ESP_OK) {
        res = map_error(c->handle, err);
        goto done;
    }
    while (sent < req->body_len) {
        size_t n = req->body_len - sent;
        const char *p;
        int w;
        if (n > sizeof(t->io)) {
            n = sizeof(t->io);
        }
        if (req->body_read != NULL) {
            n = req->body_read(req->body_user, t->io, n);
            if (n == 0 || n > sizeof(t->io)) {
                res = CPH_TR_IO;
                goto done;
            }
            p = t->io;
        } else {
            p = req->body + sent;
        }
        w = esp_http_client_write(c->handle, p, (int)n);
        if (w != (int)n) {
            res = CPH_TR_IO;
            goto done;
        }
        sent += n;
        if ((esp_timer_get_time() - t0) / 1000 > (int64_t)req->timeout_ms) {
            res = CPH_TR_TIMEOUT;
            goto done;
        }
    }
    clen = esp_http_client_fetch_headers(c->handle);
    if (clen == -ESP_ERR_HTTP_EAGAIN) {
        res = CPH_TR_TIMEOUT;
        goto done;
    }
    if (clen < 0) {
        res = CPH_TR_IO;
        goto done;
    }
    resp->http_status = esp_http_client_get_status_code(c->handle);
    for (;;) {
        int n = esp_http_client_read(c->handle, t->io, (int)sizeof(t->io));
        bool ok2xx = resp->http_status >= 200 && resp->http_status <= 299;
        if ((esp_timer_get_time() - t0) / 1000 > (int64_t)req->timeout_ms) {
            res = CPH_TR_TIMEOUT;
            break;
        }
        if (n == -ESP_ERR_HTTP_EAGAIN) {
            continue;
        }
        if (n < 0) {
            res = CPH_TR_IO;
            break;
        }
        if (n == 0) {
            if (!esp_http_client_is_complete_data_received(c->handle)) {
                res = CPH_TR_IO; /* connection ended early */
            }
            break;
        }
        if (ok2xx && resp->on_chunk != NULL) {
            if (!resp->on_chunk(resp->chunk_user, t->io, (size_t)n)) {
                res = CPH_TR_ABORTED;
                break;
            }
            resp->body_len += (size_t)n;
        } else {
            size_t room = resp->body_cap - 1u - resp->body_len, m = (size_t)n;
            if (m > room) {
                m = room;
                resp->truncated = true;
            }
            memcpy(resp->body + resp->body_len, t->io, m);
            resp->body_len += m;
            resp->body[resp->body_len] = '\0';
        }
    }
done:
    delete_headers(c->handle, req);
    t->manual = false;
    t->resp = NULL;
    conn_drop(c);
    return res;
}

static cph_transport_err_t esp_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    cph_esp_transport_t *t = (cph_esp_transport_t *)ctx;
    char key[CPH_ESP_HOST_KEY_MAX];
    cph_esp_conn_t *c;
    int64_t t0 = esp_timer_get_time();
    int attempt;
    size_t i;

    resp->http_status = 0;
    resp->body_len = 0;
    resp->truncated = false;
    resp->retry_after_ms = 0;
    resp->elapsed_ms = 0;
    if (resp->body == NULL || resp->body_cap == 0) {
        resp->err = CPH_TR_BAD_ARG;
        return resp->err;
    }
    resp->body[0] = '\0';
    if (t == NULL || req == NULL || req->url == NULL || (req->body == NULL && req->body_read == NULL) || req->timeout_ms == 0 ||
        req->timeout_ms > (uint32_t)INT32_MAX || !host_key(req->url, key, sizeof(key))) {
        resp->err = CPH_TR_BAD_ARG;
        return resp->err;
    }
    for (i = 0; i < req->header_count; i++) {
        if (!header_ok(&req->headers[i])) {
            resp->err = CPH_TR_BAD_ARG;
            return resp->err;
        }
    }

    if (req->body_read != NULL || resp->on_chunk != NULL) {
        c = conn_for(t, key);
        if (c->handle == NULL && conn_open(t, c, key, req->url, (int)req->timeout_ms) != ESP_OK) {
            resp->err = CPH_TR_NO_MEM;
            return resp->err;
        }
        c->last_used = ++t->tick;
        resp->err = streamed(t, c, req, resp, t0);
        resp->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        if (resp->err != CPH_TR_OK && resp->err != CPH_TR_ABORTED) {
            ESP_LOGW(TAG, "streamed request failed (%s)", cph_transport_err_name(resp->err));
        }
        return resp->err;
    }
    for (attempt = 0; attempt < 2; attempt++) {
        int64_t spent_ms = (esp_timer_get_time() - t0) / 1000;
        int remaining = (int)req->timeout_ms - (int)spent_ms;
        bool reused;
        esp_err_t err;
        if (remaining <= 0) {
            resp->err = CPH_TR_TIMEOUT;
            break;
        }
        c = conn_for(t, key);
        if (c->handle == NULL) {
            err = conn_open(t, c, key, req->url, remaining);
            if (err != ESP_OK) {
                resp->err = CPH_TR_NO_MEM;
                break;
            }
        }
        reused = c->requests > 0;
        c->last_used = ++t->tick;
        resp->http_status = 0;
        resp->body_len = 0;
        resp->truncated = false;
        resp->body[0] = '\0';
        t->resp = resp;
        t->got_data = false;
        err = perform_once(c, req, remaining);
        t->resp = NULL;
        resp->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        if (err == ESP_OK) {
            resp->http_status = esp_http_client_get_status_code(c->handle);
            c->requests++;
            if (resp->elapsed_ms > req->timeout_ms) {
                resp->err = CPH_TR_TIMEOUT; /* answer came too late: treat as timeout, drop the socket */
                conn_drop(c);
            } else {
                resp->err = CPH_TR_OK;
                if (resp->truncated || !t->cfg.keep_alive) {
                    conn_drop(c); /* unread remainder would poison the next request */
                }
            }
            break;
        }
        resp->err = map_error(c->handle, err);
        ESP_LOGW(TAG, "request failed: %s (%s)", esp_err_to_name(err), cph_transport_err_name(resp->err));
        conn_drop(c);
        if (!(reused && !t->got_data && resp->err == CPH_TR_IO)) {
            break; /* only a stale keep-alive connection earns an immediate second try */
        }
    }
    return resp->err;
}

cph_transport_t cph_esp_transport_iface(cph_esp_transport_t *t)
{
    cph_transport_t tr;
    tr.post = esp_post;
    tr.ctx = t;
    return tr;
}
