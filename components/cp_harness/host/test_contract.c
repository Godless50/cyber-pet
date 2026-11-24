#include <stdlib.h>

#include "cJSON.h"
#include "cp_proto.h"
#include "cph_contract.h"
#include "cph_utf8.h"
#include "heap_meter.h"
#include "cph_speech_stream.h"
#include "cph_utf8.h"
#include "test_util.h"

static const char k_spec_example[] =
    "{\n"
    "  \"thought\": \"Ребёнок спрашивает про динозавров, отвечу коротко и с восторгом\",\n"
    "  \"mood\": \"curious\",\n"
    "  \"eye_color_hex\": \"#3FD0FF\",\n"
    "  \"local_sfx\": \"gasp\",\n"
    "  \"speech_ru\": \"Ого! Тираннозавр был длиной с автобус. Представляешь, сколько ему надо было сосисок?\",\n"
    "  \"motion_plan\": [\n"
    "    { \"action\": \"steer_look\", \"param\": 30, \"duration_ms\": 400 },\n"
    "    { \"action\": \"pet_wiggle\", \"param\": 2, \"duration_ms\": 600 }\n"
    "  ]\n"
    "}";

static cph_contract_result_t parse(const char *s, cph_reply_t *r)
{
    cph_contract_limits_t l = cph_contract_limits_default();
    return cph_contract_parse(s, strlen(s), &l, r);
}

