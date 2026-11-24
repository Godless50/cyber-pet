#include "cph_esp_stream.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

static const char *TAG = "cph_esp_st";

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint32_t left_ms(uint32_t deadline)
{
    int32_t d = (int32_t)(deadline - now_ms());
    return d > 0 ? (uint32_t)d : 0u;
}

void cph_esp_stream_init(cph_esp_stream_t *s)
{
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    s->io_slice_ms = CPH_ESP_STREAM_SLICE_MS;
}

static void st_close(void *ctx)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    if (s->tls != NULL) {
        /* closes the socket too once it was handed over (esp_tls_conn_destroy closes tls->sockfd) */
        if (esp_tls_conn_destroy(s->tls) != 0 && s->fd_in_tls) {
            ESP_LOGW(TAG, "esp_tls_conn_destroy failed");
        }
        s->tls = NULL;
    }
    if (!s->fd_in_tls && s->fd >= 0) {
        close(s->fd);
    }
    s->fd_in_tls = false;
    s->fd = -1;
}

/* select() for readability / writability within timeout_ms. 1 ready, 0 timeout, -1 error. */
static int wait_fd(int fd, bool for_read, bool for_write, uint32_t timeout_ms)
{
    fd_set rs, ws;
    struct timeval tv;
    int r;
    FD_ZERO(&rs);
    FD_ZERO(&ws);
    if (for_read) {
        FD_SET(fd, &rs);
    }
    if (for_write) {
        FD_SET(fd, &ws);
    }
    tv.tv_sec = (time_t)(timeout_ms / 1000u);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
    r = select(fd + 1, for_read ? &rs : NULL, for_write ? &ws : NULL, NULL, &tv);
    return r > 0 ? 1 : (r == 0 ? 0 : -1);
}

/* ---- DNS with a deadline (lwIP callback API, run in the tcpip thread) ---- */

static void dns_found(const char *name, const ip_addr_t *ipaddr, void *arg)
{
    cph_esp_dns_t *q = (cph_esp_dns_t *)arg;
    if (q->state != 1 || name == NULL || strcmp(name, q->host) != 0) {
        return; /* a late answer for an older query of another host */
    }
    if (ipaddr != NULL) {
        q->addr = *ipaddr;
        q->state = 2;
    } else {
        q->state = 3;
    }
}

static void dns_start(void *arg)
{
    cph_esp_dns_t *q = (cph_esp_dns_t *)arg;
    ip_addr_t a;
    err_t e = dns_gethostbyname(q->host, &a, dns_found, q);
    if (e == ERR_OK) {
        q->addr = a;
        q->state = 2;
    } else if (e != ERR_INPROGRESS) {
        q->state = 3;
    }
}

static bool resolve(cph_esp_stream_t *s, const char *host, uint32_t deadline, ip_addr_t *out)
{
    cph_esp_dns_t *q = &s->dns;
    size_t n = strlen(host);
    if (n >= sizeof(q->host)) {
        return false;
    }
    if (ipaddr_aton(host, out)) {
        return true; /* literal address: no lookup */
    }
    if (q->state == 1) {
        /* an earlier query is still outstanding: it may answer into q at any time; only reuse it for the
         * same host, otherwise rely on the cache */
        if (strcmp(q->host, host) != 0) {
            goto cache;
        }
    } else {
        memcpy(q->host, host, n + 1u);
        q->state = 1;
        if (tcpip_callback(dns_start, q) != ERR_OK) {
            q->state = 3;
        }
    }
    while (q->state == 1 && left_ms(deadline) > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (q->state == 2) {
        *out = q->addr;
        q->state = 0;
        s->cache_valid = true;
        memcpy(s->cache_host, host, n + 1u);
        s->cache_addr = *out;
        return true;
    }
    if (q->state == 3) {
        q->state = 0;
    }
cache:
    if (s->cache_valid && strcmp(s->cache_host, host) == 0) {
        s->dns_cache_hits++;
        ESP_LOGW(TAG, "DNS did not answer in time, using the last address of %s", host);
        *out = s->cache_addr;
        return true;
    }
    return false;
}

static int to_sockaddr(const ip_addr_t *a, uint16_t port, struct sockaddr_storage *ss, socklen_t *len)
{
    memset(ss, 0, sizeof(*ss));
#if LWIP_IPV6
    if (IP_IS_V6(a)) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6;
        s6->sin6_port = htons(port);
        memcpy(&s6->sin6_addr, ip_2_ip6(a)->addr, 16);
        *len = sizeof(*s6);
        return AF_INET6;
    }
#endif
    {
        struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
        s4->sin_family = AF_INET;
        s4->sin_port = htons(port);
        s4->sin_addr.s_addr = ip_2_ip4(a)->addr;
        *len = sizeof(*s4);
        return AF_INET;
    }
}

static cph_stream_err_t tcp_connect(cph_esp_stream_t *s, const ip_addr_t *a, uint16_t port, uint32_t deadline)
{
    struct sockaddr_storage ss;
    socklen_t sl;
    int fam = to_sockaddr(a, port, &ss, &sl), fd, flags;
    fd = socket(fam, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return CPH_ST_IO;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return CPH_ST_IO;
    }
    if (connect(fd, (struct sockaddr *)&ss, sl) < 0 && errno != EINPROGRESS) {
        close(fd);
        return CPH_ST_CONNECT;
    }
    for (;;) {
        uint32_t l = left_ms(deadline);
        int w;
        if (l == 0) {
            close(fd);
            return CPH_ST_TIMEOUT;
        }
        w = wait_fd(fd, false, true, l < s->io_slice_ms ? l : s->io_slice_ms);
        if (w < 0) {
            close(fd);
            return CPH_ST_CONNECT;
        }
        if (w > 0) {
            int err = 0;
            socklen_t el = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
                close(fd);
                return CPH_ST_CONNECT;
            }
            s->fd = fd;
            return CPH_ST_OK;
        }
    }
}

