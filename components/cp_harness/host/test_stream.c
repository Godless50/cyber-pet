/* Streaming: SSE parser, incremental speech extraction, sentence segmenter, streamed adapters and the
 * commit semantics of cph_harness_ask_stream. */
#include <stdlib.h>

#include "cJSON.h"
#include "cph_dialog.h"
#include "cph_harness.h"
#include "cph_internal.h"
#include "cph_utf8.h"
#include "fake_transport.h"
#include "heap_meter.h"
#include "test_util.h"

/* a known robot state (on the floor, motion allowed); NULL means "unknown" = motion inhibited */
static cph_context_t g_ctx_known;

/* ---- SSE ---- */

static char g_log[65536];
static size_t g_log_len;

static bool log_event(void *user, const char *event, const char *data, size_t len)
{
    int n;
    (void)user;
    n = snprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, "[%s|%.*s]", event, (int)len, data);
    if (n > 0 && (size_t)n < sizeof(g_log) - g_log_len) {
        g_log_len += (size_t)n;
    }
    return true;
}

static void sse_run(const char *text, size_t len, const size_t *cuts, size_t ncuts, bool *ok)
{
    static cph_sse_t p;
    size_t pos = 0, i;
    g_log_len = 0;
    g_log[0] = '\0';
    cph_sse_init(&p, log_event, NULL);
    *ok = true;
    for (i = 0; i <= ncuts; i++) {
        size_t end = i < ncuts ? cuts[i] : len;
        if (!cph_sse_feed(&p, text + pos, end - pos)) {
            *ok = false;
        }
        pos = end;
    }
    (void)cph_sse_finish(&p);
}

static void test_sse_basics(void)
{
    static const char s[] =
        ": comment line\r\n"
        "event: message_start\r\n"
        "data: {\"a\":1}\r\n"
        "\r\n"
        "data:no-space\n"
        "data:  two spaces\n"
        "\n"
        "event:x\r"
        "id: 7\r"
        "retry: 100\r"
        "data\r"
        "\r"
        "event: ignored-without-data\n"
        "\n"
        "data: Привет\xF0\x9F\x98\x80\n\n"
        "data: unterminated";
    bool ok;
    sse_run(s, strlen(s), NULL, 0, &ok);
    CHECK(ok);
    CHECK_STR(g_log, "[message_start|{\"a\":1}][|no-space\n two spaces][x|][|Привет\xF0\x9F\x98\x80]");
}

static void test_sse_every_split_and_property(void)
{
    static const char s[] = "event: content_block_delta\r\ndata: {\"t\":\"Пр\\u0438\"}\r\n\r\n: ping\n"
                            "event: ping\ndata: {\"type\": \"ping\"}\n\nevent: e\rdata: 1\rdata: 2\r\r";
    static char ref[4096];
    size_t len = strlen(s), k;
    bool ok;
    uint32_t seed = 5;
    sse_run(s, len, NULL, 0, &ok);
    memcpy(ref, g_log, g_log_len + 1);
    CHECK(strstr(ref, "[e|1\n2]") != NULL);
    for (k = 0; k <= len; k++) { /* every byte position, incl. inside CRLF, UTF-8 and field names */
        sse_run(s, len, &k, 1, &ok);
        CHECK(ok);
        CHECK(strcmp(g_log, ref) == 0);
    }
    for (k = 0; k < 2000; k++) { /* random multi-cut chunkings */
        size_t cuts[12], n = 0, last = 0;
        while (n < 12) {
            last += test_rand(&seed) % 9;
            if (last >= len) {
                break;
            }
            cuts[n++] = last;
        }
        sse_run(s, len, cuts, n, &ok);
        CHECK(strcmp(g_log, ref) == 0);
    }
}

static void test_sse_overflow_and_abort(void)
{
    static cph_sse_t p;
    static char big[CPH_SSE_DATA_MAX + 100];
    memset(big, 'x', sizeof(big));
    memcpy(big, "data: ", 6);
    cph_sse_init(&p, log_event, NULL);
    CHECK(!cph_sse_feed(&p, big, sizeof(big)));
    CHECK_EQ(p.status, CPH_SSE_OVERFLOW);
    CHECK(!cph_sse_feed(&p, "\n\n", 2)); /* sticky */
    cph_sse_init(&p, log_event, NULL);
    {
        char ev[200];
        memset(ev, 'e', sizeof(ev));
        memcpy(ev, "event:", 6);
        CHECK(!cph_sse_feed(&p, ev, sizeof(ev)));
    }
}

static bool refuse(void *u, const char *e, const char *d, size_t l)
{
    (void)u;
    (void)e;
    (void)d;
    (void)l;
    return false;
}

static void test_sse_fuzz(void)
{
    static cph_sse_t p;
    static char buf[512];
    uint32_t seed = 77;
    unsigned it, events = 0;
    for (it = 0; it < 150000u; it++) {
        static const char *const toks[] = {"data: ", "data:", "event: ", "id: 1", ":c", "\n", "\r\n", "\r", "x",
                                           "\xD0\xBF", "{\"a\":1}", "data", "retry: 5"};
        size_t len = 0, i, ntok = test_rand(&seed) % 40;
        for (i = 0; i < ntok; i++) {
            const char *t = toks[test_rand(&seed) % 13u];
            size_t tl = strlen(t);
            if (len + tl < sizeof(buf)) {
                memcpy(buf + len, t, tl);
                len += tl;
            }
        }
        for (i = 0; i < 2 && len > 0; i++) {
            buf[test_rand(&seed) % len] = (char)test_rand(&seed);
        }
        cph_sse_init(&p, (it % 97 == 0) ? refuse : log_event, NULL);
        g_log_len = 0;
        (void)cph_sse_feed(&p, buf, len);
        (void)cph_sse_finish(&p);
        CHECK(p.data_len <= CPH_SSE_DATA_MAX && p.event_len <= CPH_SSE_EVENT_NAME_MAX);
        events += p.events;
    }
    printf("    150000 SSE fuzz iterations, %u events\n", events);
    CHECK(events > 1000);
}

/* ---- incremental speech extraction ---- */

static char g_sp[4096];
static size_t g_sp_len;

static void sp_emit(void *u, const char *b, size_t n)
{
    (void)u;
    if (g_sp_len + n < sizeof(g_sp)) {
        memcpy(g_sp + g_sp_len, b, n);
        g_sp_len += n;
        g_sp[g_sp_len] = '\0';
    }
}

static void scan_all(const char *json, size_t step, cph_jscan_t *s)
{
    size_t len = strlen(json), pos = 0;
    g_sp_len = 0;
    g_sp[0] = '\0';
    cph_jscan_init(s, sp_emit, NULL);
    while (pos < len) {
        size_t n = step == 0 ? len - pos : (len - pos < step ? len - pos : step);
        cph_jscan_feed(s, json + pos, n);
        pos += n;
    }
}

