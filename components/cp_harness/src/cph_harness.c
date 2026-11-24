#include <string.h>

#include "cph_harness.h"
#include "cph_internal.h"
#include "cph_utf8.h"

#define URL_BUF_BYTES 320u
#define AUTH_BUF_BYTES 512u
#define RETRY_AFTER_SKIP_MAX_MS 60000u

const char *cph_canned_name(cph_canned_phrase_t p)
{
    switch (p) {
    case CPH_CANNED_NONE: return "none";
    case CPH_CANNED_NO_CONNECTION: return "no_connection";
    case CPH_CANNED_TOO_SLOW: return "too_slow";
    case CPH_CANNED_CONFUSED: return "confused";
    case CPH_CANNED_DODGE: return "dodge";
    case CPH_CANNED_BUSY: return "busy";
    case CPH_CANNED_BROKEN: return "broken";
    case CPH_CANNED_NOT_HEARD: return "not_heard";
    case CPH_CANNED_NO_VOICE: return "no_voice";
    }
    return "unknown";
}

void cph_harness_config_defaults(cph_harness_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->total_deadline_ms = 8000;
    cfg->min_attempt_ms = 700;
    cfg->breaker_threshold = 3;
    cfg->breaker_cooldown_ms = 30000;
    cfg->persona = NULL;
    cfg->limits = cph_contract_limits_default();
    cfg->history_budget_bytes = 0;
    cfg->history_max_pairs = 0;
    cfg->request_buf_bytes = 32768;
    cfg->response_buf_bytes = 16384;
}

static size_t text_buf_bytes(const cph_harness_config_t *cfg)
{
    /* also the OpenAI system-message scratch: static + "\n\n" + dynamic */
    size_t scratch = CPH_STATIC_PROMPT_MAX_BYTES + CPH_DYNAMIC_PROMPT_MAX_BYTES + 4u;
    return cfg->response_buf_bytes > scratch ? cfg->response_buf_bytes : scratch;
}

size_t cph_harness_workspace_size(const cph_harness_config_t *cfg)
{
    if (cfg == NULL) {
        return 0;
    }
    return CPH_STATIC_PROMPT_MAX_BYTES + CPH_DYNAMIC_PROMPT_MAX_BYTES + (CPH_USER_TEXT_MAX_BYTES + 1u) +
           CPH_PEOPLE_BLOCK_MAX_BYTES + (CPH_PEOPLE_BLOCK_MAX_BYTES + CPH_USER_TEXT_MAX_BYTES + 4u) +
           URL_BUF_BYTES + AUTH_BUF_BYTES + cfg->request_buf_bytes + cfg->response_buf_bytes + text_buf_bytes(cfg);
}

size_t cph_json_heap_bound(const cph_harness_config_t *cfg)
{
    /*
     * Parse phases (envelope, error body, contract): <= CPH_JSON_MAX_VALUES nodes (pre-checked), each
     * with at most one key and one value string; string bytes <= input length + 2 NULs per node.
     * Build phase: schema + request skeleton (< 256 nodes, strings referenced, not copied) plus the
     * parsed extra_body_json (<= CPH_JSON_MAX_VALUES nodes, <= 4096 bytes of text).
     */
    size_t node = sizeof(cJSON);
    size_t in = cfg != NULL ? cfg->response_buf_bytes : 0;
    size_t parse = (size_t)CPH_JSON_MAX_VALUES * (node + 2u) + in;
    size_t build = ((size_t)CPH_JSON_MAX_VALUES + 256u) * (node + 2u) + 4096u + 1024u;
    return parse > build ? parse : build;
}

static uint32_t now_ms(const cph_harness_t *h)
{
    return h->cfg.clock.now_ms(h->cfg.clock.ctx);
}

/* min(remaining, time left until the caller's absolute cap) */
static uint32_t cap_remaining(const cph_harness_t *h, uint32_t remaining)
{
    int32_t a;
    if (h->call_deadline_at == 0) {
        return remaining;
    }
    a = (int32_t)(h->call_deadline_at - now_ms(h));
    if (a <= 0) {
        return 0;
    }
    return (uint32_t)a < remaining ? (uint32_t)a : remaining;
}

void cph_stream_callbacks_init(cph_stream_callbacks_t *cb)
{
    memset(cb, 0, sizeof(*cb));
    cb->magic = CPH_STREAM_CB_MAGIC;
    cb->segmenter = cph_segmenter_defaults();
}

void cph_harness_set_deadline(cph_harness_t *h, uint32_t at)
{
    if (h != NULL) {
        h->call_deadline_at = at;
    }
}

