#include <limits.h>
#include <string.h>

#include "cph_contract.h"
#include "cph_harness.h"
#include "cph_internal.h"
#include "cph_transport.h"
#include "cph_utf8.h"

const char *cph_status_name(cph_status_t s)
{
    switch (s) {
    case CPH_OK: return "ok";
    case CPH_ERR_ARG: return "bad_argument";
    case CPH_ERR_CONFIG: return "bad_config";
    case CPH_ERR_NO_SPACE: return "no_space";
    case CPH_ERR_INPUT: return "bad_input";
    case CPH_ERR_JSON: return "json_alloc";
    }
    return "unknown";
}

void cph_http_request_init(cph_http_request_t *r)
{
    memset(r, 0, sizeof(*r));
    r->magic = CPH_HTTP_REQ_MAGIC;
}

void cph_http_response_init(cph_http_response_t *r, char *body, size_t body_cap)
{
    memset(r, 0, sizeof(*r));
    r->magic = CPH_HTTP_RESP_MAGIC;
    r->body = body;
    r->body_cap = body_cap;
}

bool cph_http_initialised(const cph_http_request_t *req, const cph_http_response_t *resp)
{
    return req != NULL && resp != NULL && req->magic == CPH_HTTP_REQ_MAGIC && resp->magic == CPH_HTTP_RESP_MAGIC;
}

const char *cph_transport_err_name(cph_transport_err_t e)
{
    switch (e) {
    case CPH_TR_OK: return "ok";
    case CPH_TR_TIMEOUT: return "timeout";
    case CPH_TR_CONNECT: return "connect";
    case CPH_TR_TLS: return "tls";
    case CPH_TR_IO: return "io";
    case CPH_TR_NO_MEM: return "no_mem";
    case CPH_TR_BAD_ARG: return "bad_arg";
    case CPH_TR_ABORTED: return "aborted";
    }
    return "unknown";
}

uint32_t cph_parse_retry_after_ms(const char *value, size_t len)
{
    size_t i = 0;
    uint32_t secs = 0;
    bool any = false;
    if (value == NULL) {
        return 0;
    }
    while (i < len && (value[i] == ' ' || value[i] == '\t')) {
        i++;
    }
    while (i < len && value[i] >= '0' && value[i] <= '9') {
        any = true;
        if (secs > 86400u) {
            secs = 86400u; /* clamp absurd values, keep scanning */
        } else {
            secs = secs * 10u + (uint32_t)(value[i] - '0');
        }
        i++;
    }
    while (i < len && (value[i] == ' ' || value[i] == '\t' || value[i] == '\r' || value[i] == '\n')) {
        i++;
    }
    if (!any || i != len) {
        return 0; /* HTTP-date or garbage: unknown */
    }
    if (secs > 86400u) {
        secs = 86400u;
    }
    return secs * 1000u;
}

void cph_secure_zero(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;
    if (p == NULL) {
        return;
    }
    while (n-- > 0) {
        *v++ = 0;
    }
}

/* ---- sbuf ---- */

void cph_sbuf_init(cph_sbuf_t *b, char *buf, size_t cap)
{
    b->buf = buf;
    b->cap = cap;
    b->len = 0;
    b->overflow = (buf == NULL || cap == 0);
    if (!b->overflow) {
        buf[0] = '\0';
    }
}