static void test_jscan(void)
{
    cph_jscan_t s;
    size_t step;
    static const char decoy[] =
        "```json\n{\"thought\":\"say \\\"speech_ru\\\": nothing\",\"motion_plan\":[{\"action\":\"x\",\"n\":[1,{\"speech_ru\":\"no\"}]}],"
        "\"mood\":\"happy\",\"speech_ru\":\"Привет \\\"мир\\\"\\n\\u0442\\u0435\\u0441\\u0442 \\ud83d\\ude00!\","
        "\"speech_ru\":\"second\",\"local_sfx\":\"none\"}\n```";
    for (step = 0; step <= 7; step++) {
        scan_all(decoy, step, &s);
        CHECK_STR(g_sp, "Привет \"мир\"\nтест \xF0\x9F\x98\x80!");
        CHECK(s.speech_done);
        CHECK_EQ(s.state, CPH_JS_DONE);
    }
    /* late key: emitted only when it comes */
    scan_all("{\"mood\":\"sad\",\"motion_plan\":[],\"speech_ru\":\"поздно\"}", 3, &s);
    CHECK_STR(g_sp, "поздно");
    /* not a string */
    scan_all("{\"speech_ru\":42,\"x\":\"y\"}", 1, &s);
    CHECK(s.speech_not_string);
    CHECK_EQ(g_sp_len, 0);
    /* lone surrogate / bad escape -> error, emission stops */
    scan_all("{\"speech_ru\":\"ok \\ud800 x\"}", 1, &s);
    CHECK_EQ(s.state, CPH_JS_ERROR);
    CHECK_STR(g_sp, "ok ");
    scan_all("{\"speech_ru\":\"a\\qb\"}", 0, &s);
    CHECK_EQ(s.state, CPH_JS_ERROR);
    /* nested key named speech_ru deeper than top level is ignored */
    scan_all("{\"a\":{\"speech_ru\":\"deep\"}}", 0, &s);
    CHECK_EQ(g_sp_len, 0);
}

/* Review 3 #10: the incremental scanner and the batch extraction pick the SAME object. Probe:
 * `[{"speech_ru":"A"}] {"speech_ru":"B",...}` (before: the scanner spoke "A", the validator took "B").
 * Differential property: random prefixes / suffixes of arrays (with speech_ru objects inside), scalars,
 * prose (with braces and quotes), decoy objects (valid without speech_ru, malformed before any speech_ru,
 * too deep), random feed splits. The emitted bytes equal the speech_ru string of the object the batch
 * extraction returns (none when it returns none / a non-string). Generator limit (documented): objects
 * that are malformed only AFTER their speech_ru key, or hold invalid scalars, are not generated - the
 * scanner commits to a candidate once speech is emitted, the final validator catches those (partial). */
static void test_jscan_candidates_match_batch(void)
{
    static const char *const pre[] = {
        "[{\"speech_ru\":\"A\"}] ", "[1,2,[3,{\"x\":\"]\"}]] ", "42 ", "true ", "\"str {\" ", "Вот ответ: ",
        "see {this} ", "He said \"{\" ok ", "{\"thought\":\"x\",\"mood\":\"sad\"} ", "{\"a\":,\"speech_ru\":\"bad\"} ",
        "{,\"speech_ru\":\"bad2\"} ", "{\"a\" \"b\"} ", "{\"a\":1 \"speech_ru\":\"Z\"} ",
        "{\"d\":[[[[[[[[[1]]]]]]]]],\"q\":1} ", "```json\n", "{} ", "[] ", "{\"n\":{\"speech_ru\":\"deep\"}} ", "\n",
        "{\"speech_ru\":\"C\",\"mood\":\"happy\"} ", "]", "}", ""};
    static const char *const mains[] = {"{\"speech_ru\":\"B\",\"mood\":\"happy\"}",
                                        "{\"mood\":\"sad\",\"speech_ru\":\"Привет \\\"мир\\\" \\u0442\"}",
                                        "{\"speech_ru\":7}", "{\"x\":[{\"speech_ru\":\"no\"}],\"speech_ru\":\"да\"}", ""};
    uint32_t seed = 11;
    unsigned it, compared = 0, picked = 0, none = 0;
    /* the probe itself */
    {
        cph_jscan_t js;
        scan_all("[{\"speech_ru\":\"A\"}] {\"speech_ru\":\"B\",\"mood\":\"happy\"}", 1, &js);
        CHECK_STR(g_sp, "B");
        CHECK(js.speech_done);
    }
    for (it = 0; it < 40000; it++) {
        static char doc[4000];
        size_t k, dl, np, step;
        cph_jscan_t js;
        bool wrapped, complex, sole;
        cJSON *root, *sp;
        doc[0] = '\0';
        seed = seed * 1103515245u + 12345u;
        np = (seed >> 8) % 4;
        for (k = 0; k < np; k++) {
            seed = seed * 1103515245u + 12345u;
            strcat(doc, pre[(seed >> 8) % (sizeof(pre) / sizeof(pre[0]))]);
        }
        seed = seed * 1103515245u + 12345u;
        strcat(doc, mains[(seed >> 8) % (sizeof(mains) / sizeof(mains[0]))]);
        seed = seed * 1103515245u + 12345u;
        np = (seed >> 8) % 3;
        for (k = 0; k < np; k++) {
            seed = seed * 1103515245u + 12345u;
            strcat(doc, " ");
            strcat(doc, pre[(seed >> 8) % (sizeof(pre) / sizeof(pre[0]))]);
        }
        dl = strlen(doc);
        seed = seed * 1103515245u + 12345u;
        step = 1 + (seed >> 8) % 11;
        g_sp_len = 0;
        g_sp[0] = '\0';
        cph_jscan_init(&js, sp_emit, NULL);
        for (k = 0; k < dl; k += step) {
            cph_jscan_feed(&js, doc + k, dl - k < step ? dl - k : step);
        }
        root = cph_json_parse_object_in_text(doc, dl, &wrapped, &complex, &sole);
        sp = root != NULL ? cJSON_GetObjectItemCaseSensitive(root, "speech_ru") : NULL;
        compared++;
        if (sp != NULL && cJSON_IsString(sp)) {
            picked++;
            if (strcmp(g_sp, sp->valuestring) != 0 || !js.speech_done) {
                printf("    doc: %s\n    scanner: '%s' batch: '%s'\n", doc, g_sp, sp->valuestring);
                CHECK_STR(g_sp, sp->valuestring);
                cJSON_Delete(root);
                break;
            }
        } else {
            none++;
            if (g_sp_len != 0) {
                printf("    doc: %s\n    scanner: '%s' batch: none\n", doc, g_sp);
                CHECK_EQ(g_sp_len, 0);
                cJSON_Delete(root);
                break;
            }
        }
        cJSON_Delete(root);
    }
    printf("    %u documents compared (%u with a speech, %u without)\n", compared, picked, none);
    CHECK(picked > 10000 && none > 1000);
}

