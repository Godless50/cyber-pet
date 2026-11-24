/*
 * cph_cli - try the CyberPet AI harness (LLM + speech) against real providers from a PC.
 *
 *   cph_cli -c CONFIG ask "текст" [--stream]
 *   cph_cli -c CONFIG bench --n 100 --prompts prompts.txt [--stream]
 *   cph_cli -c CONFIG dump-request ["текст"] [--stream]
 *   cph_cli -c CONFIG stt FILE.wav|FILE.raw
 *   cph_cli -c CONFIG stt-live FILE.wav [--fast]
 *   cph_cli -c CONFIG tts "текст" --out reply.wav
 *   cph_cli -c CONFIG turn FILE.wav --out reply.wav [--live] [--fast] [--stream]
 *   cph_cli -c CONFIG bench-turn --n N --audio FILE.wav [--live] [--fast] [--stream]
 *
 * Links the same portable core as the firmware (components/cp_harness); only the I/O differs
 * (system curl for HTTPS, OpenSSL sockets for the live WebSocket). --stream: the LLM answer is streamed
 * (SSE) and every sentence is spoken (TTS on a second curl transport) while the LLM stream is open.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "cli_config.h"
#include "cph_dialog.h"
#include "cph_harness.h"
#include "curl_transport.h"
#include "ossl_stream.h"

#define BENCH_MAX_N 10000
#define PROMPTS_MAX 1000
#define AUDIO_MAX_BYTES (16u * 1024u * 1024u)

static void usage(void)
{
    fprintf(stderr,
            "usage:\n"
            "  cph_cli -c CONFIG ask \"TEXT\" [--stream]\n"
            "  cph_cli -c CONFIG bench --n N --prompts FILE [--stream]\n"
            "  cph_cli -c CONFIG dump-request [\"TEXT\"] [--stream]\n"
            "  cph_cli -c CONFIG stt FILE.wav|FILE.raw\n"
            "  cph_cli -c CONFIG stt-live FILE.wav [--fast]\n"
            "  cph_cli -c CONFIG tts \"TEXT\" --out FILE.wav [--ws]\n"
            "  cph_cli -c CONFIG turn FILE.wav --out FILE.wav [--live] [--fast] [--stream [--tts-ws]]\n"
            "  cph_cli -c CONFIG bench-turn --n N --audio FILE.wav [--live] [--fast] [--stream [--tts-ws]]\n"
            "API keys are read from the environment variables named by \"key_env\" in CONFIG.\n"
            "Audio: 16-bit PCM WAV (or raw PCM16 LE) at the configured sample rate, mono.\n");
}

typedef struct {
    cli_config_t cfg;
    curl_transport_t curl;
    curl_transport_t curl_tts; /* TTS has its own transport: it runs inside the LLM stream's callback */
    ossl_stream_t ossl;
    ossl_stream_t ossl_tts;    /* the TTS WebSocket has its own connection */
    cph_tts_ws_t *tws;
    bool tts_ws_mode;          /* --tts-ws / --ws */
    cph_stream_state_t *stream_state;
    cph_harness_t h;
    void *ws;
    cph_result_t res;
    cph_stt_t stt;
    cph_tts_t tts;
    cph_stt_stream_t live;
    cph_dialog_result_t turn;
    bool harness_ok, stt_ok, tts_ok;
} app_t;

static app_t g_app;

static int app_init(app_t *a, const char *config_path, int need_keys)
{
    char err[256];
    cph_harness_config_t hc;
    cph_status_t st;
    size_t i;
    if (cli_config_load(&a->cfg, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "config error: %s\n", err);
        return -1;
    }
    for (i = 0; i < a->cfg.provider_count; i++) {
        if (!a->cfg.key_present[i] && a->cfg.key_env[i] != NULL) {
            if (need_keys) {
                fprintf(stderr, "warning: provider \"%s\": environment variable %s is not set\n",
                        a->cfg.providers[i].cfg.name, a->cfg.key_env[i]);
            } else {
                a->cfg.providers[i].cfg.api_key = "KEY_NOT_SET";
            }
        }
    }
    for (i = 0; i < 4; i++) {
        const char **slot = i == 0 ? &a->cfg.stt.api_key
                                   : (i == 1 ? &a->cfg.live.api_key : (i == 2 ? &a->cfg.tts.api_key : &a->cfg.tts_ws.api_key));
        bool present = (i == 0 && a->cfg.has_stt) || (i == 1 && a->cfg.has_live) || (i == 2 && a->cfg.has_tts) ||
                       (i == 3 && a->cfg.has_tts_ws);
        if (present && a->cfg.speech_key_env[i] != NULL && (*slot == NULL || (*slot)[0] == '\0')) {
            if (need_keys) {
                fprintf(stderr, "warning: environment variable %s is not set\n", a->cfg.speech_key_env[i]);
            } else {
                *slot = "KEY_NOT_SET";
            }
        }
    }
    curl_transport_init(&a->curl);
    curl_transport_init(&a->curl_tts);
    ossl_stream_init(&a->ossl);
    ossl_stream_init(&a->ossl_tts);
    a->stream_state = (cph_stream_state_t *)calloc(1, sizeof(cph_stream_state_t));
    a->tws = (cph_tts_ws_t *)calloc(1, sizeof(cph_tts_ws_t));
    if (a->stream_state == NULL || a->tws == NULL) {
        fprintf(stderr, "out of memory\n");
        return -1;
    }
    if (a->cfg.provider_count > 0) {
        cph_harness_config_defaults(&hc);
        hc.providers = a->cfg.providers;
        hc.provider_count = a->cfg.provider_count;
        hc.transport = curl_transport_iface(&a->curl);
        hc.clock = monotonic_clock();
        hc.total_deadline_ms = a->cfg.total_deadline_ms;
        hc.min_attempt_ms = a->cfg.min_attempt_ms;
        hc.breaker_threshold = a->cfg.breaker_threshold;
        hc.breaker_cooldown_ms = a->cfg.breaker_cooldown_ms;
        hc.persona = a->cfg.persona;
        hc.workspace_bytes = cph_harness_workspace_size(&hc);
        a->ws = malloc(hc.workspace_bytes);
        if (a->ws == NULL) {
            fprintf(stderr, "out of memory\n");
            return -1;
        }
        hc.workspace = a->ws;
        st = cph_harness_init(&a->h, &hc);
        if (st != CPH_OK) {
            fprintf(stderr, "harness init failed: %s (check base_url https://, model, header values, extra_body)\n",
                    cph_status_name(st));
            return -1;
        }
        a->harness_ok = true;
    }
    if (a->cfg.has_stt) {
        st = cph_stt_init(&a->stt, a->cfg.stt_adapter, &a->cfg.stt, curl_transport_iface(&a->curl), monotonic_clock(),
                          a->cfg.stt_deadline_ms);
        if (st != CPH_OK) {
            fprintf(stderr, "stt config rejected: %s\n", cph_status_name(st));
            return -1;
        }
        a->stt_ok = true;
    }
    if (a->cfg.has_live && cph_stt_stream_cfg_validate(&a->cfg.live) != CPH_OK) {
        fprintf(stderr, "stt_live config rejected\n");
        return -1;
    }
    if (a->cfg.has_tts_ws && cph_tts_ws_cfg_validate(&a->cfg.tts_ws) != CPH_OK) {
        fprintf(stderr, "tts_ws config rejected (voice_id / model_id tokens, schedule 50..500, tls)\n");
        return -1;
    }
    if (a->cfg.has_tts) {
        st = cph_tts_init(&a->tts, a->cfg.tts_adapter, &a->cfg.tts, curl_transport_iface(&a->curl_tts),
                          monotonic_clock(), a->cfg.tts_deadline_ms);
        if (st != CPH_OK) {
            fprintf(stderr, "tts config rejected: %s (voice_id set? text limits?)\n", cph_status_name(st));
            return -1;
        }
        a->tts_ok = true;
    }
    return 0;
}

