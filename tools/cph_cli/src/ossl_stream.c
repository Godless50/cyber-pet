#define _POSIX_C_SOURCE 200809L

#include "ossl_stream.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

void ossl_stream_init(ossl_stream_t *s)
{
    memset(s, 0, sizeof(*s));
    s->fd = -1;
}

static void st_close(void *c)
{
    ossl_stream_t *s = (ossl_stream_t *)c;
    if (s->ssl != NULL) {
        (void)SSL_shutdown((SSL *)s->ssl);
        SSL_free((SSL *)s->ssl);
        s->ssl = NULL;
    }
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
}

void ossl_stream_free(ossl_stream_t *s)
{
    st_close(s);
    if (s->ctx != NULL) {
        SSL_CTX_free((SSL_CTX *)s->ctx);
        s->ctx = NULL;
    }
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static int wait_fd(int fd, short ev, uint32_t timeout_ms)
{
    struct pollfd p;
    int r;
    p.fd = fd;
    p.events = ev;
    p.revents = 0;
    do {
        r = poll(&p, 1, (int)timeout_ms);
    } while (r < 0 && errno == EINTR);
    return r;
}

static cph_stream_err_t tcp_connect(ossl_stream_t *s, const char *host, uint16_t port, uint32_t deadline)
{
    struct addrinfo hints, *res = NULL, *ai;
    char ports[8];
    cph_stream_err_t err = CPH_ST_CONNECT;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ports, sizeof(ports), "%u", (unsigned)port);
    if (getaddrinfo(host, ports, &hints, &res) != 0) {
        snprintf(s->last_error, sizeof(s->last_error), "cannot resolve %s", host);
        return CPH_ST_CONNECT;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol), r, soerr = 0;
        socklen_t sl = sizeof(soerr);
        int32_t left;
        if (fd < 0) {
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC); /* never inherited by a curl child (review 3 #12) */
        r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        left = (int32_t)(deadline - now_ms());
        if (r != 0 && errno == EINPROGRESS && left > 0 && wait_fd(fd, POLLOUT, (uint32_t)left) > 0 &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
            r = 0;
        }
        if (r == 0) {
            s->fd = fd;
            err = CPH_ST_OK;
            break;
        }
        if (left <= 0) {
            err = CPH_ST_TIMEOUT;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (err != CPH_ST_OK) {
        snprintf(s->last_error, sizeof(s->last_error), "cannot connect to %s:%u", host, (unsigned)port);
    }
    return err;
}

static cph_stream_err_t st_connect(void *c, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    ossl_stream_t *s = (ossl_stream_t *)c;
    uint32_t deadline = now_ms() + timeout_ms;
    cph_stream_err_t e;
    st_close(s);
    s->last_error[0] = '\0';
    e = tcp_connect(s, host, port, deadline);
    if (e != CPH_ST_OK || !tls) {
        return e;
    }
    if (s->ctx == NULL) {
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        if (ctx == NULL) {
            st_close(s);
            return CPH_ST_TLS;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
            SSL_CTX_free(ctx);
            st_close(s);
            return CPH_ST_TLS;
        }
        s->ctx = ctx;
    }
    s->ssl = SSL_new((SSL_CTX *)s->ctx);
    if (s->ssl == NULL || SSL_set_fd((SSL *)s->ssl, s->fd) != 1 ||
        SSL_set_tlsext_host_name((SSL *)s->ssl, host) != 1 || SSL_set1_host((SSL *)s->ssl, host) != 1) {
        st_close(s);
        return CPH_ST_TLS;
    }
    for (;;) {
        int r = SSL_connect((SSL *)s->ssl), err;
        int32_t left = (int32_t)(deadline - now_ms());
        if (r == 1) {
            return CPH_ST_OK;
        }
        err = SSL_get_error((SSL *)s->ssl, r);
        if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) && left > 0) {
            (void)wait_fd(s->fd, err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, (uint32_t)left);
            continue;
        }
        snprintf(s->last_error, sizeof(s->last_error), "TLS handshake failed: %s",
                 ERR_error_string(ERR_get_error(), NULL));
        st_close(s);
        return left <= 0 ? CPH_ST_TIMEOUT : CPH_ST_TLS;
    }
}

static cph_stream_err_t st_read(void *c, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms)
{
    ossl_stream_t *s = (ossl_stream_t *)c;
    *got = 0;
    if (s->fd < 0) {
        return CPH_ST_IO;
    }
    if (s->ssl == NULL) {
        ssize_t n;
        int w = wait_fd(s->fd, POLLIN, timeout_ms);
        if (w == 0) {
            return CPH_ST_TIMEOUT;
        }
        if (w < 0) {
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
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? CPH_ST_TIMEOUT : CPH_ST_IO;
    }
    {
        uint32_t deadline = now_ms() + timeout_ms;
        for (;;) {
            int n, err;
            int32_t left;
            if (SSL_pending((SSL *)s->ssl) <= 0) {
                left = (int32_t)(deadline - now_ms());
                if (wait_fd(s->fd, POLLIN, left > 0 ? (uint32_t)left : 0u) == 0) {
                    return CPH_ST_TIMEOUT;
                }
            }
            n = SSL_read((SSL *)s->ssl, buf, cap > 0x7FFFFFFF ? 0x7FFFFFFF : (int)cap);
            if (n > 0) {
                *got = (size_t)n;
                return CPH_ST_OK;
            }
            err = SSL_get_error((SSL *)s->ssl, n);
            if (err == SSL_ERROR_ZERO_RETURN) {
                return CPH_ST_CLOSED;
            }
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                if ((int32_t)(deadline - now_ms()) <= 0) {
                    return CPH_ST_TIMEOUT;
                }
                continue;
            }
            return err == SSL_ERROR_SYSCALL ? CPH_ST_CLOSED : CPH_ST_IO;
        }
    }
}

static cph_stream_err_t st_write(void *c, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    ossl_stream_t *s = (ossl_stream_t *)c;
    *written = 0;
    if (s->fd < 0) {
        return CPH_ST_IO;
    }
    if (wait_fd(s->fd, POLLOUT, timeout_ms) <= 0) {
        return CPH_ST_TIMEOUT;
    }
    if (s->ssl == NULL) {
        ssize_t n = send(s->fd, buf, len, MSG_NOSIGNAL);
        if (n > 0) {
            *written = (size_t)n;
            return CPH_ST_OK;
        }
        return (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) ? CPH_ST_TIMEOUT : CPH_ST_IO;
    }
    {
        int n = SSL_write((SSL *)s->ssl, buf, len > 0x7FFFFFFF ? 0x7FFFFFFF : (int)len), err;
        if (n > 0) {
            *written = (size_t)n;
            return CPH_ST_OK;
        }
        err = SSL_get_error((SSL *)s->ssl, n);
        return (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) ? CPH_ST_TIMEOUT : CPH_ST_IO;
    }
}

cph_stream_t ossl_stream_iface(ossl_stream_t *s)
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
    if (RAND_bytes(buf, (int)n) != 1) {
        /* RAND_bytes failing means no entropy source: refuse to continue with predictable masks */
        fprintf(stderr, "fatal: RAND_bytes failed\n");
        abort();
    }
}

cph_rng_t ossl_rng(void)
{
    cph_rng_t r;
    r.fill = rng_fill;
    r.ctx = NULL;
    return r;
}