/* ---- segmenter ---- */

static char g_segs[8192];
static size_t g_segs_len;
static unsigned g_nsegs;

static bool seg_cb(void *u, const char *t, size_t n)
{
    (void)u;
    if (g_segs_len + n + 2 < sizeof(g_segs)) {
        memcpy(g_segs + g_segs_len, t, n);
        g_segs_len += n;
        g_segs[g_segs_len++] = '|';
        g_segs[g_segs_len] = '\0';
    }
    g_nsegs++;
    return true;
}

static void segment(const char *text, uint16_t min_c, uint16_t max_c, size_t step, cph_contract_limits_t *lim)
{
    static cph_segmenter_t g;
    cph_segmenter_cfg_t c;
    size_t len = strlen(text), pos = 0;
    c.min_chars = min_c;
    c.max_chars = max_c;
    g_segs_len = 0;
    g_segs[0] = '\0';
    g_nsegs = 0;
    cph_segmenter_init(&g, &c, lim, seg_cb, NULL);
    while (pos < len) {
        size_t n = step == 0 ? len - pos : (len - pos < step ? len - pos : step);
        cph_segmenter_feed(&g, text + pos, n);
        pos += n;
    }
    cph_segmenter_finish(&g);
}

/* Concatenation of segments (without separators) must equal the validator's speech for the same text. */
static void check_equal_to_validator(const char *text)
{
    char json[3000], cat[3000];
    cph_reply_t r;
    size_t i, o = 0;
    cJSON *js = cJSON_CreateString(text);
    char *esc = cJSON_PrintUnformatted(js);
    snprintf(json, sizeof(json), "{\"speech_ru\":%s}", esc);
    cJSON_free(esc);
    cJSON_Delete(js);
    REQUIRE(cph_contract_parse(json, strlen(json), NULL, &r) == CPH_CONTRACT_OK);
    for (i = 0; i < g_segs_len; i++) {
        if (g_segs[i] != '|') {
            cat[o++] = g_segs[i];
        }
    }
    cat[o] = '\0';
    CHECK_STR(cat, r.speech);
}

static void test_segmenter(void)
{
    size_t step;
    for (step = 0; step <= 5; step++) {
        segment("  Привет! Меня зовут Кибер, я робот. А ты кто такой? Давай дружить…", 10, 140, step, NULL);
        CHECK_STR(g_segs, "Привет! Меня зовут Кибер, я робот.| А ты кто такой?| Давай дружить…|");
        check_equal_to_validator("  Привет! Меня зовут Кибер, я робот. А ты кто такой? Давай дружить…");
    }
    /* decimals, abbreviations, ellipsis "...", closing quotes, newline */
    segment("Число 3.5 больше трёх. Т.е. это правда, т.д. и т.п. Он сказал: «Ого!» Потом... тишина\nКонец истории", 10, 140,
            1, NULL);
    CHECK_STR(g_segs, "Число 3.5 больше трёх.| Т.е. это правда, т.д. и т.п. Он сказал: «Ого!»| Потом... тишина| Конец истории|");
    check_equal_to_validator("Число 3.5 больше трёх. Т.е. это правда, т.д. и т.п. Он сказал: «Ого!» Потом... тишина\nКонец истории");
    /* minimum length merges short sentences */
    segment("Да. Нет. Может быть. Хорошо, договорились!", 25, 140, 0, NULL);
    CHECK_STR(g_segs, "Да. Нет. Может быть. Хорошо, договорились!|");
    /* a very long sentence is cut at a space; emoji never split */
    segment("Это очень длинное предложение без точки которое идёт и идёт \xF0\x9F\x98\x80 и не кончается никогда совсем", 10, 30,
            1, NULL);
    CHECK(g_nsegs >= 3);
    CHECK(cph_utf8_valid(g_segs, g_segs_len, NULL));
    check_equal_to_validator("Это очень длинное предложение без точки которое идёт и идёт \xF0\x9F\x98\x80 и не кончается никогда совсем");
    /* control characters / tabs become spaces, leading ones vanish */
    segment("\x01\t Раз\x02два. Три четыре пять шесть.\x07", 5, 140, 2, NULL);
    check_equal_to_validator("\x01\t Раз\x02два. Три четыре пять шесть.\x07");
    /* cumulative cap: nothing beyond the limit is emitted */
    {
        cph_contract_limits_t l = cph_contract_limits_default();
        l.speech_max_chars = 30;
        segment("Первое предложение тут. Второе предложение уже не влезет точно.", 10, 140, 0, &l);
        CHECK_STR(g_segs, "Первое предложение тут.|");
    }
    /* invalid UTF-8 blocks further output */
    segment("Хорошая часть. Плохая \xC0\x80 часть.", 5, 140, 0, NULL);
    CHECK_STR(g_segs, "Хорошая часть.|");
}

/* ---- streamed adapters: transcripts split at every byte ---- */

static const char k_contract[] =
    "{\"speech_ru\":\"Привет! Я Кибер, маленький робот. А ты любишь динозавров?\",\"mood\":\"happy\","
    "\"eye_color_hex\":\"#FFD030\",\"local_sfx\":\"giggle\",\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,"
    "\"duration_ms\":600}],\"thought\":\"поздороваться\"}";

/* Builds an Anthropic SSE transcript that carries `text` in pieces of `piece` bytes (never inside a UTF-8
 * sequence of the JSON text, as the API sends whole characters), with optional tail events. */
static size_t anth_sse(char *out, size_t cap, const char *text, size_t piece, const char *stop_reason, bool error_mid)
{
    size_t n = 0, pos = 0, len = strlen(text);
    n += (size_t)snprintf(out + n, cap - n,
                          "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\",\"type\":"
                          "\"message\",\"role\":\"assistant\",\"model\":\"claude-haiku-5-5\",\"content\":[],\"stop_reason\":null,"
                          "\"usage\":{\"input_tokens\":900,\"cache_read_input_tokens\":1500,\"output_tokens\":1}}}\n\n"
                          "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":"
                          "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"\"}}\n\n"
                          "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
                          "{\"type\":\"signature_delta\",\"signature\":\"EqQB\"}}\n\n"
                          "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
                          "event: ping\ndata: {\"type\": \"ping\"}\n\n"
                          "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":"
                          "{\"type\":\"text\",\"text\":\"\"}}\n\n");
    while (pos < len) {
        size_t k = len - pos < piece ? len - pos : piece;
        char frag[256];
        cJSON *s;
        char *esc;
        while (pos + k < len && ((unsigned char)text[pos + k] & 0xC0u) == 0x80u) {
            k++;
        }
        memcpy(frag, text + pos, k);
        frag[k] = '\0';
        s = cJSON_CreateString(frag);
        esc = cJSON_PrintUnformatted(s);
        n += (size_t)snprintf(out + n, cap - n,
                              "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":"
                              "{\"type\":\"text_delta\",\"text\":%s}}\n\n",
                              esc);
        cJSON_free(esc);
        cJSON_Delete(s);
        pos += k;
        if (error_mid && pos > len / 2) {
            n += (size_t)snprintf(out + n, cap - n,
                                  "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
                                  "\"message\":\"Overloaded\"}}\n\n");
            return n;
        }
    }
    n += (size_t)snprintf(out + n, cap - n,
                          "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
                          "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"%s\","
                          "\"stop_sequence\":null},\"usage\":{\"output_tokens\":120}}\n\n"
                          "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
                          stop_reason);
    return n;
}