static void app_free(app_t *a)
{
    if (a->ws != NULL) {
        cph_secure_zero(a->ws, cph_harness_workspace_size(&a->h.cfg));
        free(a->ws);
    }
    cph_stt_wipe_secrets(&a->stt);
    cph_tts_wipe_secrets(&a->tts);
    ossl_stream_free(&a->ossl);
    ossl_stream_free(&a->ossl_tts);
    free(a->stream_state);
    free(a->tws);
    cli_config_free(&a->cfg);
}

static uint32_t now_ms(void)
{
    cph_clock_t c = monotonic_clock();
    return c.now_ms(NULL);
}

static void sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) {
    }
}

/* ---- LLM commands (unchanged) ---- */

static void print_attempts(const app_t *a)
{
    size_t i;
    printf("attempts:\n");
    for (i = 0; i < a->res.attempt_count; i++) {
        const cph_attempt_t *t = &a->res.attempts[i];
        printf("  #%u %-10s %-17s http=%3d %6u ms", (unsigned)i + 1u, a->cfg.providers[t->provider_index].cfg.name,
               cph_outcome_name(t->outcome), t->http_status, (unsigned)t->latency_ms);
        if (t->usage.reported) {
            printf("  tokens in=%u out=%u cache_read=%u cache_write=%u", (unsigned)t->usage.input_tokens,
                   (unsigned)t->usage.output_tokens, (unsigned)t->usage.cache_read_input_tokens,
                   (unsigned)t->usage.cache_creation_input_tokens);
        }
        if (t->outcome == CPH_OUT_INVALID_CONTRACT) {
            printf("  contract=%s", cph_contract_result_name(t->contract));
        }
        if (t->error_type[0] != '\0') {
            printf("  error=%s", t->error_type);
        }
        if (t->repairs != 0) {
            printf("  repairs=0x%03x dropped_steps=%u", (unsigned)t->repairs, (unsigned)t->steps_dropped);
        }
        printf("\n");
    }
    if (a->curl.last_error[0] != '\0') {
        printf("  last curl error: %s\n", a->curl.last_error);
    }
}

static void print_stream_attempts(const cph_result_t *r)
{
    size_t i;
    for (i = 0; i < r->attempt_count; i++) {
        const cph_attempt_t *t = &r->attempts[i];
        if (t->streamed) {
            printf("  #%u streamed: first token %u ms, first segment %u ms, %u segment(s)\n", (unsigned)i + 1u,
                   (unsigned)t->ttft_ms, (unsigned)t->ttfs_ms, (unsigned)t->segments);
        }
    }
}

static void print_reply_fields(const cph_reply_t *r)
{
    size_t i;
    printf("mood:     %s\n", cph_mood_name(r->mood));
    printf("eyes:     #%02X%02X%02X\n", (unsigned)r->eye_r, (unsigned)r->eye_g, (unsigned)r->eye_b);
    printf("sfx:      %s\n", cph_sfx_name(r->sfx));
    printf("speech:   %s\n", r->speech);
    printf("          (%u bytes, %u chars)\n", (unsigned)r->speech_len, (unsigned)r->speech_chars);
    printf("plan:     %u step(s)%s\n", (unsigned)r->plan_len, r->steps_dropped ? " (some dropped)" : "");
    for (i = 0; i < r->plan_len; i++) {
        printf("          %u. %s param=%d duration=%u ms (gesture id %u)\n", (unsigned)i + 1u,
               cph_action_name(r->plan[i].action), (int)r->plan[i].param, (unsigned)r->plan[i].duration_ms,
               (unsigned)r->plan[i].gesture_id);
    }
    printf("thought:  %s\n", r->thought);
    printf("repairs:  0x%03x\n", (unsigned)r->repairs);
}

static void print_reply(const app_t *a)
{
    if (a->res.source == CPH_SRC_CANNED) {
        printf("source:   CANNED phrase=%s (play the recorded phrase)\n", cph_canned_name(a->res.canned_phrase));
    } else {
        printf("source:   LLM provider=%s\n", a->res.provider_name);
    }
    printf("total:    %u ms\n", (unsigned)a->res.total_ms);
    if (!a->cfg.has_context) {
        printf("context:  none in the config -> robot state unknown, motions withheld (add \"context\")\n");
    }
    print_reply_fields(&a->res.reply);
}

/* No "context" section in the config: the robot state is unknown -> NULL (the core withholds motions). */
static const cph_context_t *cli_ctx(const app_t *a)
{
    return a->cfg.has_context ? &a->cfg.ctx : NULL;
}

static int need(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "the config has no usable \"%s\" section\n", what);
        return 0;
    }
    return 1;
}

typedef struct {
    uint32_t t0;
    bool quiet;
} seg_print_t;

static bool print_segment(void *user, const char *text, size_t len, uint32_t index)
{
    seg_print_t *p = (seg_print_t *)user;
    if (!p->quiet) {
        printf("  +%5u ms  segment %u: \"%.*s\"\n", (unsigned)(now_ms() - p->t0), (unsigned)index, (int)len, text);
        fflush(stdout);
    }
    return true;
}

static cph_status_t ask_any(app_t *a, const char *text, bool stream, bool quiet)
{
    cph_stream_callbacks_t cb;
    seg_print_t sp;
    if (!stream) {
        return cph_harness_ask(&a->h, cli_ctx(a), text, strlen(text), &a->res);
    }
    cph_stream_callbacks_init(&cb);
    sp.t0 = now_ms();
    sp.quiet = quiet;
    cb.on_segment = print_segment;
    cb.user = &sp;
    return cph_harness_ask_stream(&a->h, a->stream_state, cli_ctx(a), text, strlen(text), &cb, &a->res);
}

