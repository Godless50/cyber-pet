/*
 * Fuzz loop (fixed seed, deterministic): random bytes and mutations of valid samples are fed into the
 * provider envelope parsers and the contract validator. Must never crash (ASan/UBSan), never leak
 * (live cJSON blocks back to 0, LeakSanitizer at exit) and never accept an out-of-range value.
 */
#include <stdlib.h>

#include "cph_contract.h"
#include "cph_harness.h"
#include "cph_provider.h"
#include "cph_utf8.h"
#include "heap_meter.h"
#include "test_util.h"

#define ITERATIONS 120000u
#define MAX_LEN 4096u

static const char *const k_seeds[] = {
    "{\"thought\":\"мысль\",\"mood\":\"curious\",\"eye_color_hex\":\"#3FD0FF\",\"local_sfx\":\"gasp\","
    "\"speech_ru\":\"Ого! Тираннозавр был длиной с автобус.\",\"motion_plan\":[{\"action\":\"steer_look\","
    "\"param\":30,\"duration_ms\":400},{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":600}]}",
    "```json\n{\"speech_ru\":\"\\ud83d\\ude00 да\",\"mood\":\"HAPPY\",\"motion_plan\":[{\"action\":\"sly_creep\","
    "\"param\":1e9,\"duration_ms\":-5},{\"action\":\"grumpy_shimmy\"},{\"action\":\"x\"}]}\n```",
    "{\"speech_ru\":\"a\",\"motion_plan\":[{\"action\":\"startled_back\",\"param\":40,\"duration_ms\":600},"
    "{\"action\":\"air_panic_wiggle\",\"param\":5,\"duration_ms\":2000},{\"action\":\"suspension_nod\",\"param\":3,"
    "\"duration_ms\":900},{\"action\":\"steer_look\",\"param\":-100,\"duration_ms\":1500},{\"action\":"
    "\"pet_wiggle\",\"param\":4,\"duration_ms\":1500},{\"action\":\"grumpy_shimmy\",\"param\":4,\"duration_ms\":1500},"
    "{\"action\":\"sly_creep\",\"param\":30,\"duration_ms\":2000}]}",
    "{\"type\":\"message\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s\"},{\"type\":"
    "\"text\",\"text\":\"{\\\"speech_ru\\\":\\\"привет\\\",\\\"mood\\\":\\\"love\\\",\\\"motion_plan\\\":[{\\\"action\\\":"
    "\\\"pet_wiggle\\\",\\\"param\\\":9,\\\"duration_ms\\\":99999}]}\"}],\"stop_reason\":\"end_turn\","
    "\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}",
    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"speech_ru\\\":\\\"ок\\\",\\\"local_sfx\\\":"
    "\\\"purr\\\"}\",\"refusal\":null},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":5,"
    "\"completion_tokens\":3,\"prompt_tokens_details\":{\"cached_tokens\":1}}}",
    "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"slow\"}}",
};

static const char k_tokens[][16] = {"{", "}", "[", "]", ",", ":", "\"", "\\", "\\u", "null", "true", "1e999",
                                    "-0", "\"speech_ru\"", "\"motion_plan\"", "\"action\"", "\xF0\x9F\x98", "\xD0",
                                    "\xC0\x80", "\x00", "```", "\"mood\""};

static void check_reply(const cph_reply_t *r, const cph_contract_limits_t *l, int *bad)
{
    size_t i, chars = 0;
    uint32_t total = 0;
    if ((unsigned)r->mood >= (unsigned)CPH_MOOD_COUNT || (unsigned)r->sfx >= (unsigned)CPH_SFX_COUNT ||
        r->plan_len > CPH_PLAN_MAX_STEPS) {
        (*bad)++;
        return;
    }
    for (i = 0; i < r->plan_len; i++) {
        const cph_motion_step_t *s = &r->plan[i];
        const cph_action_info_t *ai = cph_action_info(s->action);
        if (ai == NULL || s->gesture_id != ai->gesture_id || s->param < ai->param_min || s->param > ai->param_max ||
            s->duration_ms < ai->duration_min_ms || s->duration_ms > ai->duration_max_ms) {
            (*bad)++;
        }
        total += s->duration_ms;
    }
    if (total > l->plan_max_total_ms) {
        (*bad)++;
    }
    if (strlen(r->speech) != r->speech_len || r->speech_len > l->speech_max_bytes ||
        !cph_utf8_valid(r->speech, r->speech_len, &chars) || chars != r->speech_chars ||
        chars > l->speech_max_chars) {
        (*bad)++;
    }
    for (i = 0; i < r->speech_len; i++) {
        if ((unsigned char)r->speech[i] < 0x20u) {
            (*bad)++;
        }
    }
    if (strlen(r->thought) > CPH_THOUGHT_MAX_BYTES || !cph_utf8_valid(r->thought, strlen(r->thought), NULL)) {
        (*bad)++;
    }
}