bool cph_harness_history_replace_last(cph_harness_t *h, const char *spoken, size_t len)
{
    const char *u, *as;
    size_t ul, al, jl;
    char *user;
    cph_reply_t *r;
    static const char mark[] = ",\"interrupted\":true}";
    if (h == NULL || !h->initialised || spoken == NULL ||
        !cph_history_get(&h->history, cph_history_count(&h->history) - 1u, &u, &ul, &as, &al) ||
        ul > CPH_USER_TEXT_MAX_BYTES || ul >= h->cfg.request_buf_bytes || len > CPH_SPEECH_MAX_BYTES) {
        return false;
    }
    /* the user text is copied out of the history (the pop below releases its storage) into the idle
     * request buffer; the reply scratch lives in the harness, not on the stack */
    user = h->req_body;
    memcpy(user, u, ul);
    user[ul] = '\0';
    r = &h->hist_reply;
    cph_reply_reset(r);
    memcpy(r->speech, spoken, len);
    r->speech[len] = '\0';
    r->speech_len = (uint16_t)len;
    jl = cph_reply_to_json(r, h->text, text_buf_bytes(&h->cfg));
    if (jl < 2 || h->text[jl - 1] != '}' || jl - 1 + sizeof(mark) > text_buf_bytes(&h->cfg)) {
        return false;
    }
    memcpy(h->text + jl - 1, mark, sizeof(mark));
    jl = jl - 1 + sizeof(mark) - 1;
    (void)cph_history_pop_last(&h->history);
    return cph_history_push(&h->history, user, ul, h->text, jl);
}

cph_status_t cph_harness_init(cph_harness_t *h, const cph_harness_config_t *cfg)
{
    size_t i, need;
    char *w;
    if (h == NULL || cfg == NULL || cfg->magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    memset(h, 0, sizeof(*h));
    if (cfg->providers == NULL || cfg->provider_count == 0 || cfg->provider_count > CPH_MAX_PROVIDERS ||
        cfg->transport.post == NULL || cfg->clock.now_ms == NULL || cfg->total_deadline_ms < 500 ||
        cfg->total_deadline_ms > 120000 || cfg->breaker_threshold == 0 || cfg->request_buf_bytes < 2048 ||
        cfg->response_buf_bytes < 1024 || cfg->min_attempt_ms > cfg->total_deadline_ms) {
        return CPH_ERR_CONFIG;
    }
    for (i = 0; i < cfg->provider_count; i++) {
        if (cph_provider_validate(&cfg->providers[i]) != CPH_OK) {
            return CPH_ERR_CONFIG;
        }
    }
    need = cph_harness_workspace_size(cfg);
    if (cfg->workspace == NULL || cfg->workspace_bytes < need) {
        return CPH_ERR_NO_SPACE;
    }
    h->cfg = *cfg;
    h->cfg.limits = cph_contract_limits_sanitize(cfg->limits);
    for (i = 0; i < cfg->provider_count; i++) {
        h->providers[i] = cfg->providers[i];
    }
    w = (char *)cfg->workspace;
    h->static_prompt = w;
    w += CPH_STATIC_PROMPT_MAX_BYTES;
    h->dynamic_prompt = w;
    w += CPH_DYNAMIC_PROMPT_MAX_BYTES;
    h->user_text = w;
    w += CPH_USER_TEXT_MAX_BYTES + 1u;
    h->people = w;
    w += CPH_PEOPLE_BLOCK_MAX_BYTES;
    h->user_combined = w;
    w += CPH_PEOPLE_BLOCK_MAX_BYTES + CPH_USER_TEXT_MAX_BYTES + 4u;
    h->url = w;
    w += URL_BUF_BYTES;
    h->auth = w;
    w += AUTH_BUF_BYTES;
    h->req_body = w;
    w += cfg->request_buf_bytes;
    h->resp_body = w;
    w += cfg->response_buf_bytes;
    h->text = w;

    h->req.url = h->url;
    h->req.url_cap = URL_BUF_BYTES;
    h->req.auth_value = h->auth;
    h->req.auth_cap = AUTH_BUF_BYTES;
    h->req.body = h->req_body;
    h->req.body_cap = cfg->request_buf_bytes;
    h->req.scratch = h->text;
    h->req.scratch_cap = text_buf_bytes(cfg);
    h->req.scratch2 = h->user_combined;
    h->req.scratch2_cap = CPH_PEOPLE_BLOCK_MAX_BYTES + CPH_USER_TEXT_MAX_BYTES + 4u;

    h->static_len = cph_build_static_prompt(h->static_prompt, CPH_STATIC_PROMPT_MAX_BYTES, cfg->persona, &h->cfg.limits);
    if (h->static_len == 0) {
        return CPH_ERR_CONFIG;
    }
    cph_history_init(&h->history, cfg->history_budget_bytes, cfg->history_max_pairs);
    h->initialised = true;
    return CPH_OK;
}

void cph_harness_history_clear(cph_harness_t *h)
{
    if (h != NULL) {
        cph_history_clear(&h->history);
    }
}

const cph_history_t *cph_harness_history(const cph_harness_t *h)
{
    return h != NULL ? &h->history : NULL;
}

void cph_harness_wipe_secrets(cph_harness_t *h)
{
    if (h != NULL && h->auth != NULL) {
        cph_secure_zero(h->auth, AUTH_BUF_BYTES);
    }
}

static cph_status_t prepare_input(cph_harness_t *h, const cph_context_t *ctx, const char *user_text, size_t len)
{
    size_t i;
    if (user_text == NULL || len == 0 || len > CPH_USER_TEXT_MAX_BYTES || !cph_utf8_valid(user_text, len, NULL)) {
        return CPH_ERR_INPUT;
    }
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)user_text[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
    }
    if (i == len) {
        return CPH_ERR_INPUT; /* whitespace only */
    }
    memcpy(h->user_text, user_text, len);
    h->user_text[len] = '\0';
    if (ctx == NULL) {
        /* fail closed (review M3): no robot state known -> treated as "motion inhibited": the prompt says so
         * and the gate removes every motion step */
        cph_context_t *dc = &h->null_ctx;
        *dc = cph_context_default();
        dc->motion_inhibited = true;
        ctx = dc;
    }
    if (cph_build_dynamic_prompt(h->dynamic_prompt, CPH_DYNAMIC_PROMPT_MAX_BYTES, ctx) == 0) {
        return CPH_ERR_NO_SPACE; /* cannot happen: the block is sized for its worst case (test_prompt) */
    }
    (void)cph_build_people_block(h->people, CPH_PEOPLE_BLOCK_MAX_BYTES, ctx, &h->facts_dropped);
    h->ctx_lifted = ctx->lifted;
    h->ctx_inhibited = ctx->motion_inhibited;
    return CPH_OK;
}