static int cmd_ask(app_t *a, const char *text, bool stream)
{
    cph_status_t st;
    if (!need(a->harness_ok, "providers")) {
        return 1;
    }
    if (stream) {
        printf("streaming (segments as they are spoken):\n");
    }
    st = ask_any(a, text, stream, false);
    if (st != CPH_OK) {
        fprintf(stderr, "ask rejected: %s\n", cph_status_name(st));
        return 1;
    }
    print_reply(a);
    if (stream) {
        printf("stream:   %u segment(s), first segment %u ms after the ask started%s%s\n", (unsigned)a->res.segments,
               (unsigned)a->res.first_segment_ms, a->res.partial ? ", PARTIAL (committed answer failed)" : "",
               a->res.speech_mismatch ? ", speech mismatch" : "");
    }
    print_attempts(a);
    if (stream) {
        print_stream_attempts(&a->res);
    }
    return a->res.source == CPH_SRC_LLM ? 0 : 2;
}

static int cmp_u32(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return a < b ? -1 : (a > b ? 1 : 0);
}

static uint32_t percentile(const uint32_t *v, size_t n, unsigned p)
{
    size_t rank;
    if (n == 0) {
        return 0;
    }
    rank = (n * p + 99u) / 100u;
    if (rank == 0) {
        rank = 1;
    }
    return v[rank - 1];
}

static void print_stats(const char *label, uint32_t *v, size_t n)
{
    if (n == 0) {
        printf("  %-26s n=0\n", label);
        return;
    }
    qsort(v, n, sizeof(v[0]), cmp_u32);
    printf("  %-26s n=%-4u min=%5u  median=%5u  p95=%5u  max=%5u ms\n", label, (unsigned)n, (unsigned)v[0],
           (unsigned)percentile(v, n, 50), (unsigned)percentile(v, n, 95), (unsigned)v[n - 1]);
}

static int cmd_bench(app_t *a, int n, const char *prompts_path, bool stream)
{
    static char *prompts[PROMPTS_MAX];
    size_t np = 0, i, p;
    FILE *f;
    char line[CPH_USER_TEXT_MAX_BYTES + 2];
    uint32_t *total, *per[CPH_MAX_PROVIDERS], *ttfs, *ttft;
    size_t per_n[CPH_MAX_PROVIDERS] = {0}, total_n = 0, ttfs_n = 0, ttft_n = 0;
    unsigned partial = 0, mismatch = 0;
    unsigned first_try_ok = 0, invalid_attempts = 0, attempts_total = 0, repaired = 0, fallback = 0, canned = 0,
             llm = 0, rejected = 0;
    unsigned outcome_count[CPH_OUT_COUNT] = {0};
    if (!need(a->harness_ok, "providers")) {
        return 1;
    }
    f = fopen(prompts_path, "rb");
    if (f == NULL) {
        fprintf(stderr, "cannot read prompts file %s\n", prompts_path);
        return 1;
    }
    while (np < PROMPTS_MAX && fgets(line, sizeof(line), f) != NULL) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
            line[--l] = '\0';
        }
        if (l == 0 || line[0] == '#') {
            continue;
        }
        prompts[np] = (char *)malloc(l + 1);
        if (prompts[np] == NULL) {
            break;
        }
        memcpy(prompts[np], line, l + 1);
        np++;
    }
    fclose(f);
    if (np == 0) {
        fprintf(stderr, "no prompts in %s\n", prompts_path);
        return 1;
    }
    total = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    ttfs = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    ttft = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    for (p = 0; p < CPH_MAX_PROVIDERS; p++) {
        per[p] = (uint32_t *)calloc((size_t)n * 4u, sizeof(uint32_t));
    }
    printf("bench: %d requests, %u prompts, %u provider(s)%s; every request starts with an empty history\n", n,
           (unsigned)np, (unsigned)a->cfg.provider_count, stream ? ", streaming" : "");
    for (i = 0; i < (size_t)n && total != NULL && ttfs != NULL && ttft != NULL; i++) {
        const char *text = prompts[i % np];
        size_t k;
        cph_harness_history_clear(&a->h);
        if (ask_any(a, text, stream, true) != CPH_OK) {
            rejected++;
            continue;
        }
        total[total_n++] = a->res.total_ms;
        if (stream) {
            if (a->res.first_segment_ms > 0) {
                ttfs[ttfs_n++] = a->res.first_segment_ms;
            }
            for (k = 0; k < a->res.attempt_count; k++) {
                if (a->res.attempts[k].outcome == CPH_OUT_OK && a->res.attempts[k].ttft_ms > 0) {
                    ttft[ttft_n++] = a->res.attempts[k].ttft_ms;
                }
            }
            partial += a->res.partial;
            mismatch += a->res.speech_mismatch;
        }
        for (k = 0; k < a->res.attempt_count; k++) {
            const cph_attempt_t *t = &a->res.attempts[k];
            outcome_count[t->outcome]++;
            if (t->outcome != CPH_OUT_SKIPPED_BREAKER && t->outcome != CPH_OUT_SKIPPED_DEADLINE) {
                attempts_total++;
            }
            if (t->outcome == CPH_OUT_INVALID_CONTRACT) {
                invalid_attempts++;
            }
            if (t->outcome == CPH_OUT_OK && per[t->provider_index] != NULL && per_n[t->provider_index] < (size_t)n * 4u) {
                per[t->provider_index][per_n[t->provider_index]++] = t->latency_ms;
            }
        }
        if (a->res.source == CPH_SRC_LLM) {
            llm++;
            first_try_ok += a->res.attempt_count == 1;
            fallback += a->res.provider_index > 0;
            repaired += (a->res.reply.repairs & CPH_REPAIR_SIGNIFICANT_MASK) != 0;
        } else {
            canned++;
        }
        printf("  %4u/%d %-8s %5u ms  %s\n", (unsigned)i + 1u, n,
               a->res.source == CPH_SRC_LLM ? a->res.provider_name : "CANNED", (unsigned)a->res.total_ms,
               a->res.source == CPH_SRC_LLM ? a->res.reply.speech : cph_canned_name(a->res.canned_phrase));
        fflush(stdout);
    }
    printf("\nlatency (successful attempts, harness clock, request sent -> reply validated):\n");
    for (p = 0; p < a->cfg.provider_count; p++) {
        if (per[p] != NULL) {
            print_stats(a->cfg.providers[p].cfg.name, per[p], per_n[p]);
        }
    }
    printf("latency (whole ask incl. retries / fallback / canned):\n");
    if (total != NULL) {
        print_stats("total", total, total_n);
    }
    if (stream && ttfs != NULL && ttft != NULL) {
        printf("streaming:\n");
        print_stats("first model token (TTFT)", ttft, ttft_n);
        print_stats("first speech segment", ttfs, ttfs_n);
        printf("  partial answers %u, speech mismatches %u\n", partial, mismatch);
    }
    printf("\nresults:\n");
    printf("  answered by LLM           %u / %d\n", llm, n);
    printf("  valid on first attempt    %u / %d   (spec stage 3 target: 99 / 100)\n", first_try_ok, n);
    printf("  invalid-contract attempts %u of %u attempts\n", invalid_attempts, attempts_total);
    printf("  repaired replies          %u\n", repaired);
    printf("  answered by a fallback    %u\n", fallback);
    printf("  canned phrase             %u\n", canned);
    if (rejected > 0) {
        printf("  rejected prompts          %u (invalid UTF-8 or too long)\n", rejected);
    }
    printf("  attempt outcomes:");
    for (p = 0; p < CPH_OUT_COUNT; p++) {
        if (outcome_count[p] > 0) {
            printf(" %s=%u", cph_outcome_name((cph_outcome_t)p), outcome_count[p]);
        }
    }
    printf("\n");
    for (p = 0; p < CPH_MAX_PROVIDERS; p++) {
        free(per[p]);
    }
    for (i = 0; i < np; i++) {
        free(prompts[i]);
    }
    free(total);
    free(ttfs);
    free(ttft);
    return 0;
}