static size_t oai_sse(char *out, size_t cap, const char *text, size_t piece, const char *finish)
{
    size_t n = 0, pos = 0, len = strlen(text);
    n += (size_t)snprintf(out + n, cap - n,
                          "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"model\":\"deepseek-chat\",\"choices\":[{"
                          "\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"},\"finish_reason\":null}]}\n\n"
                          "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{"
                          "\"reasoning_content\":\"думаю\"},\"finish_reason\":null}]}\n\n");
    while (pos < len) {
        size_t k = len - pos < piece ? len - pos : piece;
        char frag[256];
        cJSON *s;
        char *esc;
        while (pos + k < len && ((unsigned char)text[pos + k] & 0xC0u) == 0x80u) {
            k++;
        }
        memcpy(frag, text + pos, k);
        frag[k] = '\0';
        s = cJSON_CreateString(frag);
        esc = cJSON_PrintUnformatted(s);
        n += (size_t)snprintf(out + n, cap - n,
                              "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":"
                              "{\"content\":%s},\"finish_reason\":null}]}\n\n",
                              esc);
        cJSON_free(esc);
        cJSON_Delete(s);
        pos += k;
    }
    n += (size_t)snprintf(out + n, cap - n,
                          "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{},"
                          "\"finish_reason\":\"%s\"}]}\n\n"
                          "data: {\"id\":\"c1\",\"choices\":[],\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":70}}\n\n"
                          "data: [DONE]\n\n",
                          finish);
    return n;
}

static char g_text[8192];
static size_t g_text_len;

static void collect_text(void *u, const char *t, size_t n)
{
    (void)u;
    if (g_text_len + n < sizeof(g_text)) {
        memcpy(g_text + g_text_len, t, n);
        g_text_len += n;
        g_text[g_text_len] = '\0';
    }
}

typedef struct {
    const cph_adapter_t *ad;
    cph_provider_cfg_t cfg;
    cph_stream_out_t out;
} adapter_ctx_t;

static bool to_adapter(void *u, const char *e, const char *d, size_t l)
{
    adapter_ctx_t *a = (adapter_ctx_t *)u;
    a->ad->stream_event(&a->cfg, e, d, l, &a->out);
    return true;
}

static void run_adapter_split(const cph_adapter_t *ad, const char *sse, size_t len, size_t cut, adapter_ctx_t *a)
{
    static cph_sse_t p;
    memset(a, 0, sizeof(*a));
    a->ad = ad;
    cph_provider_cfg_defaults(&a->cfg);
    a->cfg.api_key = "sk-test-SECRET";
    a->out.on_text = collect_text;
    g_text_len = 0;
    g_text[0] = '\0';
    cph_sse_init(&p, to_adapter, a);
    (void)cph_sse_feed(&p, sse, cut);
    (void)cph_sse_feed(&p, sse + cut, len - cut);
    (void)cph_sse_finish(&p);
}

static void test_adapter_transcripts_every_split(void)
{
    static char sse[16384];
    adapter_ctx_t a;
    size_t n, cut;
    n = anth_sse(sse, sizeof(sse), k_contract, 7, "end_turn", false);
    for (cut = 0; cut <= n; cut++) {
        run_adapter_split(&cph_adapter_anthropic, sse, n, cut, &a);
        if (strcmp(g_text, k_contract) != 0 || a.out.outcome != CPH_OUT_OK || !a.out.done) {
            CHECK(0);
            break;
        }
    }
    CHECK(a.out.got_stop);
    CHECK_EQ(a.out.usage.input_tokens, 900);
    CHECK_EQ(a.out.usage.output_tokens, 120);
    CHECK_EQ(a.out.usage.cache_read_input_tokens, 1500);
    CHECK_EQ(a.out.pings, 1);
    CHECK_EQ(a.out.thinking_deltas, 1);
    n = oai_sse(sse, sizeof(sse), k_contract, 5, "stop");
    for (cut = 0; cut <= n; cut++) {
        run_adapter_split(&cph_adapter_openai_compat, sse, n, cut, &a);
        if (strcmp(g_text, k_contract) != 0 || a.out.outcome != CPH_OUT_OK || !a.out.done) {
            CHECK(0);
            break;
        }
    }
    CHECK_EQ(a.out.reasoning_deltas, 1);
    CHECK_EQ(a.out.usage.output_tokens, 70);
    /* stop reasons and errors mid-stream */
    n = anth_sse(sse, sizeof(sse), k_contract, 9, "max_tokens", false);
    run_adapter_split(&cph_adapter_anthropic, sse, n, n / 3, &a);
    CHECK_EQ(a.out.outcome, CPH_OUT_TRUNCATED);
    n = anth_sse(sse, sizeof(sse), k_contract, 9, "refusal", false);
    run_adapter_split(&cph_adapter_anthropic, sse, n, 1, &a);
    CHECK_EQ(a.out.outcome, CPH_OUT_REFUSED);
    n = anth_sse(sse, sizeof(sse), k_contract, 9, "end_turn", true);
    run_adapter_split(&cph_adapter_anthropic, sse, n, 2, &a);
    CHECK(a.out.done);
    CHECK(!a.out.got_stop);
    CHECK_EQ(a.out.outcome, CPH_OUT_HTTP_SERVER);
    CHECK_STR(a.out.error_type, "overloaded_error");
    n = oai_sse(sse, sizeof(sse), k_contract, 9, "length");
    run_adapter_split(&cph_adapter_openai_compat, sse, n, 3, &a);
    CHECK_EQ(a.out.outcome, CPH_OUT_TRUNCATED);
    {
        static const char err[] = "data: {\"error\":{\"message\":\"boom sk-test-SECRET\",\"type\":\"server_error\"}}\n\n";
        run_adapter_split(&cph_adapter_openai_compat, err, strlen(err), 4, &a);
        CHECK(a.out.done);
        CHECK_EQ(a.out.outcome, CPH_OUT_HTTP_SERVER);
        CHECK(strstr(a.out.error_message, "SECRET") == NULL);
    }
}