static cph_status_t build_for(cph_harness_t *h, size_t index)
{
    cph_prompt_parts_t parts;
    cJSON *schema;
    cph_status_t st;
    const cph_provider_t *p = &h->providers[index];
    parts.static_prompt = h->static_prompt;
    parts.dynamic_prompt = h->dynamic_prompt;
    parts.history = &h->history;
    parts.user_text = h->user_text;
    parts.people_block = h->people;
    schema = (cJSON *)cph_contract_schema_create();
    if (schema == NULL) {
        return CPH_ERR_JSON;
    }
    st = p->adapter->build_request(&p->cfg, &parts, schema, &h->req);
    cJSON_Delete(schema);
    if (st != CPH_OK) {
        cph_harness_wipe_secrets(h);
    }
    return st;
}

cph_status_t cph_harness_build_request(cph_harness_t *h, size_t index, const cph_context_t *ctx,
                                       const char *user_text, size_t len, const cph_request_t **out)
{
    cph_status_t st;
    if (h == NULL || !h->initialised || out == NULL || index >= h->cfg.provider_count) {
        return CPH_ERR_ARG;
    }
    st = prepare_input(h, ctx, user_text, len);
    if (st != CPH_OK) {
        return st;
    }
    st = build_for(h, index);
    if (st != CPH_OK) {
        return st;
    }
    *out = &h->req;
    return CPH_OK;
}

cph_status_t cph_harness_build_stream_request(cph_harness_t *h, size_t index, const cph_context_t *ctx,
                                              const char *user_text, size_t len, const cph_request_t **out)
{
    cph_status_t st;
    if (h == NULL || !h->initialised || out == NULL || index >= h->cfg.provider_count) {
        return CPH_ERR_ARG;
    }
    st = prepare_input(h, ctx, user_text, len);
    if (st != CPH_OK) {
        return st;
    }
    h->req.stream = h->providers[index].cfg.stream;
    st = build_for(h, index);
    h->req.stream = false;
    if (st != CPH_OK) {
        return st;
    }
    *out = &h->req;
    return CPH_OK;
}

/* ---- policy ---- */

static bool retry_same(cph_outcome_t o)
{
    return o == CPH_OUT_INVALID_CONTRACT || o == CPH_OUT_PROTOCOL || o == CPH_OUT_NETWORK || o == CPH_OUT_HTTP_SERVER;
}

static bool counts_as_failure(cph_outcome_t o)
{
    return o != CPH_OUT_OK && o != CPH_OUT_REFUSED && o != CPH_OUT_BUILD_ERROR && o != CPH_OUT_SKIPPED_BREAKER &&
           o != CPH_OUT_SKIPPED_DEADLINE;
}

static bool time_reached(uint32_t now, uint32_t t)
{
    return (int32_t)(now - t) >= 0;
}

static void breaker_record(cph_harness_t *h, size_t i, cph_outcome_t o, uint32_t retry_after_ms, uint32_t now)
{
    cph_breaker_t *b = &h->breakers[i];
    if (o == CPH_OUT_OK) {
        b->consecutive_failures = 0;
        b->open = false;
        b->open_until_ms = 0;
        return;
    }
    if (!counts_as_failure(o)) {
        return;
    }
    if (b->consecutive_failures < 255u) {
        b->consecutive_failures++;
    }
    if (b->consecutive_failures >= h->cfg.breaker_threshold) {
        b->open = true;
        b->open_until_ms = now + h->cfg.breaker_cooldown_ms;
    }
    if (o == CPH_OUT_HTTP_RATE_LIMIT && retry_after_ms > 0) {
        uint32_t skip = retry_after_ms < RETRY_AFTER_SKIP_MAX_MS ? retry_after_ms : RETRY_AFTER_SKIP_MAX_MS;
        uint32_t until = now + skip;
        if (!b->open || time_reached(until, b->open_until_ms)) {
            b->open_until_ms = until;
        }
        b->open = true;
    }
}

static cph_attempt_t *new_attempt(cph_result_t *out, size_t provider, cph_outcome_t o)
{
    cph_attempt_t *a;
    if (out->attempt_count >= CPH_MAX_ATTEMPTS) {
        return NULL;
    }
    a = &out->attempts[out->attempt_count++];
    memset(a, 0, sizeof(*a));
    a->provider_index = (uint8_t)provider;
    a->outcome = o;
    return a;
}