static void print_request(const cph_request_t *rq, bool json_body)
{
    size_t k;
    printf("POST %s\n", rq->url);
    for (k = 0; k < rq->header_count; k++) {
        printf("%s: %s\n", rq->headers[k].name, rq->headers[k].secret ? "<redacted>" : rq->headers[k].value);
    }
    if (json_body) {
        cJSON *b = cJSON_ParseWithLength(rq->body, rq->body_len);
        char *pretty = b != NULL ? cJSON_Print(b) : NULL;
        printf("\n%s\n\n(body %u bytes)\n\n", pretty != NULL ? pretty : rq->body, (unsigned)rq->body_len);
        cJSON_free(pretty);
        cJSON_Delete(b);
    }
}

static int cmd_dump(app_t *a, const char *text, bool stream)
{
    size_t i;
    for (i = 0; a->harness_ok && i < a->cfg.provider_count; i++) {
        const cph_request_t *rq = NULL;
        cph_status_t st = stream ? cph_harness_build_stream_request(&a->h, i, cli_ctx(a), text, strlen(text), &rq)
                                 : cph_harness_build_request(&a->h, i, cli_ctx(a), text, strlen(text), &rq);
        printf("=== LLM provider %u: %s (%s)\n", (unsigned)i + 1u, a->cfg.providers[i].cfg.name,
               a->cfg.providers[i].adapter->id);
        if (st != CPH_OK) {
            printf("build failed: %s\n", cph_status_name(st));
        } else {
            print_request(rq, true);
        }
        cph_harness_wipe_secrets(&a->h);
    }
    for (i = 0; a->stt_ok && i < a->cfg.stt.model_count; i++) {
        const cph_request_t *rq = NULL;
        printf("=== STT (REST) model %u: %s (%s)\n", (unsigned)i + 1u, a->cfg.stt.models[i], a->cfg.stt.name);
        if (cph_stt_build_request(&a->stt, i, 32000, &rq) == CPH_OK) {
            print_request(rq, false);
            printf("\n<%s: 44-byte WAV header + PCM16 mono %u Hz>\n\n",
                   a->cfg.stt.container == CPH_STT_CONTAINER_WAV ? "body" : "body (raw)",
                   (unsigned)a->cfg.stt.format.sample_rate);
        }
        cph_stt_wipe_secrets(&a->stt);
    }
    if (a->cfg.has_live) {
        char path[768];
        if (cph_stt_stream_build_path(&a->cfg.live, path, sizeof(path)) == CPH_OK) {
            printf("=== STT (live WebSocket)\nURL %s://%s%s\n\n", a->cfg.live.tls ? "wss" : "ws", a->cfg.live.host, path);
            printf("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: <16 random bytes, base64>\r\nSec-WebSocket-Version: 13\r\n"
                   "Authorization: <redacted: \"%s <key>\">\r\n\r\n",
                   path, a->cfg.live.host, a->cfg.live.auth_scheme);
            printf("then: binary frames of PCM16; text {\"type\":\"KeepAlive\"} when idle, {\"type\":\"Finalize\"} at "
                   "end of speech, {\"type\":\"CloseStream\"}\n\n");
        }
    }
    if (a->cfg.has_tts_ws) {
        char path[640], init[512];
        if (cph_tts_ws_build_path(&a->cfg.tts_ws, path, sizeof(path)) == CPH_OK &&
            cph_tts_ws_build_init(&a->cfg.tts_ws, init, sizeof(init)) > 0) {
            char hostport[160];
            if (a->cfg.tts_ws.port != (a->cfg.tts_ws.tls ? 443 : 80)) {
                snprintf(hostport, sizeof(hostport), "%s:%u", a->cfg.tts_ws.host, (unsigned)a->cfg.tts_ws.port);
            } else {
                snprintf(hostport, sizeof(hostport), "%s", a->cfg.tts_ws.host);
            }
            printf("=== TTS (WebSocket, stream-input)\nURL %s://%s%s\n\n", a->cfg.tts_ws.tls ? "wss" : "ws", hostport,
                   path);
            printf("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: <16 random bytes, base64>\r\nSec-WebSocket-Version: 13\r\n"
                   "xi-api-key: <redacted>\r\n\r\n",
                   path, hostport);
            printf("first message: %s\nper sentence:  {\"text\":\"<sentence> \",\"flush\":true}\nend of input:  "
                   "{\"text\":\"\"}\n\n",
                   init);
        } else {
            printf("=== TTS (WebSocket): config rejected\n");
        }
    }
    for (i = 0; a->tts_ok && i < a->cfg.tts.model_count; i++) {
        const cph_request_t *rq = NULL;
        printf("=== TTS model %u: %s (%s)\n", (unsigned)i + 1u, a->cfg.tts.models[i], a->cfg.tts.name);
        if (cph_tts_build_request(&a->tts, i, text, strlen(text), &rq) == CPH_OK) {
            print_request(rq, true);
        } else {
            printf("build failed\n");
        }
        cph_tts_wipe_secrets(&a->tts);
    }
    return 0;
}

/* ---- audio files ---- */

typedef struct {
    uint8_t *file;
    const uint8_t *pcm;
    size_t len;
} audio_file_t;

static int load_audio(const char *path, cph_pcm_format_t want, audio_file_t *out)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    cph_pcm_format_t fmt;
    size_t off, len;
    memset(out, 0, sizeof(*out));
    if (f == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return -1;
    }
    out->file = (uint8_t *)malloc(AUDIO_MAX_BYTES);
    if (out->file == NULL) {
        fclose(f);
        return -1;
    }
    n = fread(out->file, 1, AUDIO_MAX_BYTES, f);
    fclose(f);
    if (cph_wav_parse(out->file, n, &fmt, &off, &len)) {
        if (fmt.sample_rate != want.sample_rate || fmt.channels != want.channels || fmt.bits != want.bits) {
            fprintf(stderr, "%s: %u Hz / %u ch / %u bit, config expects %u Hz / %u ch / %u bit (resample first, e.g. "
                            "sox in.wav -r 16000 -c 1 -b 16 out.wav)\n",
                    path, (unsigned)fmt.sample_rate, (unsigned)fmt.channels, (unsigned)fmt.bits,
                    (unsigned)want.sample_rate, (unsigned)want.channels, (unsigned)want.bits);
            free(out->file);
            out->file = NULL;
            return -1;
        }
        out->pcm = out->file + off;
        out->len = len - len % cph_pcm_frame_bytes(want);
    } else {
        out->pcm = out->file; /* raw PCM16 LE */
        out->len = n - n % cph_pcm_frame_bytes(want);
    }
    if (out->len == 0) {
        fprintf(stderr, "%s: no audio\n", path);
        free(out->file);
        out->file = NULL;
        return -1;
    }
    return 0;
}