static cph_stream_err_t tls_handshake(cph_esp_stream_t *s, const char *host, uint16_t port, uint32_t deadline)
{
    esp_tls_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.common_name = host;         /* SNI + certificate name check against the host, not the IP */
    cfg.non_block = false;          /* the CONNECTING state then skips esp-tls' own select (we did it) */
    cfg.timeout_ms = (int)s->io_slice_ms;
    s->tls = esp_tls_init();
    if (s->tls == NULL) {
        return CPH_ST_IO;
    }
    if (esp_tls_set_conn_sockfd(s->tls, s->fd) != ESP_OK) {
        return CPH_ST_IO; /* the socket is still ours: st_close closes it */
    }
    s->fd_in_tls = true;
    if (esp_tls_set_conn_state(s->tls, ESP_TLS_CONNECTING) != ESP_OK) {
        return CPH_ST_IO;
    }
    for (;;) {
        uint32_t l;
        int r;
        if (left_ms(deadline) == 0) {
            return CPH_ST_TIMEOUT;
        }
        /* one step; the socket is non-blocking, so mbedtls_ssl_handshake returns WANT_* instead of waiting */
        r = esp_tls_conn_new_async(host, (int)strlen(host), (int)port, &cfg, s->tls);
        if (r == 1) {
            return CPH_ST_OK;
        }
        if (r < 0) {
            esp_tls_error_handle_t eh = NULL;
            int code = 0, flags = 0;
            if (esp_tls_get_error_handle(s->tls, &eh) == ESP_OK && eh != NULL) {
                (void)esp_tls_get_and_clear_last_error(eh, &code, &flags);
                ESP_LOGW(TAG, "TLS handshake with %s failed (0x%x, flags 0x%x)", host, (unsigned)code, (unsigned)flags);
            }
            return CPH_ST_TLS;
        }
        l = left_ms(deadline);
        if (l == 0) {
            return CPH_ST_TIMEOUT;
        }
        (void)wait_fd(s->fd, true, true, l < s->io_slice_ms ? l : s->io_slice_ms);
    }
}

static cph_stream_err_t st_connect(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    uint32_t deadline;
    ip_addr_t addr;
    cph_stream_err_t e;
    if (host == NULL || port == 0 || timeout_ms == 0 || timeout_ms > (uint32_t)INT32_MAX || s->io_slice_ms < 10u ||
        s->io_slice_ms > 5000u) {
        return CPH_ST_BAD_ARG;
    }
    st_close(s);
    deadline = now_ms() + timeout_ms;
    if (!resolve(s, host, deadline, &addr)) {
        return left_ms(deadline) == 0 ? CPH_ST_TIMEOUT : CPH_ST_CONNECT;
    }
    e = tcp_connect(s, &addr, port, deadline);
    if (e != CPH_ST_OK) {
        return e;
    }
    s->is_tls = tls;
    if (tls) {
        e = tls_handshake(s, host, port, deadline);
        if (e != CPH_ST_OK) {
            st_close(s);
            return e;
        }
    }
    return CPH_ST_OK;
}

static bool would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

static cph_stream_err_t st_read(void *ctx, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    ssize_t n;
    *got = 0;
    if (s->fd < 0 || (s->is_tls && s->tls == NULL)) {
        return CPH_ST_IO;
    }
    if (!s->is_tls || esp_tls_get_bytes_avail(s->tls) <= 0) {
        int w = wait_fd(s->fd, true, false, timeout_ms);
        if (w == 0) {
            return CPH_ST_TIMEOUT;
        }
        if (w < 0) {
            return CPH_ST_IO;
        }
    }
    if (s->is_tls) {
        n = esp_tls_conn_read(s->tls, buf, cap); /* non-blocking socket: never waits for a partial record */
        if (n > 0) {
            *got = (size_t)n;
            return CPH_ST_OK;
        }
        if (n == 0) {
            return CPH_ST_CLOSED; /* EOF or TLS close_notify */
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            return CPH_ST_TIMEOUT;
        }
        return CPH_ST_IO;
    }
    n = recv(s->fd, buf, cap, 0);
    if (n > 0) {
        *got = (size_t)n;
        return CPH_ST_OK;
    }
    if (n == 0) {
        return CPH_ST_CLOSED;
    }
    return would_block() ? CPH_ST_TIMEOUT : CPH_ST_IO; /* review L4: EAGAIN is a timeout, not an error */
}

static cph_stream_err_t st_write(void *ctx, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    ssize_t n;
    int w;
    size_t chunk = len > 1024u ? 1024u : len;
    *written = 0;
    if (s->fd < 0 || (s->is_tls && s->tls == NULL)) {
        return CPH_ST_IO;
    }
    w = wait_fd(s->fd, false, true, timeout_ms);
    if (w == 0) {
        return CPH_ST_TIMEOUT;
    }
    if (w < 0) {
        return CPH_ST_IO;
    }
    if (s->is_tls) {
        n = esp_tls_conn_write(s->tls, buf, chunk);
        if (n > 0) {
            *written = (size_t)n;
            return CPH_ST_OK;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            return CPH_ST_TIMEOUT;
        }
        return CPH_ST_IO;
    }
    n = send(s->fd, buf, chunk, 0);
    if (n > 0) {
        *written = (size_t)n;
        return CPH_ST_OK;
    }
    return n < 0 && would_block() ? CPH_ST_TIMEOUT : CPH_ST_IO;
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
