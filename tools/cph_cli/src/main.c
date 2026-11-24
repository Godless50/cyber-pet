/*
 * cph_cli - try the CyberPet AI harness against real providers from a PC.
 *
 *   cph_cli -c config.json ask "текст"
 *   cph_cli -c config.json bench --n 100 --prompts prompts.txt
 *   cph_cli -c config.json dump-request ["текст"]
 *
 * Links the same portable core as the firmware (components/cp_harness); only the transport differs
 * (system curl instead of esp_http_client).
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cli_config.h"
#include "cph_harness.h"
#include "curl_transport.h"

#define BENCH_MAX_N 10000
#define PROMPTS_MAX 1000

static void usage(void)
{
    fprintf(stderr,
            "usage:\n"
            "  cph_cli -c CONFIG ask \"TEXT\"\n"
            "  cph_cli -c CONFIG bench --n N --prompts FILE\n"
            "  cph_cli -c CONFIG dump-request [\"TEXT\"]\n"
            "API keys are read from the environment variables named by \"key_env\" in CONFIG.\n");
}

typedef struct {
    cli_config_t cfg;
    curl_transport_t curl;
    cph_harness_t h;
    void *ws;
    cph_result_t res;
} app_t;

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
                fprintf(stderr, "warning: provider \"%s\": environment variable %s is not set (requests will fail "
                                "with an auth error)\n",
                        a->cfg.providers[i].cfg.name, a->cfg.key_env[i]);
            } else {
                /* dump-request: show where the key goes, value is printed redacted anyway */
                a->cfg.providers[i].cfg.api_key = "KEY_NOT_SET";
            }
        }
    }
    curl_transport_init(&a->curl);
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
        fprintf(stderr, "harness init failed: %s (check base_url https://, model, header values, extra_body, "
                        "persona)\n",
                cph_status_name(st));
        return -1;
    }
    return 0;
}

static void app_free(app_t *a)
{
    if (a->ws != NULL) {
        cph_secure_zero(a->ws, cph_harness_workspace_size(&a->h.cfg));
        free(a->ws);
    }
    cli_config_free(&a->cfg);
}