static void print_speech_attempts(const char *what, const cph_speech_attempt_t *at, size_t n, const char *const *models)
{
    size_t i;
    for (i = 0; i < n; i++) {
        printf("  %s #%u %-24s %-17s http=%3d %6u ms%s%s\n", what, (unsigned)i + 1u, models[at[i].model_index],
               cph_outcome_name(at[i].outcome), at[i].http_status, (unsigned)at[i].latency_ms,
               at[i].error_type[0] ? "  error=" : "", at[i].error_type);
    }
}

static int cmd_stt(app_t *a, const char *path)
{
    audio_file_t af;
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_stt_result_t *r = &a->turn.stt;
    if (!need(a->stt_ok, "stt") || load_audio(path, a->cfg.stt.format, &af) != 0) {
        return 1;
    }
    src = cph_mem_audio_source(&mem, af.pcm, af.len);
    printf("audio: %u ms (%u bytes)\n", (unsigned)cph_pcm_ms(a->cfg.stt.format, af.len), (unsigned)af.len);
    if (cph_stt_transcribe(&a->stt, &src, r) != CPH_OK) {
        fprintf(stderr, "stt rejected the audio\n");
        free(af.file);
        return 1;
    }
    printf("outcome:    %s\n", cph_outcome_name(r->outcome));
    printf("model:      %s\n", r->model);
    printf("transcript: %s\n", r->text);
    printf("confidence: %u / 1000, audio (provider) %u ms\n", (unsigned)r->confidence_permille, (unsigned)r->audio_ms);
    printf("latency:    %u ms (upload + recognition)\n", (unsigned)r->total_ms);
    print_speech_attempts("stt", r->attempts, r->attempt_count, a->cfg.stt.models);
    if (a->curl.last_error[0] != '\0') {
        printf("  last curl error: %s\n", a->curl.last_error);
    }
    free(af.file);
    return r->outcome == CPH_OUT_OK ? 0 : 2;
}

/* WAV writer sink: header first, sizes patched at the end. */
typedef struct {
    FILE *f;
    size_t bytes;
    uint32_t first_ms;
} wav_sink_t;

static bool wav_write(void *user, const uint8_t *pcm, size_t len)
{
    wav_sink_t *w = (wav_sink_t *)user;
    if (w->bytes == 0) {
        w->first_ms = now_ms();
    }
    if (w->f != NULL && fwrite(pcm, 1, len, w->f) != len) {
        return false;
    }
    w->bytes += len;
    return true;
}

static int wav_open(wav_sink_t *w, const char *path, cph_pcm_format_t fmt)
{
    uint8_t h[CPH_WAV_HEADER_BYTES];
    memset(w, 0, sizeof(*w));
    if (path == NULL) {
        return 0;
    }
    w->f = fopen(path, "wb");
    if (w->f == NULL || cph_wav_header(h, fmt, 0) == 0 || fwrite(h, 1, sizeof(h), w->f) != sizeof(h)) {
        fprintf(stderr, "cannot write %s\n", path);
        return -1;
    }
    return 0;
}

static void wav_close(wav_sink_t *w, cph_pcm_format_t fmt)
{
    uint8_t h[CPH_WAV_HEADER_BYTES];
    if (w->f == NULL) {
        return;
    }
    if (cph_wav_header(h, fmt, (uint32_t)w->bytes) != 0 && fseek(w->f, 0, SEEK_SET) == 0) {
        (void)fwrite(h, 1, sizeof(h), w->f);
    }
    fclose(w->f);
    w->f = NULL;
}

typedef struct {
    cph_tts_ws_t *s;
    const cph_audio_sink_t *sk;
    cph_ws_err_t e;
    unsigned sentences;
} ws_push_t;

static bool ws_push_sentence(void *user, const char *text, size_t len)
{
    ws_push_t *p = (ws_push_t *)user;
    if (p->e != CPH_WS_OK) {
        return false;
    }
    p->e = cph_tts_ws_send_text(p->s, text, len, true);
    p->sentences++;
    if (p->e == CPH_WS_OK) {
        cph_ws_err_t pe = cph_tts_ws_poll(p->s, p->sk, 0);
        if (pe != CPH_WS_OK && pe != CPH_WS_TIMEOUT) {
            p->e = pe;
        }
    }
    return p->e == CPH_WS_OK;
}

/* one session: open, the text sentence by sentence (as the streaming turn sends it), end of input, drain */
static int cmd_tts_ws(app_t *a, const char *text, const char *out_path)
{
    wav_sink_t w;
    cph_audio_sink_t sk;
    cph_tts_ws_t *s = a->tws;
    cph_segmenter_t *g;
    ws_push_t p;
    uint32_t t0;
    cph_ws_err_t e;
    if (!need(a->cfg.has_tts_ws, "tts_ws") || wav_open(&w, out_path, a->cfg.tts_ws.format) != 0) {
        return 1;
    }
    cph_audio_sink_init(&sk, wav_write, &w);
    t0 = now_ms();
    e = cph_tts_ws_open(s, &a->cfg.tts_ws, ossl_stream_iface(&a->ossl_tts), ossl_rng(), monotonic_clock());
    if (e != CPH_WS_OK) {
        fprintf(stderr, "tts socket failed: %s (http %d) %s\n", cph_ws_err_name(e), s->ws.http_status,
                a->ossl_tts.last_error);
        wav_close(&w, a->cfg.tts_ws.format);
        return 2;
    }
    g = (cph_segmenter_t *)calloc(1, sizeof(*g));
    if (g == NULL) {
        cph_tts_ws_abort(s);
        wav_close(&w, a->cfg.tts_ws.format);
        return 1;
    }
    p.s = s;
    p.sk = &sk;
    p.e = CPH_WS_OK;
    p.sentences = 0;
    cph_segmenter_init(g, NULL, NULL, ws_push_sentence, &p);
    cph_segmenter_feed(g, text, strlen(text));
    cph_segmenter_finish(g);
    free(g);
    e = p.e == CPH_WS_OK ? cph_tts_ws_finish(s, &sk, 20000) : p.e;
    wav_close(&w, a->cfg.tts_ws.format);
    printf("result:          %s%s\n", cph_ws_err_name(e), s->final_seen ? " (isFinal received)" : "");
    printf("socket open:     %u ms (TCP + TLS + upgrade + init message)\n", (unsigned)s->open_ms);
    printf("sentences sent:  %u (%u bytes of text)\n", p.sentences, (unsigned)s->text_bytes);
    if (s->first_audio_at != 0) {
        printf("first text -> first audio byte: %u ms\n", (unsigned)(s->first_audio_at - s->first_text_at));
    }
    printf("total:           %u ms\n", (unsigned)(now_ms() - t0));
    printf("audio:           %u bytes = %u ms in %u message(s)%s -> %s\n", (unsigned)s->audio_bytes,
           (unsigned)cph_pcm_ms(a->cfg.tts_ws.format, s->audio_bytes), (unsigned)s->messages,
           s->dropped_tail ? " (incomplete last sample dropped)" : "", out_path != NULL ? out_path : "(not saved)");
    if (s->error[0] != '\0') {
        printf("error:           %s\n", s->error);
    }
    return e == CPH_WS_OK ? 0 : 2;
}