static void test_spec_example(void)
{
    cph_reply_t r;
    REQUIRE(parse(k_spec_example, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.mood, CPH_MOOD_CURIOUS);
    CHECK_EQ(r.eye_r, 0x3F);
    CHECK_EQ(r.eye_g, 0xD0);
    CHECK_EQ(r.eye_b, 0xFF);
    CHECK_EQ(r.sfx, CPH_SFX_GASP);
    CHECK(strncmp(r.speech, "Ого! Тираннозавр", strlen("Ого! Тираннозавр")) == 0);
    CHECK_EQ(r.plan_len, 2);
    CHECK_EQ(r.plan[0].action, CPH_ACT_STEER_LOOK);
    CHECK_EQ(r.plan[0].gesture_id, CP_GESTURE_STEER_LOOK);
    CHECK_EQ(r.plan[0].param, 30);
    CHECK_EQ(r.plan[0].duration_ms, 400);
    CHECK_EQ(r.plan[1].gesture_id, CP_GESTURE_PET_WIGGLE);
    CHECK_EQ(r.repairs, 0);
    CHECK_EQ(r.steps_dropped, 0);
    CHECK(strlen(r.thought) > 0);
}

static void test_gesture_mapping(void)
{
    unsigned a;
    uint8_t seen[8] = {0};
    for (a = 0; a < (unsigned)CPH_ACT_COUNT; a++) {
        const cph_action_info_t *ai = cph_action_info((cph_action_t)a);
        REQUIRE(ai != NULL);
        CHECK(ai->gesture_id >= CP_GESTURE_STEER_LOOK && ai->gesture_id <= CP_GESTURE_GRUMPY_SHIMMY);
        CHECK_EQ(ai->gesture_id, a + 1u); /* table order == cp_proto order */
        seen[ai->gesture_id]++;
        CHECK(ai->param_min <= ai->param_default && ai->param_default <= ai->param_max);
        CHECK(ai->duration_min_ms <= ai->duration_default_ms && ai->duration_default_ms <= ai->duration_max_ms);
        CHECK(ai->duration_max_ms <= CP_MOTION_MAX_DURATION_MS);
        CHECK(ai->duration_min_ms >= 1);
    }
    for (a = 1; a <= 7; a++) {
        CHECK_EQ(seen[a], 1);
    }
    CHECK_STR(cph_action_name(CPH_ACT_STEER_LOOK), "steer_look");
    CHECK_STR(cph_action_name(CPH_ACT_GRUMPY_SHIMMY), "grumpy_shimmy");
    CHECK(cph_action_info(CPH_ACT_COUNT) == NULL);
    CHECK(cph_mood_info(CPH_MOOD_COUNT) == NULL);
    CHECK(cph_sfx_info(CPH_SFX_COUNT) == NULL);
}

static char g_buf[8192];

static const char *mk(const char *mood, const char *color, const char *sfx, const char *speech, const char *plan)
{
    snprintf(g_buf, sizeof(g_buf),
             "{\"mood\":%s,\"eye_color_hex\":%s,\"local_sfx\":%s,\"speech_ru\":%s,\"motion_plan\":%s,"
             "\"thought\":\"t\"}",
             mood, color, sfx, speech, plan);
    return g_buf;
}

static void test_every_enum_value_accepted(void)
{
    unsigned i;
    cph_reply_t r;
    char q[64];
    for (i = 0; i < (unsigned)CPH_MOOD_COUNT; i++) {
        snprintf(q, sizeof(q), "\"%s\"", cph_mood_name((cph_mood_t)i));
        REQUIRE(parse(mk(q, "\"#010203\"", "\"none\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.mood, i);
        CHECK_EQ(r.repairs, 0);
    }
    for (i = 0; i < (unsigned)CPH_SFX_COUNT; i++) {
        snprintf(q, sizeof(q), "\"%s\"", cph_sfx_name((cph_sfx_t)i));
        REQUIRE(parse(mk("\"happy\"", "\"#010203\"", q, "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.sfx, i);
        CHECK_EQ(r.repairs, 0);
    }
    for (i = 0; i < (unsigned)CPH_ACT_COUNT; i++) {
        const cph_action_info_t *ai = cph_action_info((cph_action_t)i);
        char plan[160];
        snprintf(plan, sizeof(plan), "[{\"action\":\"%s\",\"param\":%d,\"duration_ms\":%u}]", ai->name,
                 (int)ai->param_default, (unsigned)ai->duration_default_ms);
        REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", plan), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.plan_len, 1);
        CHECK_EQ(r.plan[0].action, i);
        CHECK_EQ(r.plan[0].gesture_id, ai->gesture_id);
        CHECK_EQ(r.repairs, 0);
    }
}

static void test_param_and_duration_boundaries(void)
{
    unsigned i;
    cph_reply_t r;
    for (i = 0; i < (unsigned)CPH_ACT_COUNT; i++) {
        const cph_action_info_t *ai = cph_action_info((cph_action_t)i);
        char plan[512];
        /* exact min / max are accepted unrepaired */
        snprintf(plan, sizeof(plan),
                 "[{\"action\":\"%s\",\"param\":%d,\"duration_ms\":%u},{\"action\":\"%s\",\"param\":%d,"
                 "\"duration_ms\":%u}]",
                 ai->name, (int)ai->param_min, (unsigned)ai->duration_min_ms, ai->name, (int)ai->param_max,
                 (unsigned)ai->duration_min_ms);
        REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", plan), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.plan_len, 2);
        CHECK_EQ(r.plan[0].param, ai->param_min);
        CHECK_EQ(r.plan[1].param, ai->param_max);
        CHECK_EQ(r.repairs, 0);
        /* one beyond -> clamped and noted */
        snprintf(plan, sizeof(plan),
                 "[{\"action\":\"%s\",\"param\":%d,\"duration_ms\":%u},{\"action\":\"%s\",\"param\":%d,"
                 "\"duration_ms\":%u}]",
                 ai->name, (int)ai->param_min - 1, (unsigned)ai->duration_min_ms - 1u, ai->name,
                 (int)ai->param_max + 1, (unsigned)ai->duration_min_ms);
        REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", plan), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.plan[0].param, ai->param_min);
        CHECK_EQ(r.plan[0].duration_ms, ai->duration_min_ms);
        CHECK_EQ(r.plan[1].param, ai->param_max);
        CHECK_EQ(r.steps_clamped, 2);
        CHECK(r.repairs & CPH_REPAIR_STEP_CLAMPED);
        /* duration max + 1 */
        snprintf(plan, sizeof(plan), "[{\"action\":\"%s\",\"param\":%d,\"duration_ms\":%u}]", ai->name,
                 (int)ai->param_default, (unsigned)ai->duration_max_ms + 1u);
        REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", plan), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.plan[0].duration_ms, ai->duration_max_ms);
    }
    /* extreme numbers, fractions, negative zero */
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"",
                     "[{\"action\":\"steer_look\",\"param\":1e300,\"duration_ms\":-1e300},"
                     "{\"action\":\"steer_look\",\"param\":12.5,\"duration_ms\":399.4},"
                     "{\"action\":\"steer_look\",\"param\":-12.5,\"duration_ms\":1e999}]"),
                  &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 3);
    CHECK_EQ(r.plan[0].param, 100);
    CHECK_EQ(r.plan[0].duration_ms, 200);
    CHECK_EQ(r.plan[1].param, 13);
    CHECK_EQ(r.plan[1].duration_ms, 399);
    CHECK_EQ(r.plan[2].param, -13);
    CHECK_EQ(r.plan[2].duration_ms, 1500);
    CHECK_EQ(r.steps_clamped, 3);
}

static void test_plan_limits(void)
{
    cph_reply_t r;
    /* 7 valid steps -> 6 kept, 1 dropped */
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"",
                     "[{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"pet_wiggle\",\"param\":1,\"duration_ms\":300}]"),
                  &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, CPH_PLAN_MAX_STEPS);
    CHECK_EQ(r.steps_dropped, 1);
    CHECK(r.repairs & CPH_REPAIR_STEP_DROPPED);
    /* total duration cap 6000: 2000 + 2000 + 1500 = 5500, next 1500 would exceed -> dropped and all after */
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"",
                     "[{\"action\":\"sly_creep\",\"param\":10,\"duration_ms\":2000},"
                     "{\"action\":\"sly_creep\",\"param\":10,\"duration_ms\":2000},"
                     "{\"action\":\"steer_look\",\"param\":0,\"duration_ms\":1500},"
                     "{\"action\":\"steer_look\",\"param\":0,\"duration_ms\":1500},"
                     "{\"action\":\"steer_look\",\"param\":0,\"duration_ms\":200}]"),
                  &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 3);
    CHECK_EQ(r.steps_dropped, 2);
    /* empty plan, null plan, missing plan */
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 0);
    CHECK_EQ(r.repairs, 0);
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"", "null"), &r) == CPH_CONTRACT_OK);
    CHECK(r.repairs & CPH_REPAIR_DEFAULTED);
}