static cph_canned_phrase_t choose_canned(const cph_result_t *out)
{
    bool refused = false, confused = false, broken = false, busy = false, network = false, slow = false;
    size_t i;
    for (i = 0; i < out->attempt_count; i++) {
        switch (out->attempts[i].outcome) {
        case CPH_OUT_REFUSED: refused = true; break;
        case CPH_OUT_INVALID_CONTRACT:
        case CPH_OUT_PROTOCOL:
        case CPH_OUT_TRUNCATED:
        case CPH_OUT_RESP_OVERFLOW: confused = true; break;
        case CPH_OUT_HTTP_AUTH:
        case CPH_OUT_HTTP_REQUEST:
        case CPH_OUT_BUILD_ERROR: broken = true; break;
        case CPH_OUT_HTTP_RATE_LIMIT:
        case CPH_OUT_HTTP_SERVER: busy = true; break;
        case CPH_OUT_NETWORK: network = true; break;
        case CPH_OUT_TIMEOUT:
        case CPH_OUT_SKIPPED_DEADLINE: slow = true; break;
        case CPH_OUT_SKIPPED_BREAKER:
        case CPH_OUT_OK:
        case CPH_OUT_COUNT: break;
        }
    }
    if (refused) {
        return CPH_CANNED_DODGE;
    }
    if (confused) {
        return CPH_CANNED_CONFUSED;
    }
    if (broken) {
        return CPH_CANNED_BROKEN;
    }
    if (busy) {
        return CPH_CANNED_BUSY;
    }
    if (network) {
        return CPH_CANNED_NO_CONNECTION;
    }
    if (slow) {
        return CPH_CANNED_TOO_SLOW;
    }
    return CPH_CANNED_NO_CONNECTION; /* everything skipped by open breakers */
}

void cph_canned_reply(cph_canned_phrase_t p, cph_reply_t *r)
{
    static const struct {
        cph_mood_t mood;
        cph_sfx_t sfx;
    } k_map[] = {
        {CPH_MOOD_NEUTRAL, CPH_SFX_NONE},   /* NONE */
        {CPH_MOOD_SAD, CPH_SFX_BEEP_SAD},   /* NO_CONNECTION */
        {CPH_MOOD_SLEEPY, CPH_SFX_HMM},     /* TOO_SLOW */
        {CPH_MOOD_CURIOUS, CPH_SFX_HMM},    /* CONFUSED */
        {CPH_MOOD_SLY, CPH_SFX_GIGGLE},     /* DODGE */
        {CPH_MOOD_SLEEPY, CPH_SFX_YAWN},    /* BUSY */
        {CPH_MOOD_SAD, CPH_SFX_BEEP_SAD},   /* BROKEN */
        {CPH_MOOD_CURIOUS, CPH_SFX_HMM},    /* NOT_HEARD */
        {CPH_MOOD_SAD, CPH_SFX_BEEP_SAD},   /* NO_VOICE */
    };
    const cph_mood_info_t *mi;
    size_t i = (size_t)p < sizeof(k_map) / sizeof(k_map[0]) ? (size_t)p : 0;
    cph_reply_reset(r);
    r->mood = k_map[i].mood;
    r->sfx = k_map[i].sfx;
    mi = cph_mood_info(r->mood);
    r->eye_r = mi->r;
    r->eye_g = mi->g;
    r->eye_b = mi->b;
}

static void fill_canned(cph_result_t *out)
{
    out->source = CPH_SRC_CANNED;
    out->provider_index = -1;
    out->provider_name = "";
    out->canned_phrase = choose_canned(out);
    cph_canned_reply(out->canned_phrase, &out->reply);
}

