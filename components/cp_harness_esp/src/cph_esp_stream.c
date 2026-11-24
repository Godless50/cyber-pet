#include "cph_esp_stream.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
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
#include "mbedtls/ssl.h"
#include "sdkconfig.h"

#if !CONFIG_ESP_TLS_USING_MBEDTLS
#error "cph_esp_stream drives the mbedTLS handshake directly: ESP-TLS must use mbedTLS"
#endif

static const char *TAG = "cph_esp_st";

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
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

/* select() for ONE direction within timeout_ms. 1 ready, 0 timeout, -1 error. */
static int wait_fd(int fd, bool for_read, uint32_t timeout_ms)
{
    fd_set set;
    struct timeval tv;
    int r;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec = (time_t)(timeout_ms / 1000u);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
    r = select(fd + 1, for_read ? &set : NULL, for_read ? NULL : &set, NULL, &tv);
    return r > 0 ? 1 : (r == 0 ? 0 : -1);
}

/* ---- DNS: the module-owned slot pool (review 3 #1 / #7) ---- */

_Static_assert(sizeof(ip_addr_t) <= CPH_CONN_ADDR_MAX, "ip_addr_t must fit a DNS slot");

static portMUX_TYPE s_dns_mux = portMUX_INITIALIZER_UNLOCKED;

static void dns_lock(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_dns_mux);
}

static void dns_unlock(void *ctx)
{
    (void)ctx;
    portEXIT_CRITICAL(&s_dns_mux);
}

/* static storage, never freed: the lwIP callback may run long after any stream gave up */
static cph_dns_pool_t s_pool = {.lock = dns_lock, .unlock = dns_unlock, .lock_ctx = NULL};

const cph_dns_pool_t *cph_esp_dns_pool(void)
{
    return &s_pool;
}

/* tcpip thread: the answer goes into the slot named by the token (no pointer is carried) */
static void dns_found(const char *name, const ip_addr_t *ipaddr, void *arg)
{
    (void)name;
    cph_dns_pool_complete(&s_pool, (uint32_t)(uintptr_t)arg, ipaddr, ipaddr != NULL ? sizeof(*ipaddr) : 0u);
}

/* tcpip thread: starts the lookup of the slot's host (copied from the slot under the lock) */
static void dns_start_cb(void *arg)
{
    uint32_t token = (uint32_t)(uintptr_t)arg;
    char host[CPH_CONN_HOST_MAX];
    ip_addr_t a;
    err_t e;
    if (!cph_dns_pool_host(&s_pool, token, host, sizeof(host))) {
        return; /* cannot happen: a pending slot is freed only by its answer */
    }
    e = dns_gethostbyname(host, &a, dns_found, arg);
    if (e == ERR_OK) {
        cph_dns_pool_complete(&s_pool, token, &a, sizeof(a));
    } else if (e != ERR_INPROGRESS) {
        cph_dns_pool_complete(&s_pool, token, NULL, 0); /* lwIP will not call dns_found */
    }
}

/* ---- platform operations of the core connect state machine (cph_conn) ---- */

static uint32_t op_now(void *ctx)
{
    (void)ctx;
    return now_ms();
}

static void op_sleep(void *ctx, uint32_t ms)
{
    TickType_t t = pdMS_TO_TICKS(ms);
    (void)ctx;
    vTaskDelay(t > 0 ? t : 1); /* at least one tick: never a busy yield loop */
}

static bool op_literal(void *ctx, const char *host, uint8_t *addr, size_t *addr_len)
{
    ip_addr_t a;
    (void)ctx;
    if (!ipaddr_aton(host, &a)) {
        return false;
    }
    memcpy(addr, &a, sizeof(a));
    *addr_len = sizeof(a);
    return true;
}

static bool op_dns_start(void *ctx, const char *host, uint32_t token)
{
    (void)ctx;
    (void)host; /* the tcpip thread reads the slot's own copy */
    return tcpip_callback(dns_start_cb, (void *)(uintptr_t)token) == ERR_OK;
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

static int op_tcp_start(void *ctx, const uint8_t *addr, size_t addr_len, uint16_t port)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    struct sockaddr_storage ss;
    socklen_t sl;
    ip_addr_t a;
    int fam, fd, flags;
    if (addr_len != sizeof(a)) {
        return -1;
    }
    memcpy(&a, addr, sizeof(a));
    fam = to_sockaddr(&a, port, &ss, &sl);
    fd = socket(fam, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return -1;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    s->fd = fd;
    if (connect(fd, (struct sockaddr *)&ss, sl) == 0) {
        return 0;
    }
    return errno == EINPROGRESS ? 1 : -1;
}

static int op_tcp_check(void *ctx)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    int err = 0;
    socklen_t el = sizeof(err);
    return getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0 ? 0 : -1;
}