static void test_stream_request_bodies(void)
{
    cph_provider_t p;
    cph_request_t req;
    cph_prompt_parts_t parts;
    static char url[320], auth[512], body[32768], scratch[16384];
    cph_history_t hist;
    cJSON *b, *schema;
    cph_history_init(&hist, 0, 0);
    parts.static_prompt = "S";
    parts.dynamic_prompt = "D";
    parts.history = &hist;
    parts.user_text = "hi";
    memset(&req, 0, sizeof(req));
    req.url = url;
    req.url_cap = sizeof(url);
    req.auth_value = auth;
    req.auth_cap = sizeof(auth);
    req.body = body;
    req.body_cap = sizeof(body);
    req.scratch = scratch;
    req.scratch_cap = sizeof(scratch);
    req.stream = true;
    schema = (cJSON *)cph_contract_schema_create();
    cph_provider_cfg_defaults(&p.cfg);
    p.adapter = &cph_adapter_anthropic;
    p.cfg.name = "c";
    p.cfg.base_url = "https://api.anthropic.com";
    p.cfg.model = "claude-haiku-5-5";
    p.cfg.api_key = "k";
    REQUIRE(p.adapter->build_request(&p.cfg, &parts, schema, &req) == CPH_OK);
    b = cJSON_Parse(body);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(b, "stream")));
    CHECK_EQ(cJSON_GetArraySize(b), 6);
    cJSON_Delete(b);
    p.adapter = &cph_adapter_openai_compat;
    p.cfg.openai.stream_include_usage = true;
    REQUIRE(p.adapter->build_request(&p.cfg, &parts, schema, &req) == CPH_OK);
    b = cJSON_Parse(body);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(b, "stream")));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(b, "stream_options"), "include_usage")));
    cJSON_Delete(b);
    /* schema order: speech_ru first, thought last */
    {
        const cJSON *props = cJSON_GetObjectItemCaseSensitive(schema, "properties");
        CHECK_STR(props->child->string, "speech_ru");
        CHECK_STR(cJSON_GetArrayItem(props, cJSON_GetArraySize(props) - 1)->string, "thought");
    }
    cJSON_Delete(schema);
}

/* ---- harness ask_stream ---- */

static fake_net_t g_net;
static cph_harness_t g_h;
static char *g_ws;
static cph_result_t g_res;
static cph_stream_state_t g_st;
static char g_spoken[4096];
static size_t g_spoken_len;
static unsigned g_seg_count;
static uint32_t g_first_seg_at;

static bool on_seg(void *u, const char *t, size_t n, uint32_t idx)
{
    (void)u;
    if (g_seg_count == 0) {
        g_first_seg_at = g_net.now;
    }
    CHECK_EQ(idx, g_seg_count);
    if (g_spoken_len + n < sizeof(g_spoken)) {
        memcpy(g_spoken + g_spoken_len, t, n);
        g_spoken_len += n;
        g_spoken[g_spoken_len] = '\0';
    }
    g_seg_count++;
    return true;
}

static void setup(const fake_step_t *s, size_t n, const fake_extra_t *x, bool stream0, bool stream1)
{
    static cph_provider_t ps[2];
    cph_harness_config_t c;
    cph_provider_cfg_defaults(&ps[0].cfg);
    ps[0].adapter = &cph_adapter_anthropic;
    ps[0].cfg.name = "claude";
    ps[0].cfg.base_url = "https://api.anthropic.com";
    ps[0].cfg.model = "claude-haiku-5-5";
    ps[0].cfg.api_key = "sk-ant-key0123456789";
    ps[0].cfg.stream = stream0;
    cph_provider_cfg_defaults(&ps[1].cfg);
    ps[1].adapter = &cph_adapter_openai_compat;
    ps[1].cfg.name = "deepseek";
    ps[1].cfg.base_url = "https://api.deepseek.com";
    ps[1].cfg.model = "deepseek-chat";
    ps[1].cfg.api_key = "sk-ds-key0123456789";
    ps[1].cfg.stream = stream1;
    fake_init(&g_net, s, n);
    g_net.extras = x;
    cph_harness_config_defaults(&c);
    c.providers = ps;
    c.provider_count = 2;
    c.transport = fake_transport(&g_net);
    c.clock = fake_clock(&g_net);
    c.workspace_bytes = cph_harness_workspace_size(&c);
    if (g_ws == NULL) {
        g_ws = (char *)malloc(c.workspace_bytes);
    }
    c.workspace = g_ws;
    if (cph_harness_init(&g_h, &c) != CPH_OK) {
        fprintf(stderr, "init failed\n");
    }
    g_spoken_len = 0;
    g_spoken[0] = '\0';
    g_seg_count = 0;
    g_first_seg_at = 0;
}

static cph_status_t ask_stream(void)
{
    cph_stream_callbacks_t cb;
    cph_stream_callbacks_init(&cb);
    cb.on_segment = on_seg;
    cb.user = NULL;
    cb.segmenter = cph_segmenter_defaults();
    return cph_harness_ask_stream(&g_h, &g_st, &g_ctx_known, "Привет", strlen("Привет"), &cb, &g_res);
}

static char g_sse0[16384], g_sse1[16384];