void cph_sbuf_putn(cph_sbuf_t *b, const char *s, size_t n)
{
    if (b->overflow || s == NULL) {
        return;
    }
    if (n >= b->cap - b->len) {
        b->overflow = true;
        return;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

void cph_sbuf_put(cph_sbuf_t *b, const char *s)
{
    if (s != NULL) {
        cph_sbuf_putn(b, s, strlen(s));
    }
}

void cph_sbuf_putc(cph_sbuf_t *b, char c)
{
    cph_sbuf_putn(b, &c, 1);
}

void cph_sbuf_put_uint(cph_sbuf_t *b, uint32_t v)
{
    char tmp[12];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0 && n < sizeof(tmp));
    while (n > 0) {
        cph_sbuf_putc(b, tmp[--n]);
    }
}

void cph_sbuf_put_int(cph_sbuf_t *b, int32_t v)
{
    if (v < 0) {
        cph_sbuf_putc(b, '-');
        cph_sbuf_put_uint(b, (uint32_t)(-(int64_t)v));
    } else {
        cph_sbuf_put_uint(b, (uint32_t)v);
    }
}

size_t cph_sbuf_finish(cph_sbuf_t *b)
{
    if (b->overflow) {
        if (b->buf != NULL && b->cap > 0) {
            b->buf[0] = '\0';
        }
        return 0;
    }
    return b->len;
}

void cph_copy_clipped(char *dst, size_t cap, const char *src, size_t src_len)
{
    size_t n;
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    n = src_len < cap - 1 ? src_len : cap - 1;
    /* back off to a code point boundary (works for any input: stops at a non-continuation byte) */
    if (n < src_len) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

bool cph_ascii_ieq(const char *a, const char *b)
{
    return cph_ascii_ieq_n(a, strlen(a), b);
}

bool cph_ascii_ieq_n(const char *a, size_t alen, const char *b)
{
    size_t i;
    for (i = 0; i < alen; i++) {
        if (b[i] == '\0' || ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return b[alen] == '\0';
}

/* ---- JSON scanning ---- */

/* Scans from t[0] == '{' to the matching '}'. Returns the object length or 0 if unbalanced. */
/* Length of the balanced [...] value starting at t[0] (strings respected), 0 if it never closes. */
static size_t balanced_array_len(const char *t, size_t len)
{
    size_t i;
    unsigned depth = 0;
    bool in_str = false;
    for (i = 0; i < len; i++) {
        char c = t[i];
        if (in_str) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (depth == 0) {
                return 0;
            }
            if (--depth == 0) {
                return i + 1;
            }
        }
    }
    return 0;
}

static size_t balanced_object_len(const char *t, size_t len)
{
    size_t i;
    unsigned depth = 0;
    bool in_str = false;
    for (i = 0; i < len; i++) {
        char c = t[i];
        if (in_str) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (depth == 0) {
                return 0;
            }
            depth--;
            if (depth == 0) {
                return c == '}' ? i + 1 : 0;
            }
        }
    }
    return 0;
}

bool cph_json_within_limits(const char *t, size_t len, unsigned max_depth, unsigned max_values)
{
    size_t i;
    unsigned depth = 0;
    unsigned values = 1;
    bool in_str = false;
    for (i = 0; i < len; i++) {
        char c = t[i];
        if (in_str) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) {
                return false;
            }
            values++; /* a container may hold one value without any comma */
        } else if (c == '}' || c == ']') {
            if (depth > 0) {
                depth--;
            }
        } else if (c == ',') {
            values++;
        }
        if (values > max_values) {
            return false;
        }
    }
    return !in_str;
}

static bool only_ws(const char *t, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        if (t[i] != ' ' && t[i] != '\t' && t[i] != '\r' && t[i] != '\n') {
            return false;
        }
    }
    return true;
}

/* true when the candidate at t[i..i+olen) is surrounded by other text (not the whole document) */
static bool is_wrapped(const char *t, size_t i, size_t olen, size_t len)
{
    return !(only_ws(t, i) && only_ws(t + i + olen, len - i - olen));
}

/*
 * Extraction repair (review M2): only objects that START at a top-level position of the text are
 * candidates - the scan never looks inside the span of an earlier candidate (balanced braces, strings
 * respected), so an object nested in a broken outer document (e.g. a `thought` object inside a document
 * with a trailing comma) can never be taken for the reply. *sole: the accepted object is the only
 * top-level JSON value in the text (no other '{' / '[' outside its span); the contract releases motions
 * from an extracted object only when it is sole.
 */
cJSON *cph_json_parse_object_in_text(const char *t, size_t len, bool *wrapped, bool *too_complex, bool *sole)
{
    size_t i = 0;
    unsigned candidates = 0;
    bool other_value = false;
    *wrapped = false;
    *too_complex = false;
    *sole = false;
    if (t == NULL) {
        return NULL;
    }
    while (i < len && candidates < 8u) {
        size_t olen;
        cJSON *root;
        if (t[i] == '[') {
            size_t alen = balanced_array_len(t + i, len - i);
            other_value = true;
            if (alen == 0) {
                return NULL; /* unbalanced: everything after it is inside its span */
            }
            i += alen;
            continue;
        }
        if (t[i] != '{') {
            i++;
            continue;
        }
        candidates++;
        olen = balanced_object_len(t + i, len - i);
        if (olen == 0) {
            return NULL; /* unbalanced: the rest of the text lies inside this candidate */
        }
        if (!cph_json_within_limits(t + i, olen, CPH_JSON_MAX_DEPTH, CPH_JSON_MAX_VALUES)) {
            *too_complex = true;
            other_value = true;
            i += olen; /* skip its whole span */
            continue;
        }
        root = cJSON_ParseWithLengthOpts(t + i, olen, NULL, 0);
        if (root == NULL || !cJSON_IsObject(root) ||
            (is_wrapped(t, i, olen, len) && cJSON_GetObjectItemCaseSensitive(root, "speech_ru") == NULL)) {
            /* not an object, or (in surrounding text) an object that is not a reply at all (an example /
             * decoy without speech_ru): skipped together with its whole span */
            cJSON_Delete(root);
            other_value = true;
            i += olen;
            continue;
        }
        *wrapped = !(only_ws(t, i) && only_ws(t + i + olen, len - i - olen));
        *too_complex = false;
        *sole = !other_value && memchr(t + i + olen, '{', len - i - olen) == NULL &&
                memchr(t + i + olen, '[', len - i - olen) == NULL;
        return root;
    }
    return NULL;
}