/* One HTTP attempt on provider i. Returns the outcome; fills a (may be NULL when the record is full). */
static cph_outcome_t run_attempt(cph_harness_t *h, size_t i, uint32_t timeout_ms, cph_result_t *out,
                                 cph_attempt_t *a, uint32_t *retry_after)
{
    const cph_provider_t *p = &h->providers[i];
    cph_http_request_t rq;
    cph_http_response_t rs;
    cph_parse_result_t pr;
    cph_outcome_t o;
    cph_transport_err_t te;
    uint32_t t0;
    cph_status_t st;

    *retry_after = 0;
    t0 = now_ms(h);
    st = build_for(h, i);
    if (st != CPH_OK) {
        if (a != NULL) {
            a->latency_ms = now_ms(h) - t0;
        }
        return CPH_OUT_BUILD_ERROR;
    }
    cph_http_request_init(&rq);
    rq.url = h->req.url;
    rq.headers = h->req.headers;
    rq.header_count = h->req.header_count;
    rq.body = h->req.body;
    rq.body_len = h->req.body_len;
    rq.timeout_ms = timeout_ms;
    rq.abs_deadline_at = h->call_deadline_at; /* the caller's absolute cap, callback time included */
    cph_http_response_init(&rs, NULL, 0);
    rs.body = h->resp_body;
    rs.body_cap = h->cfg.response_buf_bytes;
    h->resp_body[0] = '\0';
    te = h->cfg.transport.post(h->cfg.transport.ctx, &rq, &rs);
    cph_harness_wipe_secrets(h);
    if (rs.body_len >= rs.body_cap) {
        rs.body_len = rs.body_cap - 1u; /* defensive against a misbehaving transport */
    }
    h->resp_body[rs.body_len] = '\0';
    *retry_after = rs.retry_after_ms;

    memset(&pr, 0, sizeof(pr));
    pr.text = h->text;
    pr.text_cap = text_buf_bytes(&h->cfg);
    if (te == CPH_TR_TIMEOUT) {
        o = CPH_OUT_TIMEOUT;
    } else if (te == CPH_TR_BAD_ARG) {
        o = CPH_OUT_BUILD_ERROR;
    } else if (te != CPH_TR_OK) {
        o = CPH_OUT_NETWORK;
    } else if (rs.http_status >= 200 && rs.http_status <= 299 && rs.truncated) {
        o = CPH_OUT_RESP_OVERFLOW;
    } else {
        p->adapter->parse_response(&p->cfg, rs.http_status, h->resp_body, rs.body_len, &pr);
        o = pr.outcome;
    }
    if (o == CPH_OUT_OK) {
        cph_motion_gate_t gate;
        cph_contract_result_t cr;
        gate.lifted = h->ctx_lifted;
        gate.motion_inhibited = h->ctx_inhibited;
        cr = cph_contract_parse_gated(pr.text, pr.text_len, &h->cfg.limits, &gate, &out->reply);
        if (cr != CPH_CONTRACT_OK) {
            o = CPH_OUT_INVALID_CONTRACT;
        }
        if (a != NULL) {
            a->contract = cr;
            a->repairs = out->reply.repairs;
            a->steps_dropped = out->reply.steps_dropped;
        }
    }
    if (a != NULL) {
        a->outcome = o;
        a->latency_ms = now_ms(h) - t0;
        a->http_status = rs.http_status;
        a->usage = pr.usage;
        memcpy(a->error_type, pr.error_type, sizeof(a->error_type));
    }
    if (o == CPH_OUT_OK) {
        out->usage = pr.usage;
    }
    /* never leave key-derived or model text around longer than needed */
    cph_secure_zero(&pr.error_message, sizeof(pr.error_message));
    return o;
}

cph_status_t cph_harness_ask(cph_harness_t *h, const cph_context_t *ctx, const char *user_text, size_t len,
                             cph_result_t *out)
{
    uint32_t start, deadline_ms;
    size_t i;
    cph_status_t st;
    if (h == NULL || !h->initialised || out == NULL) {
        return CPH_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    cph_reply_reset(&out->reply);
    out->provider_index = -1;
    out->provider_name = "";
    st = prepare_input(h, ctx, user_text, len);
    if (st != CPH_OK) {
        return st;
    }
    start = now_ms(h);
    out->memory_facts_dropped = (uint8_t)(h->facts_dropped > 255u ? 255u : h->facts_dropped);
    deadline_ms = h->cfg.total_deadline_ms;

    for (i = 0; i < h->cfg.provider_count; i++) {
        cph_breaker_t *b = &h->breakers[i];
        uint8_t attempts_here, n;
        if (b->open && !time_reached(now_ms(h), b->open_until_ms)) {
            (void)new_attempt(out, i, CPH_OUT_SKIPPED_BREAKER);
            continue;
        }
        attempts_here = b->open ? 1u : h->providers[i].cfg.max_attempts; /* half-open: one probe */
        for (n = 0; n < attempts_here; n++) {
            uint32_t elapsed = now_ms(h) - start;
            uint32_t remaining = elapsed < deadline_ms ? deadline_ms - elapsed : 0;
            remaining = cap_remaining(h, remaining);
            uint32_t timeout, retry_after;
            cph_attempt_t *a;
            cph_outcome_t o;
            if (remaining < h->cfg.min_attempt_ms || remaining == 0) {
                (void)new_attempt(out, i, CPH_OUT_SKIPPED_DEADLINE);
                goto canned;
            }
            if (out->attempt_count >= CPH_MAX_ATTEMPTS) {
                goto canned;
            }
            timeout = h->providers[i].cfg.timeout_ms < remaining ? h->providers[i].cfg.timeout_ms : remaining;
            a = new_attempt(out, i, CPH_OUT_PROTOCOL);
            o = run_attempt(h, i, timeout, out, a, &retry_after);
            if (!(o == CPH_OUT_TIMEOUT && h->call_deadline_at != 0 &&
                  (int32_t)(now_ms(h) - h->call_deadline_at) >= 0)) {
                /* a timeout caused by the CALLER's cap (e.g. slow playback in the turn) is not the
                 * provider's failure */
                breaker_record(h, i, o, retry_after, now_ms(h));
            }
            if (o == CPH_OUT_OK) {
                size_t jl;
                out->source = CPH_SRC_LLM;
                out->provider_index = (int)i;
                out->provider_name = h->providers[i].cfg.name;
                out->canned_phrase = CPH_CANNED_NONE;
                out->total_ms = now_ms(h) - start;
                jl = cph_reply_to_json(&out->reply, h->text, text_buf_bytes(&h->cfg));
                if (jl > 0) {
                    (void)cph_history_push(&h->history, h->user_text, len, h->text, jl);
                }
                return CPH_OK;
            }
            if (!retry_same(o) || b->open) {
                break; /* no retry for this outcome, or the breaker just opened */
            }
        }
    }
canned:
    fill_canned(out);
    out->total_ms = now_ms(h) - start;
    return CPH_OK;
}

/* ======================= streaming ask (SSE) ======================= */

static bool stream_segment(void *user, const char *text, size_t len)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    uint32_t now = now_ms(st->h);
    bool keep = true;
    if (st->spoken_len + len <= CPH_SPEECH_MAX_BYTES) {
        memcpy(st->spoken + st->spoken_len, text, len);
        st->spoken_len += len;
        st->spoken[st->spoken_len] = '\0';
    }
    st->committed = true;
    if (st->attempt != NULL) {
        if (st->attempt->segments == 0) {
            st->attempt->ttfs_ms = now - st->t0;
            if (st->attempt->ttfs_ms == 0) {
                st->attempt->ttfs_ms = 1; /* 0 means "none" */
            }
        }
        st->attempt->segments++;
    }
    if (st->result->segments == 0) {
        st->result->first_segment_ms = now - st->ask_start;
    }
    st->result->segments++;
    if (!st->user_stopped && st->cb != NULL && st->cb->on_segment != NULL) {
        uint32_t c0 = now_ms(st->h);
        keep = st->cb->on_segment(st->cb->user, text, len, (uint32_t)(st->result->segments - 1u));
        st->cb_ms += now_ms(st->h) - c0; /* consumer time: not part of the provider's latency */
        if (!keep) {
            st->user_stopped = true;
        }
    }
    return keep;
}