static void test_ask_stream_success(void)
{
    fake_step_t s[1];
    fake_extra_t x[1];
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = g_sse0;
    s[0].elapsed_ms = 300; /* time to first byte */
    x[0].chunk = 40;
    x[0].chunk_gap_ms = 10;
    (void)anth_sse(g_sse0, sizeof(g_sse0), k_contract, 6, "end_turn", false);
    setup(s, 1, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK_EQ(g_res.source, CPH_SRC_LLM);
    CHECK(!g_res.partial);
    CHECK_STR(g_res.reply.speech, "Привет! Я Кибер, маленький робот. А ты любишь динозавров?");
    CHECK_STR(g_spoken, g_res.reply.speech); /* concatenation of segments == validated speech */
    CHECK(g_seg_count >= 2);
    CHECK_EQ(g_res.reply.plan_len, 1);
    CHECK_EQ(g_res.reply.mood, CPH_MOOD_HAPPY);
    CHECK(g_res.attempts[0].streamed);
    CHECK(g_res.attempts[0].ttft_ms >= 300);
    CHECK(g_res.attempts[0].ttfs_ms > g_res.attempts[0].ttft_ms);
    CHECK(g_res.attempts[0].ttfs_ms < g_res.attempts[0].latency_ms); /* first sentence before the end */
    CHECK_EQ(g_res.usage.output_tokens, 120);
    CHECK(strstr(g_net.body, "\"stream\":true") != NULL);
    CHECK_EQ(g_net.stalls[0], 3000);
    CHECK_EQ(cph_history_count(cph_harness_history(&g_h)), 1);
    /* OpenAI-compatible streamed fallback path (primary refused before any speech) */
    memset(s, 0, sizeof(s));
}

static void test_ask_stream_commit_matrix(void)
{
    fake_step_t s[3];
    fake_extra_t x[3];
    size_t n0;
    /* 1. fails BEFORE the first segment (529 error event early) -> retry on the same provider -> next */
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    {
        static const char early_err[] =
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":5}}}\n\n"
            "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n";
        s[0].status = 200;
        s[0].body = early_err;
        s[1].status = 200;
        s[1].body = early_err;
        s[2].status = 200;
        s[2].body = g_sse1;
        (void)oai_sse(g_sse1, sizeof(g_sse1), k_contract, 8, "stop");
        setup(s, 3, x, true, true);
        REQUIRE(ask_stream() == CPH_OK);
        CHECK_EQ(g_net.calls, 3);
        CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_HTTP_SERVER);
        CHECK_EQ(g_res.provider_index, 1);
        CHECK(!g_res.partial);
        CHECK_STR(g_spoken, g_res.reply.speech);
    }
    /* 2. dies AFTER the first segment -> partial, no retry, no second answer */
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    n0 = anth_sse(g_sse0, sizeof(g_sse0), k_contract, 6, "end_turn", false);
    s[0].status = 200;
    s[0].body = g_sse0;
    s[1].status = 200;
    s[1].body = g_sse1;
    x[0].chunk = 30;
    x[0].fail_after_bytes = n0 * 3 / 4; /* well after "Привет! Я Кибер, маленький робот." */
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK_EQ(g_net.calls, 1);
    CHECK(g_res.partial);
    CHECK(g_seg_count >= 1);
    CHECK_STR(g_res.reply.speech, g_spoken);
    CHECK_EQ(g_res.reply.plan_len, 0);
    CHECK_EQ(g_res.reply.mood, CPH_MOOD_NEUTRAL);
    CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_NETWORK);
    /* review L3: what the robot said is the assistant turn, marked as interrupted */
    REQUIRE(cph_history_count(cph_harness_history(&g_h)) == 1);
    {
        const char *u, *as;
        size_t ul, al;
        cJSON *j;
        REQUIRE(cph_history_get(cph_harness_history(&g_h), 0, &u, &ul, &as, &al));
        j = cJSON_ParseWithLength(as, al);
        REQUIRE(j != NULL);
        CHECK_STR(cJSON_GetObjectItemCaseSensitive(j, "speech_ru")->valuestring, g_spoken);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "interrupted")));
        CHECK_EQ(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(j, "motion_plan")), 0);
        cJSON_Delete(j);
    }
    /* 3. stall after the first segment -> partial; stall before -> fallback */
    x[0].fail_after_bytes = 0;
    x[0].stall_after_bytes = n0 * 3 / 4;
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK(g_res.partial);
    CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_TIMEOUT);
    CHECK_EQ(g_net.calls, 1);
    x[0].stall_after_bytes = 200; /* still inside message_start */
    (void)oai_sse(g_sse1, sizeof(g_sse1), k_contract, 8, "stop");
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK(!g_res.partial);
    CHECK_EQ(g_res.provider_index, 1);
    CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_TIMEOUT);
    CHECK_STR(g_spoken, g_res.reply.speech);
    /* 4. refusal / max_tokens after speech -> partial; refusal before speech (speech_ru late) -> fallback */
    memset(x, 0, sizeof(x));
    (void)anth_sse(g_sse0, sizeof(g_sse0), k_contract, 6, "max_tokens", false);
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK(g_res.partial);
    CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_TRUNCATED);
    CHECK_EQ(g_net.calls, 1);
    {
        static const char late[] = "{\"mood\":\"sad\",\"eye_color_hex\":\"#000000\",\"local_sfx\":\"none\",\"motion_plan\":[],"
                                   "\"thought\":\"t\",\"speech_ru\":\"Сейчас скажу что-то длинное и интересное. Вот.\"}";
        (void)anth_sse(g_sse0, sizeof(g_sse0), "", 6, "refusal", false); /* refusal: no text at all */
        setup(s, 2, x, true, true);
        REQUIRE(ask_stream() == CPH_OK);
        CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_REFUSED);
        CHECK_EQ(g_net.calls, 2);
        CHECK(!g_res.partial);
        CHECK_EQ(g_res.provider_index, 1);
        /* late speech key on success: correct, only later */
        (void)anth_sse(g_sse0, sizeof(g_sse0), late, 6, "end_turn", false);
        setup(s, 1, x, true, true);
        REQUIRE(ask_stream() == CPH_OK);
        CHECK_STR(g_spoken, "Сейчас скажу что-то длинное и интересное. Вот.");
        CHECK_EQ(g_res.reply.mood, CPH_MOOD_SAD);
    }
    /* 5. invalid final document after speech (wrong type of mood) -> partial, motions never released */
    {
        static const char bad[] = "{\"speech_ru\":\"Это первая фраза ответа, и она длинная. А вот вторая.\",\"mood\":42,"
                                  "\"motion_plan\":[{\"action\":\"sly_creep\",\"param\":30,\"duration_ms\":2000}]}";
        (void)anth_sse(g_sse0, sizeof(g_sse0), bad, 6, "end_turn", false);
        setup(s, 2, x, true, true);
        REQUIRE(ask_stream() == CPH_OK);
        CHECK(g_res.partial);
        CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_INVALID_CONTRACT);
        CHECK_EQ(g_res.reply.plan_len, 0);
        CHECK_STR(g_res.reply.speech, g_spoken);
        CHECK_EQ(g_net.calls, 1);
    }
    /* 6. HTTP error status on a stream request -> buffered classification (401: no retry -> next) */
    memset(s, 0, sizeof(s));
    s[0].status = 401;
    s[0].body = "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"x\"}}";
    s[1].status = 200;
    s[1].body = g_sse1;
    (void)oai_sse(g_sse1, sizeof(g_sse1), k_contract, 8, "stop");
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK_EQ(g_res.attempts[0].outcome, CPH_OUT_HTTP_AUTH);
    CHECK_STR(g_res.attempts[0].error_type, "authentication_error");
    CHECK_EQ(g_res.provider_index, 1);
    /* 7. stream disabled for both providers: buffered requests, segments after validation */
    memset(s, 0, sizeof(s));
    {
        static char buffered[4096];
        cJSON *t = cJSON_CreateString(k_contract);
        char *esc = cJSON_PrintUnformatted(t);
        snprintf(buffered, sizeof(buffered),
                 "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":%s}],\"stop_reason\":\"end_turn\"}", esc);
        cJSON_free(esc);
        cJSON_Delete(t);
        s[0].status = 200;
        s[0].body = buffered;
        setup(s, 1, x, false, false);
        REQUIRE(ask_stream() == CPH_OK);
        CHECK(!g_res.attempts[0].streamed);
        CHECK(strstr(g_net.body, "\"stream\"") == NULL);
        CHECK_STR(g_spoken, g_res.reply.speech);
        CHECK(g_seg_count >= 2);
    }
    /* 8. deadline: a stream that keeps running hits the attempt timeout -> canned if nothing was said */
    memset(s, 0, sizeof(s));
    s[0].status = 200;
    s[0].body = g_sse0;
    s[0].elapsed_ms = 99999;
    s[1].status = 200;
    s[1].body = g_sse1;
    s[1].elapsed_ms = 99999;
    setup(s, 2, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK_EQ(g_res.source, CPH_SRC_CANNED);
    CHECK_EQ(g_res.total_ms, 8000);
}