static void print_attempts(const app_t *a)
{
    size_t i;
    printf("attempts:\n");
    for (i = 0; i < a->res.attempt_count; i++) {
        const cph_attempt_t *t = &a->res.attempts[i];
        printf("  #%u %-10s %-17s http=%3d %6u ms", (unsigned)i + 1u,
               a->cfg.providers[t->provider_index].cfg.name, cph_outcome_name(t->outcome), t->http_status,
               (unsigned)t->latency_ms);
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

static void print_reply(const app_t *a)
{
    const cph_reply_t *r = &a->res.reply;
    size_t i;
    if (a->res.source == CPH_SRC_CANNED) {
        printf("source:   CANNED phrase=%s (play the recorded phrase)\n", cph_canned_name(a->res.canned_phrase));
    } else {
        printf("source:   LLM provider=%s\n", a->res.provider_name);
    }
    printf("total:    %u ms\n", (unsigned)a->res.total_ms);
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

static int cmd_ask(app_t *a, const char *text)
{
    cph_status_t st = cph_harness_ask(&a->h, &a->cfg.ctx, text, strlen(text), &a->res);
    if (st != CPH_OK) {
        fprintf(stderr, "ask rejected: %s\n", cph_status_name(st));
        return 1;
    }
    print_reply(a);
    print_attempts(a);
    return a->res.source == CPH_SRC_LLM ? 0 : 2;
}

static int cmp_u32(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return a < b ? -1 : (a > b ? 1 : 0);
}

/* Nearest-rank percentile of a sorted array. */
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
        printf("  %-22s n=0\n", label);
        return;
    }
    qsort(v, n, sizeof(v[0]), cmp_u32);
    printf("  %-22s n=%-4u min=%5u  median=%5u  p95=%5u  max=%5u ms\n", label, (unsigned)n, (unsigned)v[0],
           (unsigned)percentile(v, n, 50), (unsigned)percentile(v, n, 95), (unsigned)v[n - 1]);
}

static int cmd_bench(app_t *a, int n, const char *prompts_path)
{
    static char *prompts[PROMPTS_MAX];
    size_t np = 0, i, p;
    FILE *f = fopen(prompts_path, "rb");
    char line[CPH_USER_TEXT_MAX_BYTES + 2];
    uint32_t *total = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    uint32_t *per[CPH_MAX_PROVIDERS];
    size_t per_n[CPH_MAX_PROVIDERS] = {0};
    unsigned first_try_ok = 0, invalid_attempts = 0, attempts_total = 0, repaired = 0, fallback = 0, canned = 0,
             llm = 0, rejected = 0;
    unsigned outcome_count[CPH_OUT_COUNT] = {0};
    int rc = 0;
    if (f == NULL || total == NULL) {
        fprintf(stderr, "cannot read prompts file %s\n", prompts_path);
        free(total);
        if (f != NULL) {
            fclose(f);
        }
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
        free(total);
        return 1;
    }
    for (p = 0; p < CPH_MAX_PROVIDERS; p++) {
        per[p] = (uint32_t *)calloc((size_t)n * 4u, sizeof(uint32_t));
    }
    printf("bench: %d requests, %u prompts, %u provider(s); every request starts with an empty history\n", n,
           (unsigned)np, (unsigned)a->cfg.provider_count);
    for (i = 0; i < (size_t)n; i++) {
        const char *text = prompts[i % np];
        size_t k;
        cph_harness_history_clear(&a->h);
        if (cph_harness_ask(&a->h, &a->cfg.ctx, text, strlen(text), &a->res) != CPH_OK) {
            rejected++;
            continue;
        }
        total[i] = a->res.total_ms;
        for (k = 0; k < a->res.attempt_count; k++) {
            const cph_attempt_t *t = &a->res.attempts[k];
            outcome_count[t->outcome]++;
            if (t->outcome != CPH_OUT_SKIPPED_BREAKER && t->outcome != CPH_OUT_SKIPPED_DEADLINE) {
                attempts_total++;
            }
            if (t->outcome == CPH_OUT_INVALID_CONTRACT) {
                invalid_attempts++;
            }
            if (t->outcome == CPH_OUT_OK && per[t->provider_index] != NULL &&
                per_n[t->provider_index] < (size_t)n * 4u) {
                per[t->provider_index][per_n[t->provider_index]++] = t->latency_ms;
            }
        }
        if (a->res.source == CPH_SRC_LLM) {
            llm++;
            if (a->res.attempt_count == 1) {
                first_try_ok++;
            }
            if (a->res.provider_index > 0) {
                fallback++;
            }
            if (a->res.reply.repairs & CPH_REPAIR_SIGNIFICANT_MASK) {
                repaired++;
            }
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
    print_stats("total", total, (size_t)n - rejected);
    printf("\nresults:\n");
    printf("  answered by LLM          %u / %d\n", llm, n);
    printf("  valid on first attempt   %u / %d   (spec stage 3 target: 99 / 100)\n", first_try_ok, n);
    printf("  invalid-contract attempts %u of %u attempts\n", invalid_attempts, attempts_total);
    printf("  repaired replies         %u\n", repaired);
    printf("  answered by a fallback   %u\n", fallback);
    printf("  canned phrase            %u\n", canned);
    if (rejected > 0) {
        printf("  rejected prompts         %u (invalid UTF-8 or too long)\n", rejected);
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
    return rc;
}

static int cmd_dump(app_t *a, const char *text)
{
    size_t i, k;
    for (i = 0; i < a->cfg.provider_count; i++) {
        const cph_request_t *rq = NULL;
        cph_status_t st = cph_harness_build_request(&a->h, i, &a->cfg.ctx, text, strlen(text), &rq);
        cJSON *b;
        char *pretty;
        printf("=== provider %u: %s (%s)\n", (unsigned)i + 1u, a->cfg.providers[i].cfg.name,
               a->cfg.providers[i].adapter->id);
        if (st != CPH_OK) {
            printf("build failed: %s\n", cph_status_name(st));
            cph_harness_wipe_secrets(&a->h);
            continue;
        }
        printf("POST %s\n", rq->url);
        for (k = 0; k < rq->header_count; k++) {
            printf("%s: %s\n", rq->headers[k].name, rq->headers[k].secret ? "<redacted>" : rq->headers[k].value);
        }
        cph_harness_wipe_secrets(&a->h);
        b = cJSON_ParseWithLength(rq->body, rq->body_len);
        pretty = b != NULL ? cJSON_Print(b) : NULL;
        printf("\n%s\n\n", pretty != NULL ? pretty : rq->body);
        printf("(body %u bytes)\n\n", (unsigned)rq->body_len);
        cJSON_free(pretty);
        cJSON_Delete(b);
    }
    return 0;
}

int main(int argc, char **argv)
{
    static app_t app;
    const char *config = NULL, *cmd = NULL;
    int i = 1, rc;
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
    if (strcmp(cmd, "ask") == 0) {
        if (i >= argc) {
            usage();
            return 64;
        }
        if (app_init(&app, config, 1) != 0) {
            app_free(&app);
            return 1;
        }
        rc = cmd_ask(&app, argv[i]);
    } else if (strcmp(cmd, "bench") == 0) {
        int n = 0;
        const char *prompts = NULL;
        while (i < argc) {
            if (strcmp(argv[i], "--n") == 0 && i + 1 < argc) {
                n = atoi(argv[i + 1]);
                i += 2;
            } else if (strcmp(argv[i], "--prompts") == 0 && i + 1 < argc) {
                prompts = argv[i + 1];
                i += 2;
            } else {
                usage();
                return 64;
            }
        }
        if (n <= 0 || n > BENCH_MAX_N || prompts == NULL) {
            fprintf(stderr, "bench needs --n 1..%d and --prompts FILE\n", BENCH_MAX_N);
            return 64;
        }
        if (app_init(&app, config, 1) != 0) {
            app_free(&app);
            return 1;
        }
        rc = cmd_bench(&app, n, prompts);
    } else if (strcmp(cmd, "dump-request") == 0) {
        if (app_init(&app, config, 0) != 0) {
            app_free(&app);
            return 1;
        }
        rc = cmd_dump(&app, i < argc ? argv[i] : "Привет! Как дела?");
    } else {
        usage();
        return 64;
    }
    app_free(&app);
    return rc;
}