static size_t mutate(char *buf, size_t len, uint32_t *seed)
{
    unsigned ops = 1 + test_rand(seed) % 6, k;
    for (k = 0; k < ops; k++) {
        uint32_t op = test_rand(seed) % 6;
        size_t pos = len > 0 ? test_rand(seed) % len : 0;
        switch (op) {
        case 0: /* flip a byte */
            if (len > 0) {
                buf[pos] = (char)(test_rand(seed) & 0xFFu);
            }
            break;
        case 1: /* delete a range */
            if (len > 0) {
                size_t n = 1 + test_rand(seed) % 8;
                if (pos + n > len) {
                    n = len - pos;
                }
                memmove(buf + pos, buf + pos + n, len - pos - n);
                len -= n;
            }
            break;
        case 2: /* insert a token */
        {
            const char *t = k_tokens[test_rand(seed) % (sizeof(k_tokens) / sizeof(k_tokens[0]))];
            size_t n = t[0] == '\0' ? 1 : strlen(t);
            if (len + n < MAX_LEN) {
                memmove(buf + pos + n, buf + pos, len - pos);
                memcpy(buf + pos, t, n);
                len += n;
            }
            break;
        }
        case 3: /* truncate */
            len = pos;
            break;
        case 4: /* duplicate a range */
            if (len > 0) {
                size_t n = 1 + test_rand(seed) % 32;
                if (pos + n > len) {
                    n = len - pos;
                }
                if (len + n < MAX_LEN) {
                    memmove(buf + pos + n, buf + pos, len - pos);
                    len += n;
                }
            }
            break;
        default: /* replace a digit run by a huge / fractional number */
            if (len > 0 && buf[pos] >= '0' && buf[pos] <= '9' && len + 8 < MAX_LEN) {
                memmove(buf + pos + 7, buf + pos, len - pos);
                memcpy(buf + pos, "-9e99.5", 7);
                len += 7;
            }
            break;
        }
    }
    return len;
}