static void test_ask_stream_mismatch(void)
{
    /* Review M4: this document used to make the stream speak more than the validator kept (raw-text clip
     * at a sentence end vs. segmenter cap) -> mismatch -> partial. With ONE cap definition the stream and
     * the validator agree: the answer is complete, clipped, and every spoken byte is in speech_ru. */
    static const char doc[] = "{\"speech_ru\":\"Это первая длинная фраза для проверки. дальше идут слова без точки и без "
                              "конца совсем вообще никогда\",\"mood\":\"happy\"}";
    fake_step_t s[1];
    fake_extra_t x[1];
    cph_stream_callbacks_t cb;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    (void)anth_sse(g_sse0, sizeof(g_sse0), doc, 5, "end_turn", false);
    s[0].status = 200;
    s[0].body = g_sse0;
    setup(s, 1, x, true, true);
    g_h.cfg.limits.speech_max_chars = 60;
    cph_stream_callbacks_init(&cb);
    cb.on_segment = on_seg;
    cb.user = NULL;
    cb.segmenter.min_chars = 10;
    cb.segmenter.max_chars = 20;
    REQUIRE(cph_harness_ask_stream(&g_h, &g_st, &g_ctx_known, "x", 1, &cb, &g_res) == CPH_OK);
    CHECK(!g_res.speech_mismatch);
    CHECK(!g_res.partial);
    CHECK(g_res.reply.repairs & CPH_REPAIR_SPEECH_CLIPPED);
    CHECK_STR(g_res.reply.speech, g_spoken);
    CHECK(g_res.reply.speech_chars <= 60);
}

/* Review M4, the reviewer's case E: 250 escaped zero-width spaces before four sentences. Before: the raw
 * text clip counted the invisible characters, the stream did not -> all four sentences spoken, then
 * mismatch -> partial, mood / motions lost. */
static void test_ask_stream_invisible_heavy(void)
{
    static char doc[4000], zw[2000];
    fake_step_t s[1];
    fake_extra_t x[1];
    int k;
    zw[0] = '\0';
    for (k = 0; k < 250; k++) {
        strcat(zw, "\\u200b");
    }
    snprintf(doc, sizeof(doc), "{\"speech_ru\":\"%sПервое предложение здесь стоит. Второе предложение тоже есть тут. "
                               "Третье предложение завершает речь. Четвёртое предложение тоже.\",\"mood\":\"happy\","
                               "\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":600}]}", zw);
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    (void)anth_sse(g_sse0, sizeof(g_sse0), doc, 40, "end_turn", false);
    s[0].status = 200;
    s[0].body = g_sse0;
    setup(s, 1, x, true, true);
    REQUIRE(ask_stream() == CPH_OK);
    CHECK(!g_res.partial);
    CHECK(!g_res.speech_mismatch);
    CHECK_STR(g_res.reply.speech, g_spoken);
    CHECK_EQ(g_seg_count, 4);
    CHECK_EQ(g_res.reply.plan_len, 1);
    CHECK_EQ(g_res.reply.mood, CPH_MOOD_HAPPY);
}

/* Review M4 property (incl. the reviewer's t_seg.c token set): random documents, over-cap and
 * invisible-character-heavy ones included, random limits and segmenter settings, random feed splits:
 * the concatenation of the emitted segments is ALWAYS the validated speech_ru. */
static char g_pcat[2048];
static size_t g_pcl;
static cph_segmenter_t g_pseg;
static bool pseg_cb(void *u, const char *t, size_t n)
{
    (void)u;
    if (g_pcl + n < sizeof(g_pcat)) {
        memcpy(g_pcat + g_pcl, t, n);
        g_pcl += n;
        g_pcat[g_pcl] = '\0';
    }
    return true;
}
static void pemit(void *u, const char *b, size_t n)
{
    (void)u;
    cph_segmenter_feed(&g_pseg, b, n);
}

static void test_speech_cap_property(void)
{
    static const char *const toks[] = {"Привет", " ", "  ", ".", "!", "?", "\\n", "\\t", "\\u0001", "\\u200b", "\\u00a0",
                                       "\\u2028", "\\ud83d\\ude00", "т.е.", "3.5", "…", "\\\"", "«", "»", "слово", "ab",
                                       "\\u0085", "\\u202e", "\\u3000", "\\ufeff", "\\r", "x", "\\u200b\\u200b\\u200b\\u200b",
                                       " очень длинное слово без конца", "Предложение. "};
    uint32_t seed = 7;
    unsigned it, checked = 0, clipped = 0;
    for (it = 0; it < 60000; it++) {
        static char speech[6000], doc[6200];
        size_t k, nt, step, dl;
        cph_jscan_t js;
        cph_reply_t r;
        cph_contract_limits_t lim = cph_contract_limits_default();
        cph_segmenter_cfg_t sc;
        speech[0] = '\0';
        seed = seed * 1103515245u + 12345u;
        nt = 1 + (seed >> 8) % 120;
        for (k = 0; k < nt; k++) {
            seed = seed * 1103515245u + 12345u;
            strcat(speech, toks[(seed >> 8) % (sizeof(toks) / sizeof(toks[0]))]);
        }
        seed = seed * 1103515245u + 12345u;
        lim.speech_max_chars = (uint16_t)(5 + (seed >> 8) % 300);
        lim.speech_max_bytes = (uint16_t)(10 + (seed >> 12) % 760);
        snprintf(doc, sizeof(doc), "{\"speech_ru\":\"%s\",\"mood\":\"happy\"}", speech);
        dl = strlen(doc);
        if (cph_contract_parse(doc, dl, &lim, &r) != CPH_CONTRACT_OK) {
            continue;
        }
        checked++;
        clipped += (r.repairs & CPH_REPAIR_SPEECH_CLIPPED) != 0;
        seed = seed * 1103515245u + 12345u;
        sc.min_chars = (uint16_t)(1 + (seed >> 8) % 40);
        sc.max_chars = (uint16_t)(sc.min_chars + 10 + (seed >> 16) % 150);
        g_pcl = 0;
        g_pcat[0] = '\0';
        cph_segmenter_init(&g_pseg, &sc, &lim, pseg_cb, NULL);
        cph_jscan_init(&js, pemit, NULL);
        step = 1 + (seed >> 4) % 9;
        for (k = 0; k < dl; k += step) {
            size_t n = dl - k < step ? dl - k : step;
            cph_jscan_feed(&js, doc + k, n);
            if (js.speech_done) {
                break;
            }
        }
        cph_segmenter_finish(&g_pseg);
        if (g_pcl != r.speech_len || memcmp(g_pcat, r.speech, g_pcl) != 0) {
            CHECK_STR(g_pcat, r.speech);
            break;
        }
    }
    printf("    %u documents compared, %u over the cap\n", checked, clipped);
    CHECK(checked > 20000);
    CHECK(clipped > 2000);
}