static int cmd_tts(app_t *a, const char *text, const char *out_path)
{
    wav_sink_t w;
    cph_audio_sink_t sk;
    cph_tts_result_t *r = &a->turn.tts;
    if (!need(a->tts_ok, "tts") || wav_open(&w, out_path, a->cfg.tts.format) != 0) {
        return 1;
    }
    cph_audio_sink_init(&sk, wav_write, &w);
    if (cph_tts_speak(&a->tts, text, strlen(text), &sk, r) != CPH_OK) {
        fprintf(stderr, "tts rejected the text (empty, invalid UTF-8 or longer than %u bytes)\n",
                (unsigned)a->cfg.tts.max_text_bytes);
        wav_close(&w, a->cfg.tts.format);
        return 1;
    }
    wav_close(&w, a->cfg.tts.format);
    printf("outcome:         %s%s\n", cph_outcome_name(r->outcome), r->partial ? " (partial: stream broke after audio started)" : "");
    printf("model:           %s\n", r->model);
    printf("time to first byte: %u ms\n", (unsigned)r->ttfb_ms);
    printf("total:           %u ms\n", (unsigned)r->total_ms);
    printf("audio:           %u bytes = %u ms%s -> %s\n", (unsigned)r->audio_bytes,
           (unsigned)cph_pcm_ms(a->cfg.tts.format, r->audio_bytes), r->dropped_tail ? " (incomplete last sample dropped)" : "",
           out_path != NULL ? out_path : "(not saved)");
    if (r->error_message[0] != '\0') {
        printf("error:           %s\n", r->error_message);
    }
    print_speech_attempts("tts", r->attempts, r->attempt_count, a->cfg.tts.models);
    if (a->curl_tts.last_error[0] != '\0') {
        printf("  last curl error: %s\n", a->curl_tts.last_error);
    }
    return r->outcome == CPH_OUT_OK ? 0 : 2;
}

/* ---- live: file played as a microphone ---- */

typedef struct {
    const uint8_t *pcm;
    size_t len, pos;
    cph_pcm_format_t fmt;
    bool fast;
    uint32_t t0;
    bool print_events;
} file_mic_t;

static size_t mic_read(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *eos)
{
    file_mic_t *m = (file_mic_t *)user;
    size_t chunk = (size_t)m->fmt.sample_rate * cph_pcm_frame_bytes(m->fmt) / 10u; /* 100 ms */
    size_t n = m->len - m->pos;
    (void)timeout_ms;
    if (chunk > cap) {
        chunk = cap - cap % cph_pcm_frame_bytes(m->fmt);
    }
    if (n > chunk) {
        n = chunk;
    }
    if (!m->fast) {
        /* pace like a microphone: the n bytes are "recorded" only after their duration has elapsed */
        uint32_t due = m->t0 + cph_pcm_ms(m->fmt, m->pos + n);
        uint32_t now = now_ms();
        if ((int32_t)(due - now) > 0) {
            sleep_ms(due - now);
        }
    }
    memcpy(buf, m->pcm + m->pos, n);
    m->pos += n;
    *eos = m->pos >= m->len;
    return n;
}

static const char *event_name(cph_stt_event_type_t t)
{
    switch (t) {
    case CPH_SE_NONE: return "none";
    case CPH_SE_INTERIM: return "interim";
    case CPH_SE_FINAL: return "final";
    case CPH_SE_UTTERANCE_END: return "utterance_end";
    case CPH_SE_SPEECH_STARTED: return "speech_started";
    case CPH_SE_METADATA: return "metadata";
    case CPH_SE_ERROR: return "error";
    case CPH_SE_OTHER: return "other";
    case CPH_SE_CLOSED: return "closed";
    }
    return "?";
}

static void print_event(void *user, const cph_stt_event_t *ev)
{
    file_mic_t *m = (file_mic_t *)user;
    if (!m->print_events) {
        return;
    }
    printf("  +%6u ms  %-15s%s%s %s\n", (unsigned)(ev->at_ms - m->t0), event_name(ev->type),
           ev->speech_final ? " speech_final" : "", ev->from_finalize ? " from_finalize" : "", ev->text);
    fflush(stdout);
}

static int cmd_stt_live(app_t *a, const char *path, bool fast)
{
    audio_file_t af;
    file_mic_t mic;
    cph_stt_event_t ev;
    cph_ws_err_t e;
    uint32_t speech_end, t_open;
    uint8_t buf[8192];
    bool eos = false;
    if (!need(a->cfg.has_live, "stt_live") || load_audio(path, a->cfg.live.format, &af) != 0) {
        return 1;
    }
    memset(&mic, 0, sizeof(mic));
    mic.pcm = af.pcm;
    mic.len = af.len;
    mic.fmt = a->cfg.live.format;
    mic.fast = fast;
    mic.print_events = true;
    t_open = now_ms();
    e = cph_stt_stream_open(&a->live, &a->cfg.live, ossl_stream_iface(&a->ossl), ossl_rng(), monotonic_clock());
    if (e != CPH_WS_OK) {
        fprintf(stderr, "live session failed: %s (http %d) %s\n", cph_ws_err_name(e), a->live.ws.http_status,
                a->ossl.last_error);
        free(af.file);
        return 2;
    }
    printf("connected in %u ms (TCP + TLS + upgrade); streaming %u ms of audio%s\n", (unsigned)(now_ms() - t_open),
           (unsigned)cph_pcm_ms(mic.fmt, af.len), fast ? " as fast as possible" : " in real time");
    mic.t0 = now_ms();
    while (!eos) {
        size_t n = mic_read(&mic, buf, sizeof(buf), 20, &eos);
        if (cph_stt_stream_feed(&a->live, buf, n) != CPH_WS_OK) {
            fprintf(stderr, "send failed: %s\n", cph_ws_err_name(a->live.last_err));
            break;
        }
        while (cph_stt_stream_poll(&a->live, 0, &ev) == CPH_WS_OK) {
            print_event(&mic, &ev);
        }
    }
    speech_end = now_ms();
    printf("  +%6u ms  end of audio -> Finalize\n", (unsigned)(speech_end - mic.t0));
    e = cph_stt_stream_finish(&a->live, print_event, &mic);
    printf("result:     %s%s\n", cph_ws_err_name(e), a->live.finalize_confirmed ? " (finalisation confirmed)" : "");
    printf("transcript: %s\n", a->live.final_text);
    printf("finalisation latency (end of audio -> final transcript): %u ms\n", (unsigned)(now_ms() - speech_end));
    printf("events: %u interim, %u final, %u keepalive; audio sent %u bytes\n", (unsigned)a->live.interims,
           (unsigned)a->live.finals, (unsigned)a->live.keepalives, (unsigned)a->live.audio_bytes_sent);
    free(af.file);
    return e == CPH_WS_OK ? 0 : 2;
}

