#include "fake_transport.h"

#include <string.h>

#include "cph_internal.h"

static uint32_t fake_now(void *ctx)
{
    return *((fake_net_t *)ctx)->nowp;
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
    const fake_extra_t *x;
    static const fake_extra_t none = {0, 0, 0, 0, 0};
    size_t i, n;
    if (!cph_http_initialised(req, resp)) {
        f->uninitialised++;
        if (resp != NULL) {
            resp->err = CPH_TR_BAD_ARG;
        }
        return CPH_TR_BAD_ARG;
    }
    resp->http_status = 0;
    resp->body_len = 0;
    resp->truncated = false;
    resp->retry_after_ms = 0;
    resp->body[0] = '\0';
    if (f->calls < FAKE_MAX_CALLS) {
        f->timeouts[f->calls] = req->timeout_ms;
        f->body_lens[f->calls] = req->body_len;
        f->stalls[f->calls] = req->stall_timeout_ms;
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
    if (req->body_read != NULL) {
        /* pull the body in small odd pieces, like a socket writer would */
        size_t got = 0, step = f->pull_chunk != 0 ? f->pull_chunk : 7;
        while (got < req->body_len) {
            char tmp[4096];
            size_t want = req->body_len - got, r;
            if (want > step) {
                want = step;
            }
            if (want > sizeof(tmp)) {
                want = sizeof(tmp);
            }
            r = req->body_read(req->body_user, tmp, want);
            if (r == 0 || r > want) {
                resp->err = CPH_TR_IO;
                f->calls++;
                return resp->err;
            }
            if (got < FAKE_BODY_CAP - 1) {
                size_t c = r < FAKE_BODY_CAP - 1 - got ? r : FAKE_BODY_CAP - 1 - got;
                memcpy(f->body + got, tmp, c);
            }
            got += r;
        }
    } else {
        memcpy(f->body, req->body, n);
    }
    f->body[n] = '\0';
    f->body_len = n;
    if (f->calls >= f->step_count) {
        f->calls++;
        resp->err = CPH_TR_IO; /* unexpected extra call */
        return resp->err;
    }
    x = f->extras != NULL ? &f->extras[f->calls] : &none;
    s = &f->steps[f->calls++];
    if (s->elapsed_ms > req->timeout_ms) {
        *f->nowp += req->timeout_ms;
        resp->elapsed_ms = req->timeout_ms;
        resp->err = CPH_TR_TIMEOUT;
        return resp->err;
    }
    *f->nowp += s->elapsed_ms;
    resp->elapsed_ms = s->elapsed_ms;
    resp->err = s->err;
    if (s->err != CPH_TR_OK) {
        return resp->err;
    }
    resp->http_status = s->status;
    resp->retry_after_ms = s->retry_after_ms;
    if (s->body != NULL && resp->on_chunk != NULL && s->status >= 200 && s->status <= 299) {
        size_t bl = x->body_len != 0 ? x->body_len : strlen(s->body), off = 0, k = 0;
        while (off < bl) {
            size_t c = x->chunk == 0 ? bl : 1 + (x->chunk * 7919u + k * 31u) % (2 * x->chunk);
            if (c > bl - off) {
                c = bl - off;
            }
            if (x->stall_after_bytes != 0 && req->stall_timeout_ms != 0 && off + c > x->stall_after_bytes) {
                c = x->stall_after_bytes - off;
                if (c > 0 && !resp->on_chunk(resp->chunk_user, s->body + off, c)) {
                    resp->err = CPH_TR_ABORTED;
                    return resp->err;
                }
                *f->nowp += req->stall_timeout_ms;
                resp->body_len = x->stall_after_bytes;
                resp->err = CPH_TR_TIMEOUT;
                return resp->err;
            }
            if (x->fail_after_bytes != 0 && off + c > x->fail_after_bytes) {
                c = x->fail_after_bytes - off;
                if (c > 0 && !resp->on_chunk(resp->chunk_user, s->body + off, c)) {
                    resp->err = CPH_TR_ABORTED;
                    return resp->err;
                }
                resp->body_len = x->fail_after_bytes;
                resp->err = CPH_TR_IO;
                return resp->err;
            }
            if (!resp->on_chunk(resp->chunk_user, s->body + off, c)) {
                resp->err = CPH_TR_ABORTED;
                return resp->err;
            }
            f->chunks_delivered++;
            off += c;
            *f->nowp += x->chunk_gap_ms;
            k++;
        }
        resp->body_len = bl;
        return resp->err;
    }
    if (s->body != NULL) {
        size_t bl = x->body_len != 0 ? x->body_len : strlen(s->body);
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
    f->nowp = &f->now;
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