static void stream_speech_bytes(void *user, const char *bytes, size_t len)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    cph_segmenter_feed(&st->seg, bytes, len);
}

static void stream_text(void *user, const char *text, size_t len)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    if (st->attempt != NULL && st->attempt->ttft_ms == 0) {
        st->attempt->ttft_ms = now_ms(st->h) - st->t0;
        if (st->attempt->ttft_ms == 0) {
            st->attempt->ttft_ms = 1;
        }
    }
    if (st->text_len + len >= st->text_cap) {
        st->text_overflow = true;
        return;
    }
    memcpy(st->h->text + st->text_len, text, len);
    st->text_len += len;
    st->h->text[st->text_len] = '\0';
    cph_jscan_feed(&st->scan, text, len);
    if (st->scan.speech_done && !st->seg.blocked) {
        cph_segmenter_finish(&st->seg);
    }
}

static bool stream_sse_event(void *user, const char *event, const char *data, size_t len)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    const cph_provider_t *p = &st->h->providers[st->attempt->provider_index];
    p->adapter->stream_event(&p->cfg, event, data, len, &st->sout);
    return !st->text_overflow;
}

static void stream_idle(void *user)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    uint32_t c0;
    if (st->cb == NULL || st->cb->on_idle == NULL) {
        return;
    }
    c0 = now_ms(st->h);
    st->cb->on_idle(st->cb->user);
    st->cb_ms += now_ms(st->h) - c0; /* consumer time, like on_segment */
}

static bool stream_chunk(void *user, const char *data, size_t len)
{
    cph_stream_state_t *st = (cph_stream_state_t *)user;
    return cph_sse_feed(&st->sse, data, len);
}

static void stream_reset(cph_stream_state_t *st, cph_harness_t *h, const cph_stream_callbacks_t *cb, cph_result_t *out,
                         cph_attempt_t *a)
{
    cph_segmenter_cfg_t sc = cb != NULL ? cb->segmenter : cph_segmenter_defaults();
    st->h = h;
    st->cb = cb;
    st->attempt = a;
    st->result = out;
    st->text_len = 0;
    st->text_cap = text_buf_bytes(&h->cfg);
    st->text_overflow = false;
    st->committed = false;
    st->cb_ms = 0;
    st->spoken_len = 0;
    st->spoken[0] = '\0';
    if (sc.min_chars == 0 && sc.max_chars == 0) {
        sc = cph_segmenter_defaults();
    }
    cph_sse_init(&st->sse, stream_sse_event, st);
    cph_jscan_init(&st->scan, stream_speech_bytes, st);
    cph_segmenter_init(&st->seg, &sc, &h->cfg.limits, stream_segment, st);
    memset(&st->sout, 0, sizeof(st->sout));
    st->sout.on_text = stream_text;
    st->sout.user = st;
    st->sout.outcome = CPH_OUT_PROTOCOL;
}

/* Delivers the part of the validated speech that was not spoken during streaming. */
static void stream_deliver_rest(cph_stream_state_t *st, const cph_reply_t *r)
{
    cph_segmenter_cfg_t sc = st->seg.cfg;
    cph_segmenter_t *g = &st->seg;
    size_t done = st->spoken_len;
    if (st->user_stopped || r->speech_len <= done) {
        return;
    }
    cph_segmenter_init(g, &sc, &st->h->cfg.limits, stream_segment, st);
    g->started = done > 0; /* keep the space that separates the rest from what was already said */
    g->out_bytes = done;
    g->out_chars = 0;
    {
        size_t chars = 0;
        (void)cph_utf8_valid(r->speech, done, &chars);
        g->out_chars = chars;
    }
    cph_segmenter_feed(g, r->speech + done, r->speech_len - done);
    cph_segmenter_finish(g);
}