cJSON *cph_json_parse_limited(const char *t, size_t len, bool *too_complex)
{
    *too_complex = false;
    if (t == NULL || len == 0) {
        return NULL;
    }
    if (!cph_json_within_limits(t, len, CPH_JSON_MAX_DEPTH, CPH_JSON_MAX_VALUES)) {
        *too_complex = true;
        return NULL;
    }
    return cJSON_ParseWithLength(t, len);
}

size_t cph_json_print(const cJSON *item, char *buf, size_t cap)
{
    int icap;
    if (item == NULL || buf == NULL || cap < 2) {
        return 0;
    }
    /* cJSON's docs ask for 5 spare bytes of safety margin. */
    if (cap <= 5) {
        return 0;
    }
    icap = cap - 5 > (size_t)INT_MAX ? INT_MAX : (int)(cap - 5);
    if (!cJSON_PrintPreallocated((cJSON *)item, buf, icap, 0)) {
        buf[0] = '\0';
        return 0;
    }
    return strlen(buf);
}

bool cph_json_get_u32(const cJSON *obj, const char *key, uint32_t *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    double d;
    if (!cJSON_IsNumber(it)) {
        return false;
    }
    d = it->valuedouble;
    if (!(d >= 0.0)) {
        *out = 0;
    } else if (d >= 4294967295.0) {
        *out = UINT32_MAX;
    } else {
        *out = (uint32_t)d;
    }
    return true;
}

const char *cph_json_get_str(const cJSON *obj, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(it) ? it->valuestring : NULL;
}

void cph_redact_secret(char *s, const char *secret)
{
    size_t n, m, i;
    const size_t min_run = 6;
    if (s == NULL || secret == NULL) {
        return;
    }
    n = strlen(s);
    m = strlen(secret);
    if (m < min_run) {
        return;
    }
    i = 0;
    while (i + min_run <= n) {
        size_t best = 0;
        size_t j;
        for (j = 0; j + min_run <= m; j++) {
            size_t k = 0;
            while (i + k < n && j + k < m && s[i + k] == secret[j + k]) {
                k++;
            }
            if (k > best) {
                best = k;
            }
        }
        if (best >= min_run) {
            memset(s + i, '*', best);
            i += best;
        } else {
            i++;
        }
    }
}

void cph_parse_error_body(const cph_provider_cfg_t *cfg, const char *body, size_t len, cph_parse_result_t *out)
{
    bool too_complex;
    cJSON *root = cph_json_parse_limited(body, len, &too_complex);
    const cJSON *err;
    const char *type = NULL;
    const char *msg = NULL;
    out->error_type[0] = '\0';
    out->error_message[0] = '\0';
    if (root == NULL) {
        return;
    }
    err = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (cJSON_IsObject(err)) {
        type = cph_json_get_str(err, "type");
        if (type == NULL) {
            type = cph_json_get_str(err, "code");
        }
        msg = cph_json_get_str(err, "message");
    } else if (cJSON_IsString(err)) {
        msg = err->valuestring;
    } else {
        msg = cph_json_get_str(root, "message");
    }
    if (type != NULL) {
        cph_copy_clipped(out->error_type, sizeof(out->error_type), type, strlen(type));
    }
    if (msg != NULL) {
        cph_copy_clipped(out->error_message, sizeof(out->error_message), msg, strlen(msg));
    }
    cJSON_Delete(root);
    if (cfg != NULL && cfg->api_key != NULL) {
        cph_redact_secret(out->error_type, cfg->api_key);
        cph_redact_secret(out->error_message, cfg->api_key);
    }
}