/* ---- dialogue turn ---- */

static uint8_t *g_keep;

static int run_turn(app_t *a, const audio_file_t *af, const char *out_path, bool live, bool fast, bool quiet,
                    bool stream)
{
    cph_dialog_t d;
    wav_sink_t w;
    cph_audio_sink_t sk;
    cph_dialog_result_t *r = &a->turn;
    file_mic_t mic;
    cph_status_t st;
    if (wav_open(&w, out_path, a->cfg.tts.format) != 0) {
        return 1;
    }
    cph_audio_sink_init(&sk, wav_write, &w);
    cph_dialog_init(&d);
    d.stt = &a->stt;
    d.llm = &a->h;
    d.tts = &a->tts;
    d.clock = monotonic_clock();
    d.stream_state = a->stream_state;
    if (stream && a->tts_ws_mode) {
        d.tts_ws_cfg = &a->cfg.tts_ws;
        d.tts_ws_stream = ossl_stream_iface(&a->ossl_tts);
        d.tts_ws = a->tws;
        d.tts_ws_preopen = a->cfg.tts_ws_preopen;
        if (!live) {
            d.rng = ossl_rng();
        }
    }
    if (live) {
        cph_live_audio_t la;
        memset(&mic, 0, sizeof(mic));
        mic.pcm = af->pcm;
        mic.len = af->len;
        mic.fmt = a->cfg.live.format;
        mic.fast = fast;
        mic.print_events = !quiet;
        mic.t0 = now_ms();
        d.live_cfg = &a->cfg.live;
        d.live_stream = ossl_stream_iface(&a->ossl);
        d.rng = ossl_rng();
        d.live = &a->live;
        cph_live_audio_init(&la);
        la.read = mic_read;
        la.user = &mic;
        la.keep = g_keep;
        la.keep_cap = AUDIO_MAX_BYTES;
        la.max_utterance_ms = 120000;
        la.on_event = print_event;
        la.event_user = &mic;
        st = stream ? cph_dialog_turn_live_stream(&d, &la, cli_ctx(a), &sk, r)
                    : cph_dialog_turn_live(&d, &la, cli_ctx(a), &sk, r);
    } else {
        cph_mem_audio_t mem;
        cph_audio_source_t src = cph_mem_audio_source(&mem, af->pcm, af->len);
        st = stream ? cph_dialog_turn_stream(&d, &src, 0, cli_ctx(a), &sk, r)
                    : cph_dialog_turn(&d, &src, 0, cli_ctx(a), &sk, r);
    }
    wav_close(&w, a->cfg.tts.format);
    if (st != CPH_OK) {
        fprintf(stderr, "turn rejected: %s\n", cph_status_name(st));
        return 1;
    }
    if (!quiet) {
        printf("stt path:   %s\n", cph_stt_path_name(r->stt_path));
        printf("transcript: %s\n", r->stt.text);
        if (r->canned != CPH_CANNED_NONE) {
            printf("canned:     %s (play the recorded phrase)\n", cph_canned_name(r->canned));
        }
        if (r->llm_called && r->llm.source == CPH_SRC_LLM) {
            printf("provider:   %s\n", r->llm.provider_name);
        }
        print_reply_fields(r->reply);
        printf("\nstage                                   ms\n");
        if (live) {
            printf("live connect (TCP+TLS+upgrade)      %6u\n", (unsigned)r->live_open_ms);
        }
        printf("STT (end of speech -> transcript)   %6u\n", (unsigned)r->stt_ms);
        printf("LLM chain                           %6u\n", (unsigned)r->llm_ms);
        if (r->llm_streamed) {
            printf("LLM first token (TTFT)              %6u\n", (unsigned)r->llm_ttft_ms);
            printf("LLM first speech segment            %6u\n", (unsigned)r->llm_first_segment_ms);
        }
        printf("TTS time to first audio byte        %6u\n", (unsigned)r->tts_ttfb_ms);
        printf("END OF SPEECH -> FIRST AUDIO BYTE   %6u   (spec stage 3 target: median <= 2500)\n",
               (unsigned)r->end_to_first_audio_ms);
        printf("whole turn after end of speech      %6u\n", (unsigned)r->total_ms);
        if (live) {
            printf("live: %u interim, %u final, %u reconnect(s)\n", (unsigned)r->live_interims, (unsigned)r->live_finals,
                   (unsigned)r->live_reconnects);
        }
        if (r->tts_ws_used || r->tts_ws_preopened || r->tts_ws_fallback) {
            printf("tts socket: open %u ms%s, first text -> first audio %u ms%s%s\n", (unsigned)r->tts_ws_open_ms,
                   r->tts_ws_preopened ? " (pre-opened while the user spoke)" : "", (unsigned)r->tts_ws_text_to_audio_ms,
                   r->tts_ws_fallback ? ", FAILED before audio -> HTTP fallback" : "",
                   r->tts_ws_err != CPH_WS_OK ? cph_ws_err_name(r->tts_ws_err) : "");
        }
        if (r->llm_streamed) {
            printf("stream: %u segment(s) synthesised%s%s%s\n", (unsigned)r->tts_segments,
                   r->llm.partial ? ", PARTIAL answer" : "", r->llm.speech_mismatch ? ", speech mismatch" : "",
                   r->tts_dead ? ", TTS failed mid-answer" : "");
        }
        if (r->tts_called) {
            printf("audio: %u bytes -> %s\n", (unsigned)r->tts.audio_bytes, out_path != NULL ? out_path : "(not saved)");
        }
        if (a->curl.last_error[0] != '\0' || a->curl_tts.last_error[0] != '\0') {
            printf("last curl error: %s %s\n", a->curl.last_error, a->curl_tts.last_error);
        }
    }
    return 0;
}

static int turn_ready(app_t *a, bool live)
{
    return need(a->harness_ok, "providers") && need(a->stt_ok, "stt") && need(a->tts_ok, "tts") &&
           (!live || need(a->cfg.has_live, "stt_live"));
}

static int cmd_turn(app_t *a, const char *path, const char *out_path, bool live, bool fast, bool stream)
{
    audio_file_t af;
    int rc;
    if (!turn_ready(a, live) || load_audio(path, a->cfg.stt.format, &af) != 0) {
        return 1;
    }
    rc = run_turn(a, &af, out_path, live, fast, false, stream);
    free(af.file);
    return rc;
}