static void test_step_level_drops(void)
{
    cph_reply_t r;
    REQUIRE(parse(mk("\"happy\"", "\"#010203\"", "\"none\"", "\"a\"",
                     "[{\"action\":\"fly_away\",\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"PET_WIGGLE\",\"param\":2,\"duration_ms\":300},"
                     "5, \"steer_look\", null,"
                     "{\"action\":42,\"param\":1,\"duration_ms\":300},"
                     "{\"action\":\"steer_look\",\"param\":\"30\",\"duration_ms\":300},"
                     "{\"action\":\"steer_look\",\"param\":true,\"duration_ms\":300},"
                     "{\"action\":\"steer_look\",\"param\":10,\"duration_ms\":[1]},"
                     "{\"action\":\"steer_look\",\"pwm\":1500},"
                     "{\"param\":1}]"),
                  &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 2); /* PET_WIGGLE (case-folded) and the defaulted steer_look */
    CHECK_EQ(r.plan[0].action, CPH_ACT_PET_WIGGLE);
    CHECK_EQ(r.plan[1].action, CPH_ACT_STEER_LOOK);
    CHECK_EQ(r.plan[1].param, 0);
    CHECK_EQ(r.plan[1].duration_ms, 400);
    CHECK_EQ(r.steps_dropped, 9);
    CHECK(r.repairs & CPH_REPAIR_ENUM_CASE);
    CHECK(r.repairs & CPH_REPAIR_STEP_DROPPED);
}

static void test_invalid_replies(void)
{
    cph_reply_t r;
    char deep[256];
    char *wide;
    size_t i, n;
    CHECK_EQ(parse("", &r), CPH_CONTRACT_NO_OBJECT);
    CHECK_EQ(parse("Привет, я робот", &r), CPH_CONTRACT_NO_OBJECT);
    CHECK_EQ(parse("[1,2,3]", &r), CPH_CONTRACT_NO_OBJECT);
    CHECK_EQ(parse("{\"speech_ru\": \"a\",}", &r), CPH_CONTRACT_SYNTAX);
    CHECK_EQ(parse("{\"speech_ru\": \"a\"", &r), CPH_CONTRACT_SYNTAX);
    CHECK_EQ(parse("{'speech_ru': 'a'}", &r), CPH_CONTRACT_SYNTAX);
    CHECK_EQ(parse("{\"mood\":\"happy\"}", &r), CPH_CONTRACT_NO_SPEECH);
    CHECK_EQ(parse("{\"speech_ru\":null}", &r), CPH_CONTRACT_NO_SPEECH);
    CHECK_EQ(parse("{\"Speech_RU\":\"a\"}", &r), CPH_CONTRACT_NO_SPEECH);
    CHECK_EQ(parse("{\"speech_ru\":42}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":[\"a\"]}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":\"a\",\"mood\":1}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":\"a\",\"eye_color_hex\":16711680}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":\"a\",\"local_sfx\":true}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":\"a\",\"motion_plan\":{\"action\":\"steer_look\"}}", &r), CPH_CONTRACT_WRONG_TYPE);
    CHECK_EQ(parse("{\"speech_ru\":\"a\",\"thought\":{}}", &r), CPH_CONTRACT_WRONG_TYPE);
    /* raw invalid UTF-8 inside the JSON string */
    CHECK_EQ(parse("{\"speech_ru\":\"\xD0\"}", &r), CPH_CONTRACT_BAD_UTF8);
    CHECK_EQ(parse("{\"speech_ru\":\"\xED\xA0\x80\"}", &r), CPH_CONTRACT_BAD_UTF8);
    CHECK_EQ(parse("{\"speech_ru\":\"\xC0\xAF\"}", &r), CPH_CONTRACT_BAD_UTF8);
    /* rejected reply leaves a safe neutral reply behind */
    CHECK_EQ(r.mood, CPH_MOOD_NEUTRAL);
    CHECK_EQ(r.plan_len, 0);
    CHECK_EQ(r.speech_len, 0);
    /* nesting deeper than CPH_JSON_MAX_DEPTH */
    n = 0;
    n += (size_t)snprintf(deep + n, sizeof(deep) - n, "{\"speech_ru\":\"a\",\"x\":");
    for (i = 0; i < CPH_JSON_MAX_DEPTH; i++) {
        deep[n++] = '[';
    }
    for (i = 0; i < CPH_JSON_MAX_DEPTH; i++) {
        deep[n++] = ']';
    }
    deep[n++] = '}';
    deep[n] = '\0';
    CHECK_EQ(parse(deep, &r), CPH_CONTRACT_TOO_COMPLEX);
    /* more values than CPH_JSON_MAX_VALUES */
    wide = (char *)malloc(8 * CPH_JSON_MAX_VALUES + 64);
    REQUIRE(wide != NULL);
    n = (size_t)sprintf(wide, "{\"speech_ru\":\"a\",\"x\":[0");
    for (i = 0; i < CPH_JSON_MAX_VALUES; i++) {
        n += (size_t)sprintf(wide + n, ",0");
    }
    strcpy(wide + n, "]}");
    CHECK_EQ(parse(wide, &r), CPH_CONTRACT_TOO_COMPLEX);
    free(wide);
}

static void test_escaped_surrogates(void)
{
    cph_reply_t r;
    /* a valid escaped surrogate pair becomes a 4-byte emoji */
    REQUIRE(parse("{\"speech_ru\":\"\\ud83d\\ude00 ок\"}", &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "\xF0\x9F\x98\x80 ок");
    CHECK_EQ(r.speech_chars, 4);
    /* lone surrogates: cJSON rejects the string -> no valid object */
    CHECK(parse("{\"speech_ru\":\"\\ud800\"}", &r) != CPH_CONTRACT_OK);
    CHECK(parse("{\"speech_ru\":\"\\udc00x\"}", &r) != CPH_CONTRACT_OK);
}

static void test_repairs(void)
{
    cph_reply_t r;
    /* markdown fence */
    REQUIRE(parse("```json\n{\"speech_ru\":\"привет\",\"mood\":\"happy\"}\n```", &r) == CPH_CONTRACT_OK);
    CHECK(r.repairs & CPH_REPAIR_EXTRACTED);
    CHECK_STR(r.speech, "привет");
    /* prose around, with a brace-y decoy before the real object */
    REQUIRE(parse("Конечно! {вот} ответ: {\"speech_ru\":\"да {нет}\"} Надеюсь, помог.", &r) == CPH_CONTRACT_OK);
    CHECK(r.repairs & CPH_REPAIR_EXTRACTED);
    CHECK_STR(r.speech, "да {нет}");
    /* leading/trailing whitespace only is not a repair */
    REQUIRE(parse("  \n{\"speech_ru\":\"x\",\"mood\":\"sad\",\"eye_color_hex\":\"#000000\",\"local_sfx\":\"none\","
                  "\"motion_plan\":[],\"thought\":\"\"}\n ",
                  &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.repairs, 0);
    /* enums: case folding and unknown values */
    REQUIRE(parse(mk("\" Happy \"", "\"#010203\"", "\"GIGGLE\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.mood, CPH_MOOD_HAPPY);
    CHECK_EQ(r.sfx, CPH_SFX_GIGGLE);
    CHECK_EQ(r.repairs, CPH_REPAIR_ENUM_CASE);
    REQUIRE(parse(mk("\"ecstatic\"", "\"#010203\"", "\"bark\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.mood, CPH_MOOD_NEUTRAL);
    CHECK_EQ(r.sfx, CPH_SFX_NONE);
    CHECK(r.repairs & CPH_REPAIR_ENUM_UNKNOWN);
    /* colours */
    {
        static const char *bad[] = {"\"red\"", "\"#12345\"", "\"#1234567\"", "\"123456\"", "\"#GG0000\"", "\"\"",
                                    "\"#12 456\""};
        size_t i;
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            const cph_mood_info_t *mi = cph_mood_info(CPH_MOOD_SAD);
            REQUIRE(parse(mk("\"sad\"", bad[i], "\"none\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
            CHECK(r.repairs & CPH_REPAIR_COLOR);
            CHECK_EQ(r.eye_r, mi->r);
            CHECK_EQ(r.eye_g, mi->g);
            CHECK_EQ(r.eye_b, mi->b);
        }
        REQUIRE(parse(mk("\"sad\"", "\"#aBcDeF\"", "\"none\"", "\"a\"", "[]"), &r) == CPH_CONTRACT_OK);
        CHECK_EQ(r.eye_r, 0xAB);
        CHECK_EQ(r.eye_b, 0xEF);
        CHECK_EQ(r.repairs, 0);
    }
    /* defaults for missing optional fields */
    REQUIRE(parse("{\"speech_ru\":\"a\"}", &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.repairs, CPH_REPAIR_DEFAULTED);
    CHECK_EQ(r.mood, CPH_MOOD_NEUTRAL);
    REQUIRE(parse("{\"speech_ru\":\"a\",\"mood\":null,\"eye_color_hex\":null,\"local_sfx\":null,\"thought\":null}", &r) ==
            CPH_CONTRACT_OK);
    CHECK_EQ(r.repairs, CPH_REPAIR_DEFAULTED);
    /* unknown + duplicate keys */
    REQUIRE(parse("{\"speech_ru\":\"first\",\"speech_ru\":\"second\",\"pwm_us\":2000}", &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "first");
    CHECK(r.repairs & CPH_REPAIR_DUPLICATE_KEY);
    CHECK(r.repairs & CPH_REPAIR_UNKNOWN_FIELD);
    /* control characters in speech */
    REQUIRE(parse("{\"speech_ru\":\"строка1\\nстрока2\\tи\\u0007звон\"}", &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "строка1 строка2 и звон");
    CHECK(r.repairs & CPH_REPAIR_SPEECH_CONTROL);
    /* surrounding whitespace trimmed silently */
    REQUIRE(parse("{\"speech_ru\":\"  ок \\n\"}", &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "ок");
    /* empty speech is valid (sound / motion-only reply) */
    REQUIRE(parse("{\"speech_ru\":\"\",\"local_sfx\":\"purr\"}", &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.speech_len, 0);
}

static void test_speech_limits(void)
{
    char speech[4096];
    char json[5000];
    cph_reply_t r;
    cph_contract_limits_t l = cph_contract_limits_default();
    size_t i, n = 0;
    /* 300 Cyrillic letters = 600 bytes: within bytes (768) but over chars (280) */
    for (i = 0; i < 300; i++) {
        memcpy(speech + n, "ж", 2);
        n += 2;
    }
    speech[n] = '\0';
    snprintf(json, sizeof(json), "{\"speech_ru\":\"%s\"}", speech);
    REQUIRE(cph_contract_parse(json, strlen(json), &l, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.speech_chars, 280);
    CHECK_EQ(r.speech_len, 560);
    CHECK(r.repairs & CPH_REPAIR_SPEECH_CLIPPED);
    CHECK(cph_utf8_valid(r.speech, r.speech_len, NULL));
    /* emoji-heavy text: byte limit hits first and never cuts a 4-byte sequence */
    l.speech_max_bytes = 30;
    l.speech_max_chars = 280;
    n = 0;
    for (i = 0; i < 20; i++) {
        memcpy(speech + n, "\xF0\x9F\x98\x80", 4);
        n += 4;
    }
    speech[n] = '\0';
    snprintf(json, sizeof(json), "{\"speech_ru\":\"%s\"}", speech);
    REQUIRE(cph_contract_parse(json, strlen(json), &l, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.speech_len, 28);
    CHECK_EQ(r.speech_chars, 7);
    CHECK(cph_utf8_valid(r.speech, r.speech_len, NULL));
    /* exactly at the limit is not a repair */
    l = cph_contract_limits_default();
    l.speech_max_chars = 5;
    REQUIRE(cph_contract_parse("{\"speech_ru\":\"абвгд\"}", 26, &l, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.speech_chars, 5);
    CHECK(!(r.repairs & CPH_REPAIR_SPEECH_CLIPPED));
    /* limits above the compile-time ceiling are sanitised */
    l.speech_max_bytes = 60000;
    l.speech_max_chars = 60000;
    l = cph_contract_limits_sanitize(l);
    CHECK_EQ(l.speech_max_bytes, CPH_SPEECH_MAX_BYTES);
    CHECK_EQ(l.speech_max_chars, CPH_SPEECH_MAX_CHARS);
}

static void test_thought(void)
{
    char json[1200];
    char t[700];
    cph_reply_t r;
    memset(t, 'x', 600);
    t[600] = '\0';
    snprintf(json, sizeof(json), "{\"speech_ru\":\"a\",\"thought\":\"%s\"}", t);
    REQUIRE(parse(json, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(strlen(r.thought), CPH_THOUGHT_MAX_BYTES);
    CHECK(r.repairs & CPH_REPAIR_THOUGHT);
    REQUIRE(parse("{\"speech_ru\":\"a\",\"thought\":\"\xFF\"}", &r) == CPH_CONTRACT_OK);
    CHECK_EQ(strlen(r.thought), 0);
    CHECK(r.repairs & CPH_REPAIR_THOUGHT);
}

/* Walks a schema object and checks that only keywords the Anthropic structured-output subset supports
 * appear (skill: no minimum/maximum/minLength/maxLength/complex array constraints). */
static void check_schema_keywords(const cJSON *node, int *bad)
{
    const cJSON *c;
    static const char *const allowed[] = {"type", "properties", "required", "items", "additionalProperties", "enum"};
    cJSON_ArrayForEach(c, node)
    {
        size_t i;
        int ok = 0;
        for (i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
            if (strcmp(c->string, allowed[i]) == 0) {
                ok = 1;
            }
        }
        if (!ok) {
            (*bad)++;
            fprintf(stderr, "unexpected schema keyword %s\n", c->string);
        }
        if (strcmp(c->string, "properties") == 0) {
            const cJSON *p;
            cJSON_ArrayForEach(p, c)
            {
                check_schema_keywords(p, bad);
            }
        } else if (strcmp(c->string, "items") == 0) {
            check_schema_keywords(c, bad);
        } else if (strcmp(c->string, "additionalProperties") == 0) {
            if (!cJSON_IsFalse(c)) {
                (*bad)++;
            }
        }
    }
    if (strcmp(cJSON_GetObjectItemCaseSensitive(node, "type")->valuestring, "object") == 0 &&
        !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(node, "additionalProperties"))) {
        (*bad)++;
    }
}

static int enum_matches(const cJSON *e, const char *(*name)(unsigned), unsigned count)
{
    unsigned i = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, e)
    {
        if (i >= count || !cJSON_IsString(v) || strcmp(v->valuestring, name(i)) != 0) {
            return 0;
        }
        i++;
    }
    return i == count;
}

static const char *mood_n(unsigned i)
{
    return cph_mood_name((cph_mood_t)i);
}
static const char *sfx_n(unsigned i)
{
    return cph_sfx_name((cph_sfx_t)i);
}
static const char *act_n(unsigned i)
{
    return cph_action_name((cph_action_t)i);
}

static void test_schema_matches_validator(void)
{
    cJSON *s = (cJSON *)cph_contract_schema_create();
    const cJSON *props, *req, *it, *step;
    int bad = 0;
    size_t nreq = 0;
    REQUIRE(s != NULL);
    props = cJSON_GetObjectItemCaseSensitive(s, "properties");
    req = cJSON_GetObjectItemCaseSensitive(s, "required");
    REQUIRE(cJSON_IsObject(props) && cJSON_IsArray(req));
    check_schema_keywords(s, &bad);
    CHECK_EQ(bad, 0);
    CHECK(enum_matches(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(props, "mood"), "enum"), mood_n,
                       (unsigned)CPH_MOOD_COUNT));
    CHECK(enum_matches(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(props, "local_sfx"), "enum"),
                       sfx_n, (unsigned)CPH_SFX_COUNT));
    step = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(props, "motion_plan"), "items");
    REQUIRE(cJSON_IsObject(step));
    CHECK(enum_matches(
        cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(step, "properties"),
                                                                          "action"),
                                         "enum"),
        act_n, (unsigned)CPH_ACT_COUNT));
    /* every required property exists, every property is required, and the validator knows all of them:
     * a reply consisting of exactly the schema properties validates without UNKNOWN_FIELD */
    cJSON_ArrayForEach(it, req)
    {
        CHECK(cJSON_GetObjectItemCaseSensitive(props, it->valuestring) != NULL);
        nreq++;
    }
    CHECK_EQ(nreq, (size_t)cJSON_GetArraySize(props));
    {
        cph_reply_t r;
        CHECK_EQ(parse(k_spec_example, &r), CPH_CONTRACT_OK);
        CHECK(!(r.repairs & CPH_REPAIR_UNKNOWN_FIELD));
        cJSON_ArrayForEach(it, props)
        {
            /* each property, when removed, is either required by the validator (speech) or defaulted */
            cJSON *ex = cJSON_Parse(k_spec_example);
            char *txt;
            cph_contract_result_t cr;
            REQUIRE(ex != NULL);
            cJSON_DeleteItemFromObjectCaseSensitive(ex, it->string);
            txt = cJSON_PrintUnformatted(ex);
            cr = parse(txt, &r);
            if (strcmp(it->string, "speech_ru") == 0) {
                CHECK_EQ(cr, CPH_CONTRACT_NO_SPEECH);
            } else {
                CHECK_EQ(cr, CPH_CONTRACT_OK);
                CHECK(r.repairs & CPH_REPAIR_DEFAULTED);
            }
            cJSON_free(txt);
            cJSON_Delete(ex);
        }
    }
    cJSON_Delete(s);
}

static void test_describe_mentions_tables(void)
{
    static char d[8192];
    cph_contract_limits_t l = cph_contract_limits_default();
    size_t n = cph_contract_describe(d, sizeof(d), &l);
    unsigned i;
    REQUIRE(n > 0);
    CHECK(cph_utf8_valid(d, n, NULL));
    CHECK(strstr(d, "JSON") != NULL); /* json_object mode of OpenAI-compatible APIs needs the word JSON */
    for (i = 0; i < (unsigned)CPH_MOOD_COUNT; i++) {
        CHECK(strstr(d, cph_mood_name((cph_mood_t)i)) != NULL);
    }
    for (i = 0; i < (unsigned)CPH_SFX_COUNT; i++) {
        CHECK(strstr(d, cph_sfx_name((cph_sfx_t)i)) != NULL);
    }
    for (i = 0; i < (unsigned)CPH_ACT_COUNT; i++) {
        CHECK(strstr(d, cph_action_name((cph_action_t)i)) != NULL);
    }
    CHECK(strstr(d, "280") != NULL);
    CHECK_EQ(cph_contract_describe(d, 100, &l), 0);
}

static void test_reply_roundtrip(void)
{
    cph_reply_t a, b;
    char buf[2048];
    size_t n;
    REQUIRE(parse(k_spec_example, &a) == CPH_CONTRACT_OK);
    n = cph_reply_to_json(&a, buf, sizeof(buf));
    REQUIRE(n > 0);
    REQUIRE(cph_contract_parse(buf, n, NULL, &b) == CPH_CONTRACT_OK);
    CHECK_EQ(b.mood, a.mood);
    CHECK_EQ(b.sfx, a.sfx);
    CHECK_EQ(b.eye_r, a.eye_r);
    CHECK_STR(b.speech, a.speech);
    CHECK_EQ(b.plan_len, a.plan_len);
    CHECK_EQ(b.plan[1].param, a.plan[1].param);
    CHECK_EQ(b.repairs, CPH_REPAIR_DEFAULTED); /* thought is omitted in history */
    CHECK_EQ(cph_reply_to_json(&a, buf, 20), 0);
}

static void test_oom_paths_do_not_leak(void)
{
    /* Fail the k-th cJSON allocation for every k: no crash, no leak (live blocks back to 0). */
    size_t k;
    for (k = 1; k < 200; k++) {
        cph_reply_t r;
        char out[2048];
        void *s;
        heap_meter_fail_after(k);
        (void)parse(k_spec_example, &r);
        heap_meter_fail_after(k);
        s = cph_contract_schema_create();
        cJSON_Delete((cJSON *)s);
        heap_meter_fail_after(k);
        (void)cph_reply_to_json(&r, out, sizeof(out));
        heap_meter_fail_after(0);
        CHECK_EQ(heap_meter_live_blocks(), 0);
    }
}

/* Review #9: actions gated by the robot state. Decision per gesture (cph_contract.c k_actions):
 * steer_look turns only the steering servo (never drives) -> allowed while lifted; air_panic_wiggle is the
 * only "in the air" gesture -> only while lifted; every other gesture drives the wheels -> never while
 * lifted. motion_inhibited (drive battery cutoff / estop / S3 refuses) -> nothing at all. */
static const char k_all_steps[] =
    "{\"speech_ru\":\"Ой!\",\"mood\":\"surprised\",\"motion_plan\":["
    "{\"action\":\"steer_look\",\"param\":-30,\"duration_ms\":400},"
    "{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":600},"
    "{\"action\":\"air_panic_wiggle\",\"param\":2,\"duration_ms\":800},"
    "{\"action\":\"sly_creep\",\"param\":10,\"duration_ms\":800},"
    "{\"action\":\"grumpy_shimmy\",\"param\":2,\"duration_ms\":600}]}";

static void test_motion_gate(void)
{
    cph_contract_limits_t l = cph_contract_limits_default();
    cph_motion_gate_t g;
    cph_reply_t r;
    unsigned i;
    /* no gate: everything kept */
    REQUIRE(cph_contract_parse_gated(k_all_steps, strlen(k_all_steps), &l, NULL, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 5);
    CHECK_EQ(r.steps_gated, 0);
    /* on the floor: air_panic_wiggle removed */
    g.lifted = false;
    g.motion_inhibited = false;
    REQUIRE(cph_contract_parse_gated(k_all_steps, strlen(k_all_steps), &l, &g, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 4);
    CHECK_EQ(r.steps_gated, 1);
    for (i = 0; i < r.plan_len; i++) {
        CHECK(r.plan[i].action != CPH_ACT_AIR_PANIC_WIGGLE);
    }
    CHECK((r.repairs & CPH_REPAIR_STEP_GATED) != 0);
    /* lifted: only steer_look and air_panic_wiggle */
    g.lifted = true;
    REQUIRE(cph_contract_parse_gated(k_all_steps, strlen(k_all_steps), &l, &g, &r) == CPH_CONTRACT_OK);
    REQUIRE(r.plan_len == 2);
    CHECK_EQ(r.plan[0].action, CPH_ACT_STEER_LOOK);
    CHECK_EQ(r.plan[1].action, CPH_ACT_AIR_PANIC_WIGGLE);
    CHECK_EQ(r.steps_gated, 3);
    CHECK(r.steps_dropped >= 3);
    for (i = 0; i < CPH_ACT_COUNT; i++) {
        const cph_action_info_t *a = cph_action_info((cph_action_t)i);
        CHECK(!(a->drives_wheels && a->only_lifted));
    }
    CHECK(!cph_action_info(CPH_ACT_STEER_LOOK)->drives_wheels);
    CHECK(cph_action_info(CPH_ACT_AIR_PANIC_WIGGLE)->only_lifted);
    /* inhibited: nothing; the speech / mood are still executed */
    g.lifted = false;
    g.motion_inhibited = true;
    REQUIRE(cph_contract_parse_gated(k_all_steps, strlen(k_all_steps), &l, &g, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 0);
    CHECK_EQ(r.steps_gated, 5);
    CHECK_STR(r.speech, "Ой!");
    g.lifted = true;
    REQUIRE(cph_contract_parse_gated(k_all_steps, strlen(k_all_steps), &l, &g, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 0);
}

/* Review #10h: invisible / direction-changing code points never reach TTS: C1 controls, U+2028/2029 ->
 * space; zero-width (U+200B..200F, U+2060, U+FEFF), soft hyphen, bidi embeddings / overrides / isolates
 * (U+202A..202E, U+2066..2069, U+061C) -> removed. The streaming segmenter applies the same rules. */
static bool g_seg_cb(void *user, const char *text, size_t len)
{
    char *acc = (char *)user;
    size_t n = strlen(acc);
    memcpy(acc + n, text, len);
    acc[n + len] = '\0';
    return true;
}

static void test_speech_invisible_chars(void)
{
    static const char json[] =
        "{\"speech_ru\":\"\\u202EПри\\u200Bвет\\u2028мир\\u0085и\\u00ADты\\u2066!\\u2069\\uFEFF\\u2029\"}";
    static const char raw[] = "\xE2\x80\xAEПри\xE2\x80\x8Bвет\xE2\x80\xA8мир\xC2\x85и\xC2\xADты\xE2\x81\xA6!"
                              "\xE2\x81\xA9\xEF\xBB\xBF\xE2\x80\xA9";
    cph_contract_limits_t l = cph_contract_limits_default();
    cph_reply_t r;
    static cph_segmenter_t g;
    static char acc[1024];
    cph_segmenter_cfg_t sc = cph_segmenter_defaults();
    size_t i;
    REQUIRE(cph_contract_parse(json, strlen(json), &l, &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "Привет мир иты!");
    /* the streaming path, byte by byte, yields exactly the validated text */
    acc[0] = '\0';
    cph_segmenter_init(&g, &sc, &l, g_seg_cb, acc);
    for (i = 0; i < strlen(raw); i++) {
        cph_segmenter_feed(&g, raw + i, 1);
    }
    cph_segmenter_finish(&g);
    CHECK_STR(acc, r.speech);
    CHECK_EQ(cph_cp_class(0x202E), CPH_CP_DROP);
    CHECK_EQ(cph_cp_class(0x0085), CPH_CP_SPACE);
    CHECK_EQ(cph_cp_class(0x0436), CPH_CP_KEEP);
}

/* Review M2: the extraction repair takes only top-level objects, and motions only from a sole value.
 * Before: the outer document with a trailing comma failed, the scan restarted at the next '{' INSIDE it and
 * accepted the `thought` object (mood sly + a sly_creep step) - review_harness2/t_nested.c. */
static void test_extraction_top_level_only(void)
{
    static const char nested[] =
        "{\"speech_ru\":\"Привет!\",\"mood\":\"sad\",\"thought\":{\"speech_ru\":\"Привет!\",\"mood\":\"sly\","
        "\"motion_plan\":[{\"action\":\"sly_creep\",\"param\":30}]},}";
    static const char in_string[] = "Вот ответ: \"{\\\"speech_ru\\\":\\\"x\\\"}\" и всё";
    static const char decoy_then_real[] = "Пример {\"a\":1} и ответ {\"speech_ru\":\"Да\",\"motion_plan\":"
                                          "[{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":600}]}";
    static const char sibling[] = "```json\n{\"speech_ru\":\"Да\",\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,"
                                  "\"duration_ms\":600}]}\n``` и ещё {\"speech_ru\":\"Нет\"}";
    static const char array_before[] = "[1,2] {\"speech_ru\":\"Да\",\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,"
                                       "\"duration_ms\":600}]}";
    static const char fenced_sole[] = "```json\n{\"speech_ru\":\"Да\",\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,"
                                      "\"duration_ms\":600}]}\n```";
    cph_contract_limits_t l = cph_contract_limits_default();
    cph_motion_gate_t g = {false, false};
    cph_reply_t r;
    CHECK(cph_contract_parse_gated(nested, strlen(nested), &l, &g, &r) != CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 0);
    CHECK(cph_contract_parse(in_string, strlen(in_string), &l, &r) != CPH_CONTRACT_OK);
    /* a decoy object before the answer: the answer is used, but its motions are withheld */
    REQUIRE(cph_contract_parse(decoy_then_real, strlen(decoy_then_real), &l, &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "Да");
    CHECK_EQ(r.plan_len, 0);
    CHECK(r.repairs & CPH_REPAIR_PLAN_WITHHELD);
    REQUIRE(cph_contract_parse(sibling, strlen(sibling), &l, &r) == CPH_CONTRACT_OK);
    CHECK_STR(r.speech, "Да");
    CHECK_EQ(r.plan_len, 0);
    REQUIRE(cph_contract_parse(array_before, strlen(array_before), &l, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 0);
    /* the only JSON value, merely fenced: motions released (EXTRACTED repair, no withholding) */
    REQUIRE(cph_contract_parse(fenced_sole, strlen(fenced_sole), &l, &r) == CPH_CONTRACT_OK);
    CHECK_EQ(r.plan_len, 1);
    CHECK(r.repairs & CPH_REPAIR_EXTRACTED);
    CHECK(!(r.repairs & CPH_REPAIR_PLAN_WITHHELD));
}

int main(void)
{
    heap_meter_install();
    RUN(test_spec_example);
    RUN(test_gesture_mapping);
    RUN(test_every_enum_value_accepted);
    RUN(test_param_and_duration_boundaries);
    RUN(test_plan_limits);
    RUN(test_step_level_drops);
    RUN(test_invalid_replies);
    RUN(test_escaped_surrogates);
    RUN(test_repairs);
    RUN(test_speech_limits);
    RUN(test_thought);
    RUN(test_schema_matches_validator);
    RUN(test_describe_mentions_tables);
    RUN(test_reply_roundtrip);
    RUN(test_motion_gate);
    RUN(test_speech_invisible_chars);
    RUN(test_extraction_top_level_only);
    RUN(test_oom_paths_do_not_leak);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_contract");
}