cph_outcome_t cph_classify_http_status(int status)
{
    if (status == 401 || status == 403) {
        return CPH_OUT_HTTP_AUTH;
    }
    if (status == 429) {
        return CPH_OUT_HTTP_RATE_LIMIT;
    }
    if (status == 408 || (status >= 500 && status <= 599)) {
        return CPH_OUT_HTTP_SERVER;
    }
    if (status >= 200 && status <= 299) {
        return CPH_OUT_OK;
    }
    if (status <= 0) {
        return CPH_OUT_PROTOCOL;
    }
    return CPH_OUT_HTTP_REQUEST; /* 1xx, 3xx (redirects are not followed), other 4xx, > 599 */
}

void cph_parse_result_reset(cph_parse_result_t *out)
{
    out->outcome = CPH_OUT_PROTOCOL;
    out->text_len = 0;
    if (out->text != NULL && out->text_cap > 0) {
        out->text[0] = '\0';
    }
    memset(&out->usage, 0, sizeof(out->usage));
    out->error_type[0] = '\0';
    out->error_message[0] = '\0';
}

bool cph_parse_result_set_text(cph_parse_result_t *out, const char *text, size_t len)
{
    if (out->text == NULL || len >= out->text_cap) {
        return false;
    }
    memcpy(out->text, text, len);
    out->text[len] = '\0';
    out->text_len = len;
    return true;
}

bool cph_build_url(char *dst, size_t cap, const char *base, const char *path)
{
    cph_sbuf_t b;
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        blen--;
    }
    cph_sbuf_init(&b, dst, cap);
    cph_sbuf_putn(&b, base, blen);
    if (path[0] != '/') {
        cph_sbuf_putc(&b, '/');
    }
    cph_sbuf_put(&b, path);
    return cph_sbuf_finish(&b) != 0;
}

bool cph_merge_extra_body(cJSON *root, const char *extra_json)
{
    bool too_complex;
    cJSON *extra;
    if (extra_json == NULL || extra_json[0] == '\0') {
        return true;
    }
    extra = cph_json_parse_limited(extra_json, strlen(extra_json), &too_complex);
    if (!cJSON_IsObject(extra)) {
        cJSON_Delete(extra);
        return false;
    }
    while (extra->child != NULL) {
        cJSON *item = cJSON_DetachItemViaPointer(extra, extra->child);
        char key[128];
        size_t klen;
        /* cJSON's replace frees item->string before duplicating the key, so work on a copy */
        if (item->string == NULL || (klen = strlen(item->string)) >= sizeof(key)) {
            cJSON_Delete(item);
            cJSON_Delete(extra);
            return false;
        }
        memcpy(key, item->string, klen + 1);
        if (cJSON_GetObjectItemCaseSensitive(root, key) != NULL) {
            if (!cJSON_ReplaceItemInObjectCaseSensitive(root, key, item)) {
                cJSON_Delete(item);
                cJSON_Delete(extra);
                return false;
            }
        } else if (!cJSON_AddItemToObject(root, key, item)) {
            cJSON_Delete(item);
            cJSON_Delete(extra);
            return false;
        }
    }
    cJSON_Delete(extra);
    return true;
}

bool cph_req_add_header(cph_request_t *req, const char *name, const char *value, bool secret)
{
    if (req->header_count >= CPH_MAX_HEADERS) {
        return false;
    }
    req->headers[req->header_count].name = name;
    req->headers[req->header_count].value = value;
    req->headers[req->header_count].secret = secret;
    req->header_count++;
    return true;
}

bool cph_req_add_extra_headers(cph_request_t *req, const cph_provider_cfg_t *cfg)
{
    size_t i;
    for (i = 0; i < cfg->extra_header_count; i++) {
        const cph_header_t *x = &cfg->extra_headers[i];
        if (!cph_req_add_header(req, x->name, x->value, x->secret)) {
            return false;
        }
    }
    return true;
}

cph_status_t cph_req_print_body(cph_request_t *req, const cJSON *root)
{
    size_t n = cph_json_print(root, req->body, req->body_cap);
    if (n == 0) {
        req->body_len = 0;
        return CPH_ERR_NO_SPACE;
    }
    req->body_len = n;
    return CPH_OK;
}

bool cph_add_schema_ref(cJSON *obj, const void *schema)
{
    const cJSON *s = (const cJSON *)schema;
    cJSON *ref;
    if (obj == NULL || !cJSON_IsObject(s)) {
        return false;
    }
    ref = cJSON_CreateObjectReference(s->child);
    if (ref == NULL) {
        return false;
    }
    if (!cJSON_AddItemToObjectCS(obj, "schema", ref)) {
        cJSON_Delete(ref);
        return false;
    }
    return true;
}