static int cmd_bench_turn(app_t *a, int n, const char *path, bool live, bool fast, bool stream)
{
    audio_file_t af;
    uint32_t *stt, *llm, *ttfb, *e2a, *fseg, *wso;
    size_t ns = 0, nl = 0, nt = 0, ne = 0, nf = 0, nw = 0;
    unsigned canned = 0, live_ok = 0, rest_fb = 0, reconnects = 0;
    int i;
    if (!turn_ready(a, live) || load_audio(path, a->cfg.stt.format, &af) != 0) {
        return 1;
    }
    stt = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    llm = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    ttfb = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    e2a = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    fseg = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    wso = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    if (stt == NULL || llm == NULL || ttfb == NULL || e2a == NULL || fseg == NULL || wso == NULL) {
        free(wso);
        free(fseg);
        free(stt);
        free(llm);
        free(ttfb);
        free(e2a);
        free(af.file);
        return 1;
    }
    printf("bench-turn: %d turns with %s (%u ms of audio), %s STT, %s LLM\n", n, path,
           (unsigned)cph_pcm_ms(a->cfg.stt.format, af.len), live ? "live" : "REST", stream ? "streamed" : "buffered");
    for (i = 0; i < n; i++) {
        cph_dialog_result_t *r = &a->turn;
        cph_harness_history_clear(&a->h);
        if (run_turn(a, &af, NULL, live, fast, true, stream) != 0) {
            continue;
        }
        if (r->llm_streamed && r->llm_first_segment_ms > 0) {
            fseg[nf++] = r->llm_first_segment_ms;
        }
        if (r->tts_ws_open_ms > 0) {
            wso[nw++] = r->tts_ws_open_ms;
        }
        if (r->stt.outcome == CPH_OUT_OK) {
            stt[ns++] = r->stt_ms;
        }
        if (r->llm_called) {
            llm[nl++] = r->llm_ms;
        }
        if (r->tts.audio_bytes > 0) {
            ttfb[nt++] = r->tts_ttfb_ms;
        }
        if (r->end_to_first_audio_ms > 0) {
            e2a[ne++] = r->end_to_first_audio_ms;
        }
        canned += r->canned != CPH_CANNED_NONE;
        live_ok += r->stt_path == CPH_STT_PATH_LIVE || r->stt_path == CPH_STT_PATH_LIVE_RECONNECTED;
        rest_fb += r->stt_path == CPH_STT_PATH_REST_FALLBACK;
        reconnects += r->live_reconnects;
        printf("  %4d/%d stt=%5u llm=%5u ttfb=%5u end->audio=%5u ms  %s%s\n", i + 1, n, (unsigned)r->stt_ms,
               (unsigned)r->llm_ms, (unsigned)r->tts_ttfb_ms, (unsigned)r->end_to_first_audio_ms,
               r->canned != CPH_CANNED_NONE ? "CANNED " : "", r->canned != CPH_CANNED_NONE ? cph_canned_name(r->canned) : r->stt.text);
        fflush(stdout);
    }
    printf("\nlatency:\n");
    print_stats("STT", stt, ns);
    print_stats("LLM", llm, nl);
    if (stream) {
        print_stats("LLM first speech segment", fseg, nf);
    }
    if (a->tts_ws_mode) {
        print_stats("TTS socket open", wso, nw);
    }
    print_stats("TTS first byte", ttfb, nt);
    print_stats("end of speech -> audio", e2a, ne);
    printf("  (spec stage 3 target: median end of speech -> first sound <= 2500 ms)\n");
    printf("results: %u canned phrase(s)", canned);
    if (live) {
        printf(", %u live, %u REST fallback, %u reconnect(s)", live_ok, rest_fb, reconnects);
    }
    printf("\n");
    free(stt);
    free(llm);
    free(ttfb);
    free(e2a);
    free(fseg);
    free(wso);
    free(af.file);
    return 0;
}

int main(int argc, char **argv)
{
    app_t *app = &g_app;
    const char *config = NULL, *cmd, *out = NULL, *audio = NULL, *prompts = NULL, *positional = NULL;
    bool live = false, fast = false, stream = false;
    int i = 1, rc, n = 0;
    while (i < argc && argv[i][0] == '-') {
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            config = argv[i + 1];
            i += 2;
        } else {
            usage();
            return 64;
        }
    }
    if (config == NULL || i >= argc) {
        usage();
        return 64;
    }
    cmd = argv[i++];
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc) {
            audio = argv[++i];
        } else if (strcmp(argv[i], "--prompts") == 0 && i + 1 < argc) {
            prompts = argv[++i];
        } else if (strcmp(argv[i], "--n") == 0 && i + 1 < argc) {
            n = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--live") == 0) {
            live = true;
        } else if (strcmp(argv[i], "--fast") == 0) {
            fast = true;
        } else if (strcmp(argv[i], "--stream") == 0) {
            stream = true;
        } else if (strcmp(argv[i], "--tts-ws") == 0 || strcmp(argv[i], "--ws") == 0) {
            app->tts_ws_mode = true;
        } else if (positional == NULL && (argv[i][0] != '-' || argv[i][1] == '\0')) {
            positional = argv[i];
        } else {
            usage();
            return 64;
        }
    }
    if (app_init(app, config, strcmp(cmd, "dump-request") != 0) != 0) {
        app_free(app);
        return 1;
    }
    g_keep = (uint8_t *)malloc(AUDIO_MAX_BYTES);
    if (g_keep == NULL) {
        app_free(app);
        return 1;
    }
    if (strcmp(cmd, "ask") == 0 && positional != NULL) {
        rc = cmd_ask(app, positional, stream);
    } else if (strcmp(cmd, "bench") == 0 && n > 0 && n <= BENCH_MAX_N && prompts != NULL) {
        rc = cmd_bench(app, n, prompts, stream);
    } else if (strcmp(cmd, "dump-request") == 0) {
        rc = cmd_dump(app, positional != NULL ? positional : "Привет! Как дела?", stream);
    } else if (strcmp(cmd, "stt") == 0 && positional != NULL) {
        rc = cmd_stt(app, positional);
    } else if (strcmp(cmd, "stt-live") == 0 && positional != NULL) {
        rc = cmd_stt_live(app, positional, fast);
    } else if (strcmp(cmd, "tts") == 0 && positional != NULL) {
        rc = app->tts_ws_mode ? cmd_tts_ws(app, positional, out) : cmd_tts(app, positional, out);
    } else if (strcmp(cmd, "turn") == 0 && positional != NULL) {
        rc = cmd_turn(app, positional, out, live, fast, stream);
    } else if (strcmp(cmd, "bench-turn") == 0 && n > 0 && n <= BENCH_MAX_N && audio != NULL) {
        rc = cmd_bench_turn(app, n, audio, live, fast, stream);
    } else {
        usage();
        rc = 64;
    }
    free(g_keep);
    app_free(app);
    return rc;
}