static void test_fuzz(void)
{
    static char buf[MAX_LEN + 1];
    static char text[MAX_LEN + 1];
    cph_contract_limits_t lim = cph_contract_limits_default();
    cph_provider_t pa, po;
    uint32_t seed = 0xC0FFEEu;
    uint32_t it;
    int bad = 0;
    unsigned accepted = 0, repaired = 0, envelopes_ok = 0;
    size_t peak_bound;
    cph_harness_config_t hc;

    cph_provider_cfg_defaults(&pa.cfg);
    pa.adapter = &cph_adapter_anthropic;
    pa.cfg.api_key = "sk-test-0123456789";
    cph_provider_cfg_defaults(&po.cfg);
    po.adapter = &cph_adapter_openai_compat;
    po.cfg.api_key = "sk-test-0123456789";
    cph_harness_config_defaults(&hc);
    hc.response_buf_bytes = MAX_LEN + 1;
    peak_bound = cph_json_heap_bound(&hc);
    heap_meter_reset_peak();

    for (it = 0; it < ITERATIONS; it++) {
        size_t len;
        cph_reply_t r;
        cph_parse_result_t pr;
        uint32_t mode = it % 4;
        if (mode == 0) { /* pure random bytes, biased towards JSON punctuation */
            size_t i;
            len = test_rand(&seed) % 512;
            for (i = 0; i < len; i++) {
                uint32_t v = test_rand(&seed);
                buf[i] = (v & 3u) ? "{}[]\",:0a\\ \xD0\xB0"[v % 14] : (char)(v >> 8);
            }
        } else {
            const char *s = k_seeds[test_rand(&seed) % (sizeof(k_seeds) / sizeof(k_seeds[0]))];
            len = strlen(s);
            memcpy(buf, s, len);
            len = mutate(buf, len, &seed);
        }
        buf[len] = '\0';
        /* contract validator directly */
        if (cph_contract_parse(buf, len, &lim, &r) == CPH_CONTRACT_OK) {
            accepted++;
            if (r.repairs & CPH_REPAIR_SIGNIFICANT_MASK) {
                repaired++;
            }
            check_reply(&r, &lim, &bad);
        } else if (r.plan_len != 0 || r.speech_len != 0 || r.mood != CPH_MOOD_NEUTRAL) {
            bad++; /* rejected replies must be reset to the safe neutral reply */
        }
        /* both envelope parsers with a random status, then the validator on their output */
        {
            static const int statuses[] = {200, 200, 200, 400, 401, 429, 500, 529};
            int st = statuses[test_rand(&seed) % 8];
            const cph_provider_t *p = (it & 1u) ? &pa : &po;
            memset(&pr, 0, sizeof(pr));
            pr.text = text;
            pr.text_cap = sizeof(text);
            p->adapter->parse_response(&p->cfg, st, buf, len, &pr);
            if ((unsigned)pr.outcome >= (unsigned)CPH_OUT_COUNT || pr.text_len >= pr.text_cap ||
                strlen(pr.text) != pr.text_len) {
                bad++;
            }
            if (pr.outcome == CPH_OUT_OK) {
                envelopes_ok++;
                if (cph_contract_parse(pr.text, pr.text_len, &lim, &r) == CPH_CONTRACT_OK) {
                    check_reply(&r, &lim, &bad);
                }
            }
            if (strstr(pr.error_message, "0123456789") != NULL) {
                bad++; /* key fragments never survive into error strings */
            }
        }
        if (heap_meter_live_blocks() != 0) {
            bad++;
            break;
        }
    }
    printf("    %u iterations: %u replies accepted (%u significantly repaired), %u envelopes ok; "
           "cJSON peak %u bytes (bound %u)\n",
           (unsigned)ITERATIONS, accepted, repaired, envelopes_ok, (unsigned)heap_meter_peak(), (unsigned)peak_bound);
    CHECK_EQ(bad, 0);
    CHECK(accepted > 1000);
    CHECK(envelopes_ok > 100);
    CHECK(heap_meter_peak() <= peak_bound);
    CHECK_EQ(heap_meter_live_blocks(), 0);
}

/* Worst-case DOM size: the largest input within the value limit must stay under the bound. */
static void test_worst_case_heap(void)
{
    static char big[MAX_LEN * 4];
    cph_reply_t r;
    cph_contract_limits_t lim = cph_contract_limits_default();
    cph_harness_config_t hc;
    size_t n, i, bound;
    cph_harness_config_defaults(&hc);
    hc.response_buf_bytes = sizeof(big);
    bound = cph_json_heap_bound(&hc);
    /* 1020 tiny values with one-byte keys: maximal node count per byte */
    n = (size_t)sprintf(big, "{\"speech_ru\":\"a\"");
    for (i = 0; i < CPH_JSON_MAX_VALUES - 4; i++) {
        n += (size_t)sprintf(big + n, ",\"%c\":\"\"", 'a' + (int)(i % 26));
    }
    big[n++] = '}';
    big[n] = '\0';
    heap_meter_reset_peak();
    CHECK_EQ(cph_contract_parse(big, n, &lim, &r), CPH_CONTRACT_OK);
    printf("    worst-case contract DOM: %u bytes for %u input bytes (bound %u)\n", (unsigned)heap_meter_peak(),
           (unsigned)n, (unsigned)bound);
    CHECK(heap_meter_peak() <= bound);
    CHECK_EQ(heap_meter_live_blocks(), 0);
}

int main(void)
{
    heap_meter_install();
    RUN(test_fuzz);
    RUN(test_worst_case_heap);
    return test_summary("test_fuzz");
}