/* ---- streaming dialogue turn: TTS of sentence 1 while the LLM stream is still open ---- */

static fake_net_t g_tts_net;
static cph_stt_t g_stt;
static cph_tts_t g_tts;
static cph_dialog_result_t g_turn;
static uint8_t g_pcm[16000];
static uint8_t g_audio[3200];
static size_t g_sink_bytes;

static bool sink_w(void *u, const uint8_t *p, size_t n)
{
    (void)u;
    (void)p;
    g_sink_bytes += n;
    return true;
}

static void test_dialog_turn_stream(void)
{
    static const char dg[] = "{\"metadata\":{\"duration\":0.5},\"results\":{\"channels\":[{\"alternatives\":[{\"transcript\":"
                             "\"Привет!\",\"confidence\":0.9}]}]}}";
    fake_step_t s[2], ts[4];
    fake_extra_t x[2], tx[4];
    cph_stt_cfg_t sc;
    cph_tts_cfg_t tc;
    cph_dialog_t d;
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_audio_sink_t sk;
    size_t i;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    memset(ts, 0, sizeof(ts));
    memset(tx, 0, sizeof(tx));
    s[0].status = 200;
    s[0].body = dg;
    s[0].elapsed_ms = 400;
    s[1].status = 200;
    s[1].body = g_sse0;
    s[1].elapsed_ms = 300;
    x[1].chunk = 40;
    x[1].chunk_gap_ms = 20;
    (void)anth_sse(g_sse0, sizeof(g_sse0), k_contract, 6, "end_turn", false);
    for (i = 0; i < 4; i++) {
        ts[i].status = 200;
        ts[i].body = (const char *)g_audio;
        ts[i].elapsed_ms = 150;
        tx[i].body_len = sizeof(g_audio);
        tx[i].chunk = 100;
    }
    setup(s, 2, x, true, true);
    fake_init(&g_tts_net, ts, 4);
    g_tts_net.extras = tx;
    g_tts_net.nowp = &g_net.now; /* one clock for both connections */
    cph_stt_cfg_defaults(&sc);
    sc.api_key = "dg-k";
    REQUIRE(cph_stt_init(&g_stt, &cph_stt_deepgram, &sc, fake_transport(&g_net), fake_clock(&g_net), 7000) == CPH_OK);
    cph_tts_cfg_defaults(&tc);
    tc.api_key = "el-k";
    tc.voice_id = "v";
    REQUIRE(cph_tts_init(&g_tts, &cph_tts_elevenlabs, &tc, fake_transport(&g_tts_net), fake_clock(&g_net), 20000) == CPH_OK);
    cph_dialog_init(&d);
    d.stt = &g_stt;
    d.llm = &g_h;
    d.tts = &g_tts;
    d.clock = fake_clock(&g_net);
    d.stream_state = &g_st;
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    cph_audio_sink_init(&sk, sink_w, NULL);
    g_sink_bytes = 0;
    REQUIRE(cph_dialog_turn_stream(&d, &src, 0, &g_ctx_known, &sk, &g_turn) == CPH_OK);
    CHECK_EQ(g_turn.canned, CPH_CANNED_NONE);
    CHECK(g_turn.llm_streamed);
    CHECK(g_turn.tts_segments >= 2);
    CHECK_EQ(g_tts_net.calls, g_turn.tts_segments);
    CHECK_STR(g_turn.spoken, g_turn.llm.reply.speech);
    CHECK_EQ(g_sink_bytes, g_turn.tts_segments * sizeof(g_audio));
    /* first audio came before the LLM stream finished */
    CHECK(g_turn.end_to_first_audio_ms > 0);
    CHECK(g_turn.end_to_first_audio_ms < g_turn.stt_ms + g_turn.llm_ms);
    CHECK_EQ(g_turn.end_to_first_audio_ms, g_turn.stt_ms + g_turn.llm_first_segment_ms + 150);
    CHECK(g_turn.llm_ttft_ms >= 300);
    /* the second segment carried the first one as previous_text */
    CHECK(strstr(g_tts_net.body, "\"previous_text\":\"Привет!") != NULL);
    CHECK_EQ(g_turn.reply->plan_len, 1); /* motions released after validation */
    /* TTS dead on the first segment: nothing voiced, NO_VOICE, reply still complete */
    for (i = 0; i < 4; i++) {
        ts[i].status = 401;
        ts[i].body = "{\"detail\":{\"status\":\"invalid_api_key\",\"message\":\"bad\"}}";
    }
    setup(s, 2, x, true, true);
    fake_init(&g_tts_net, ts, 4);
    g_tts_net.nowp = &g_net.now;
    REQUIRE(cph_stt_init(&g_stt, &cph_stt_deepgram, &sc, fake_transport(&g_net), fake_clock(&g_net), 7000) == CPH_OK);
    REQUIRE(cph_tts_init(&g_tts, &cph_tts_elevenlabs, &tc, fake_transport(&g_tts_net), fake_clock(&g_net), 20000) == CPH_OK);
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    REQUIRE(cph_dialog_turn_stream(&d, &src, 0, &g_ctx_known, &sk, &g_turn) == CPH_OK);
    CHECK_EQ(g_turn.canned, CPH_CANNED_NO_VOICE);
    CHECK_EQ(g_tts_net.calls, 1);
    CHECK_EQ(g_turn.reply->mood, CPH_MOOD_HAPPY);
}

int main(void)
{
    heap_meter_install();
    g_ctx_known = cph_context_default();
    RUN(test_sse_basics);
    RUN(test_sse_every_split_and_property);
    RUN(test_sse_overflow_and_abort);
    RUN(test_sse_fuzz);
    RUN(test_jscan);
    RUN(test_jscan_candidates_match_batch);
    RUN(test_segmenter);
    RUN(test_adapter_transcripts_every_split);
    RUN(test_stream_request_bodies);
    RUN(test_ask_stream_success);
    RUN(test_ask_stream_commit_matrix);
    RUN(test_ask_stream_mismatch);
    RUN(test_ask_stream_invisible_heavy);
    RUN(test_speech_cap_property);
    RUN(test_dialog_turn_stream);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    free(g_ws);
    return test_summary("test_stream");
}
