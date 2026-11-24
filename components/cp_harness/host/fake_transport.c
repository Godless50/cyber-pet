#include "fake_transport.h"

#include <string.h>

#include "cph_internal.h"

static uint32_t fake_now(void *ctx)
{
    return ((fake_net_t *)ctx)->now;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static cph_transport_err_t fake_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    fake_net_t *f = (fake_net_t *)ctx;
    const fake_step_t *s;
    size_t i, n;
    resp->http_status = 0;
    resp->body_len = 0;
    resp->truncated = false;
    resp->retry_after_ms = 0;
    resp->body[0] = '\0';
    if (f->calls < FAKE_MAX_CALLS) {
        f->timeouts[f->calls] = req->timeout_ms;
        copy_str(f->urls_by_call[f->calls], sizeof(f->urls_by_call[0]), req->url);
        f->urls_by_call_count = f->calls + 1;
    }
    copy_str(f->url, sizeof(f->url), req->url);
    f->header_count = req->header_count < 16 ? req->header_count : 16;
    f->secret_ptr = NULL;
    for (i = 0; i < f->header_count; i++) {
        copy_str(f->header_names[i], sizeof(f->header_names[i]), req->headers[i].name);
        copy_str(f->header_values[i], sizeof(f->header_values[i]), req->headers[i].value);
        f->header_secret[i] = req->headers[i].secret ? 1 : 0;
        if (req->headers[i].secret) {
            f->secret_ptr = req->headers[i].value;
            f->secret_len = strlen(req->headers[i].value);
        }
    }
    n = req->body_len < FAKE_BODY_CAP - 1 ? req->body_len : FAKE_BODY_CAP - 1;
    memcpy(f->body, req->body, n);
    f->body[n] = '\0';
    f->body_len = n;
    if (f->calls >= f->step_count) {
        f->calls++;
        resp->err = CPH_TR_IO; /* unexpected extra call */
        return resp->err;
    }
    s = &f->steps[f->calls++];
    if (s->elapsed_ms > req->timeout_ms) {
        f->now += req->timeout_ms;
        resp->elapsed_ms = req->timeout_ms;
        resp->err = CPH_TR_TIMEOUT;
        return resp->err;
    }
    f->now += s->elapsed_ms;
    resp->elapsed_ms = s->elapsed_ms;
    resp->err = s->err;
    if (s->err != CPH_TR_OK) {
        return resp->err;
    }
    resp->http_status = s->status;
    resp->retry_after_ms = s->retry_after_ms;
    if (s->body != NULL) {
        size_t bl = strlen(s->body);
        if (bl > resp->body_cap - 1) {
            bl = resp->body_cap - 1;
            resp->truncated = true;
        }
        memcpy(resp->body, s->body, bl);
        resp->body[bl] = '\0';
        resp->body_len = bl;
    }
    return resp->err;
}

void fake_init(fake_net_t *f, const fake_step_t *steps, size_t n)
{
    memset(f, 0, sizeof(*f));
    f->steps = steps;
    f->step_count = n;
    f->now = 1000;
}

cph_transport_t fake_transport(fake_net_t *f)
{
    cph_transport_t t;
    t.post = fake_post;
    t.ctx = f;
    return t;
}

cph_clock_t fake_clock(fake_net_t *f)
{
    cph_clock_t c;
    c.now_ms = fake_now;
    c.ctx = f;
    return c;
}

const char *fake_header(const fake_net_t *f, const char *name)
{
    size_t i;
    for (i = 0; i < f->header_count; i++) {
        if (cph_ascii_ieq(f->header_names[i], name)) {
            return f->header_values[i];
        }
    }
    return NULL;
}