/* One streamed attempt; mirrors run_attempt for classification. */
static cph_outcome_t run_stream_attempt(cph_harness_t *h, cph_stream_state_t *st, size_t i, uint32_t timeout_ms,
                                        cph_result_t *out, cph_attempt_t *a, const cph_stream_callbacks_t *cb,
                                        uint32_t *retry_after)
{
    const cph_provider_t *p = &h->providers[i];
    cph_http_request_t rq;
    cph_http_response_t rs;
    cph_parse_result_t pr;
    cph_outcome_t o;
    cph_transport_err_t te;
    cph_status_t bst;

    *retry_after = 0;
    stream_reset(st, h, cb, out, a);
    a->streamed = true;
    st->t0 = now_ms(h);
    h->req.stream = true;
    bst = build_for(h, i);
    h->req.stream = false;
    if (bst != CPH_OK) {
        a->latency_ms = now_ms(h) - st->t0;
        return CPH_OUT_BUILD_ERROR;
    }
    cph_http_request_init(&rq);
    rq.url = h->req.url;
    rq.headers = h->req.headers;
    rq.header_count = h->req.header_count;
    rq.body = h->req.body;
    rq.body_len = h->req.body_len;
    rq.timeout_ms = timeout_ms;
    rq.abs_deadline_at = h->call_deadline_at; /* the caller's absolute cap, callback time included */
    rq.stall_timeout_ms = p->cfg.stall_timeout_ms;
    cph_http_response_init(&rs, NULL, 0);
    rs.body = h->resp_body;
    rs.body_cap = h->cfg.response_buf_bytes;
    rs.on_chunk = stream_chunk;
    rs.chunk_user = st;
    rs.on_idle = (cb != NULL && cb->on_idle != NULL) ? stream_idle : NULL;
    h->resp_body[0] = '\0';
    te = h->cfg.transport.post(h->cfg.transport.ctx, &rq, &rs);
    cph_harness_wipe_secrets(h);
    if (rs.body_len >= rs.body_cap) {
        rs.body_len = rs.body_cap - 1u;
    }
    *retry_after = rs.retry_after_ms;
    memset(&pr, 0, sizeof(pr));
    pr.text = h->text;
    pr.text_cap = text_buf_bytes(&h->cfg);
    if (te == CPH_TR_TIMEOUT) {
        o = CPH_OUT_TIMEOUT;
    } else if (te == CPH_TR_BAD_ARG) {
        o = CPH_OUT_BUILD_ERROR;
    } else if (te == CPH_TR_ABORTED) {
        o = st->text_overflow ? CPH_OUT_RESP_OVERFLOW : CPH_OUT_PROTOCOL; /* SSE overflow / our abort */
    } else if (te != CPH_TR_OK) {
        o = CPH_OUT_NETWORK;
    } else if (rs.http_status < 200 || rs.http_status > 299) {
        h->resp_body[rs.body_len] = '\0';
        p->adapter->parse_response(&p->cfg, rs.http_status, h->resp_body, rs.body_len, &pr);
        o = pr.outcome;
    } else {
        (void)cph_sse_finish(&st->sse);
        if (st->text_overflow) {
            o = CPH_OUT_RESP_OVERFLOW;
        } else if (st->sout.done && !st->sout.got_stop) {
            o = st->sout.outcome == CPH_OUT_OK ? CPH_OUT_PROTOCOL : st->sout.outcome; /* error event / no stop */
        } else if (!st->sout.got_stop) {
            o = CPH_OUT_PROTOCOL; /* stream ended without a stop reason */
        } else {
            o = st->sout.outcome;
        }
        memcpy(pr.error_type, st->sout.error_type, sizeof(pr.error_type));
        pr.usage = st->sout.usage;
    }
    if (o == CPH_OUT_OK) {
        cph_motion_gate_t gate;
        cph_contract_result_t cr;
        gate.lifted = h->ctx_lifted;
        gate.motion_inhibited = h->ctx_inhibited;
        cr = cph_contract_parse_gated(h->text, st->text_len, &h->cfg.limits, &gate, &out->reply);
        a->contract = cr;
        if (cr != CPH_CONTRACT_OK) {
            o = CPH_OUT_INVALID_CONTRACT;
        } else if (st->spoken_len > out->reply.speech_len ||
                   memcmp(out->reply.speech, st->spoken, st->spoken_len) != 0) {
            out->speech_mismatch = true;
            o = CPH_OUT_INVALID_CONTRACT;
        } else {
            a->repairs = out->reply.repairs;
            a->steps_dropped = out->reply.steps_dropped;
        }
    }
    a->outcome = o;
    a->latency_ms = now_ms(h) - st->t0 - st->cb_ms; /* provider time; on_segment time excluded */
    a->consumer_ms = st->cb_ms;
    a->http_status = rs.http_status;
    a->usage = pr.usage;
    memcpy(a->error_type, pr.error_type, sizeof(a->error_type));
    if (o == CPH_OUT_OK) {
        out->usage = pr.usage;
    }
    cph_secure_zero(&pr.error_message, sizeof(pr.error_message));
    return o;
}