static int op_tls_start(void *ctx, const char *host, uint16_t port)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    memset(&s->tls_cfg, 0, sizeof(s->tls_cfg));
    s->tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    s->tls_cfg.common_name = host;  /* SNI + certificate name check against the host, not the IP */
    s->tls_cfg.non_block = false;   /* the CONNECTING state then skips esp-tls' own select (cph_conn did it) */
    s->tls_cfg.timeout_ms = (int)s->io_slice_ms;
    s->tls_host = host;
    s->tls_port = port;
    s->tls_first_step = true;
    s->tls = esp_tls_init();
    if (s->tls == NULL) {
        return -1;
    }
    if (esp_tls_set_conn_sockfd(s->tls, s->fd) != ESP_OK) {
        return -1; /* the socket is still ours: st_close closes it */
    }
    s->fd_in_tls = true;
    return esp_tls_set_conn_state(s->tls, ESP_TLS_CONNECTING) == ESP_OK ? 0 : -1;
}

static void log_tls_error(cph_esp_stream_t *s)
{
    esp_tls_error_handle_t eh = NULL;
    int code = 0, flags = 0;
    if (esp_tls_get_error_handle(s->tls, &eh) == ESP_OK && eh != NULL) {
        (void)esp_tls_get_and_clear_last_error(eh, &code, &flags);
        ESP_LOGW(TAG, "TLS handshake with %s failed (0x%x, flags 0x%x)", s->tls_host, (unsigned)code, (unsigned)flags);
    }
}

/* esp-tls' own completion bookkeeping (dynamic buffers, conn_state DONE): mbedtls_ssl_handshake returns 0
 * at once when the handshake is over, so this call does no network I/O */
static int tls_finish(cph_esp_stream_t *s)
{
    int r = esp_tls_conn_new_async(s->tls_host, (int)strlen(s->tls_host), (int)s->tls_port, &s->tls_cfg, s->tls);
    if (r != 1) {
        log_tls_error(s);
        return -1;
    }
    return 1;
}

/*
 * One handshake step (review 3 #3). The first step goes through esp_tls_conn_new_async (creates the SSL
 * context with the bundle and SNI, then runs mbedtls_ssl_handshake once); later steps call
 * mbedtls_ssl_handshake on esp-tls' context directly, because only its return value says WHICH direction
 * mbedTLS waits for (esp_tls_conn_new_async folds WANT_READ / WANT_WRITE into "0"). After the first step
 * one direct call (non-blocking, no network wait) learns the direction.
 */
static int op_tls_step(void *ctx, cph_conn_dir_t *want)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    mbedtls_ssl_context *ssl;
    int r;
    if (s->tls_first_step) {
        s->tls_first_step = false;
        r = esp_tls_conn_new_async(s->tls_host, (int)strlen(s->tls_host), (int)s->tls_port, &s->tls_cfg, s->tls);
        if (r == 1) {
            return 1;
        }
        if (r < 0) {
            log_tls_error(s);
            return -1;
        }
    }
    ssl = (mbedtls_ssl_context *)esp_tls_get_ssl_context(s->tls);
    if (ssl == NULL) {
        return -1;
    }
    r = mbedtls_ssl_handshake(ssl);
    if (r == 0) {
        return tls_finish(s);
    }
    if (r == MBEDTLS_ERR_SSL_WANT_READ) {
        *want = CPH_CONN_WANT_READ;
        return 0;
    }
    if (r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        *want = CPH_CONN_WANT_WRITE;
        return 0;
    }
    ESP_LOGW(TAG, "TLS handshake with %s failed (mbedtls -0x%04x)", s->tls_host, (unsigned)-r);
    return -1;
}

static int op_wait(void *ctx, cph_conn_dir_t dir, uint32_t ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    return wait_fd(s->fd, dir == CPH_CONN_WANT_READ, ms);
}

static cph_conn_ops_t conn_ops(cph_esp_stream_t *s)
{
    cph_conn_ops_t o;
    o.now_ms = op_now;
    o.sleep_ms = op_sleep;
    o.parse_literal = op_literal;
    o.dns_start = op_dns_start;
    o.tcp_start = op_tcp_start;
    o.tcp_check = op_tcp_check;
    o.tls_start = op_tls_start;
    o.tls_step = op_tls_step;
    o.wait = op_wait;
    o.close = st_close;
    o.ctx = s;
    return o;
}

static cph_stream_err_t st_connect(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    cph_esp_stream_t *s = (cph_esp_stream_t *)ctx;
    cph_conn_ops_t o;
    if (host == NULL || port == 0 || timeout_ms == 0 || timeout_ms > (uint32_t)INT32_MAX || s->io_slice_ms < 10u ||
        s->io_slice_ms > 5000u) {
        return CPH_ST_BAD_ARG;
    }
    st_close(s);
    s->is_tls = tls;
    o = conn_ops(s);
    return cph_conn_connect(&s_pool, &o, &s->cache, host, port, tls, timeout_ms, s->io_slice_ms, &s->last);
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
        int w = wait_fd(s->fd, true, timeout_ms);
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
    w = wait_fd(s->fd, false, timeout_ms);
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