static void finish_partial(cph_harness_t *h, cph_stream_state_t *st, size_t i, uint32_t start, cph_result_t *out)
{
    size_t chars = 0;
    out->source = CPH_SRC_LLM;
    out->partial = true;
    out->provider_index = (int)i;
    out->provider_name = h->providers[i].cfg.name;
    out->canned_phrase = CPH_CANNED_NONE;
    cph_reply_reset(&out->reply);
    memcpy(out->reply.speech, st->spoken, st->spoken_len + 1);
    out->reply.speech_len = (uint16_t)st->spoken_len;
    (void)cph_utf8_valid(st->spoken, st->spoken_len, &chars);
    out->reply.speech_chars = (uint16_t)chars;
    out->total_ms = now_ms(h) - start;
    /* review L3: the robot DID say this - the next turn needs it as context. The assistant turn is the
     * canonical JSON of the partial reply (neutral, no motions) plus "interrupted": true, so the history
     * stays well-formed JSON in the contract's own shape and the model can see the answer was cut off. */
    if (st->spoken_len > 0) {
        size_t jl = cph_reply_to_json(&out->reply, h->text, text_buf_bytes(&h->cfg));
        static const char mark[] = ",\"interrupted\":true}";
        if (jl > 1 && h->text[jl - 1] == '}' && jl - 1 + sizeof(mark) <= text_buf_bytes(&h->cfg)) {
            memcpy(h->text + jl - 1, mark, sizeof(mark));
            jl = jl - 1 + sizeof(mark) - 1;
            (void)cph_history_push(&h->history, h->user_text, strlen(h->user_text), h->text, jl);
        }
    }
}

cph_status_t cph_harness_ask_stream(cph_harness_t *h, cph_stream_state_t *st, const cph_context_t *ctx,
                                    const char *user_text, size_t len, const cph_stream_callbacks_t *cb,
                                    cph_result_t *out)
{
    uint32_t start, deadline_ms;
    size_t i;
    cph_status_t s;
    if (h == NULL || !h->initialised || out == NULL || st == NULL || (cb != NULL && cb->magic != CPH_STREAM_CB_MAGIC)) {
        return CPH_ERR_ARG; /* a callbacks struct without cph_stream_callbacks_init(): refused, never called */
    }
    memset(out, 0, sizeof(*out));
    cph_reply_reset(&out->reply);
    out->provider_index = -1;
    out->provider_name = "";
    s = prepare_input(h, ctx, user_text, len);
    if (s != CPH_OK) {
        return s;
    }
    start = now_ms(h);
    out->memory_facts_dropped = (uint8_t)(h->facts_dropped > 255u ? 255u : h->facts_dropped);
    st->ask_start = start;
    deadline_ms = h->cfg.total_deadline_ms;
    for (i = 0; i < h->cfg.provider_count; i++) {
        cph_breaker_t *b = &h->breakers[i];
        uint8_t attempts_here, n;
        if (b->open && !time_reached(now_ms(h), b->open_until_ms)) {
            (void)new_attempt(out, i, CPH_OUT_SKIPPED_BREAKER);
            continue;
        }
        attempts_here = b->open ? 1u : h->providers[i].cfg.max_attempts;
        for (n = 0; n < attempts_here; n++) {
            uint32_t elapsed = now_ms(h) - start;
            uint32_t remaining = elapsed < deadline_ms ? deadline_ms - elapsed : 0;
            remaining = cap_remaining(h, remaining);
            uint32_t timeout, retry_after;
            cph_attempt_t *a;
            cph_outcome_t o;
            if (remaining < h->cfg.min_attempt_ms || remaining == 0) {
                (void)new_attempt(out, i, CPH_OUT_SKIPPED_DEADLINE);
                goto canned;
            }
            if (out->attempt_count >= CPH_MAX_ATTEMPTS) {
                goto canned;
            }
            timeout = h->providers[i].cfg.timeout_ms < remaining ? h->providers[i].cfg.timeout_ms : remaining;
            a = new_attempt(out, i, CPH_OUT_PROTOCOL);
            if (h->providers[i].cfg.stream) {
                o = run_stream_attempt(h, st, i, timeout, out, a, cb, &retry_after);
            } else {
                stream_reset(st, h, cb, out, a);
                o = run_attempt(h, i, timeout, out, a, &retry_after);
            }
            if (!(o == CPH_OUT_TIMEOUT && h->call_deadline_at != 0 &&
                  (int32_t)(now_ms(h) - h->call_deadline_at) >= 0)) {
                /* a timeout caused by the CALLER's cap (e.g. slow playback in the turn) is not the
                 * provider's failure */
                breaker_record(h, i, o, retry_after, now_ms(h));
            }
            if (o != CPH_OUT_OK && st->committed) {
                finish_partial(h, st, i, start, out); /* spoken segments stand, nothing replaces them */
                return CPH_OK;
            }
            if (o == CPH_OUT_OK) {
                size_t jl;
                stream_deliver_rest(st, &out->reply);
                out->source = CPH_SRC_LLM;
                out->provider_index = (int)i;
                out->provider_name = h->providers[i].cfg.name;
                out->canned_phrase = CPH_CANNED_NONE;
                out->total_ms = now_ms(h) - start;
                jl = cph_reply_to_json(&out->reply, h->text, text_buf_bytes(&h->cfg));
                if (jl > 0) {
                    (void)cph_history_push(&h->history, h->user_text, len, h->text, jl);
                }
                return CPH_OK;
            }
            if (!retry_same(o) || b->open) {
                break;
            }
        }
    }
canned:
    fill_canned(out);
    out->total_ms = now_ms(h) - start;
    return CPH_OK;
}
