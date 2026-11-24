#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "cp_proto.h"
#include "cph_contract.h"
#include "cph_internal.h"
#include "cph_utf8.h"

/*
 * ---- Tables: the single source of truth for validator, JSON schema and prompt description ----
 * All values are [ПРЕДЛОЖЕНИЕ]; amplitudes / durations are [НЕ ИЗМЕРЕНО] (spec 9.5) and must be tuned
 * on hardware. Every duration stays <= CP_MOTION_MAX_DURATION_MS (protocol limit).
 */

static const cph_mood_info_t k_moods[CPH_MOOD_COUNT] = {
    {"neutral", 0x40, 0xA0, 0xFF, "спокойное"},
    {"happy", 0xFF, 0xD0, 0x30, "радость"},
    {"curious", 0x30, 0xE0, 0xC0, "любопытство"},
    {"excited", 0xFF, 0x80, 0x20, "восторг"},
    {"sleepy", 0x50, 0x40, 0xA0, "сонный"},
    {"sad", 0x30, 0x50, 0xC0, "грусть"},
    {"grumpy", 0xFF, 0x30, 0x20, "ворчливый"},
    {"scared", 0xE0, 0xE0, 0xFF, "испуг"},
    {"sly", 0x90, 0x30, 0xE0, "хитрый"},
    {"love", 0xFF, 0x50, 0xA0, "нежность"},
};

static const cph_sfx_info_t k_sfx[CPH_SFX_COUNT] = {
    {"none", "без звука"},
    {"gasp", "удивлённый вдох"},
    {"giggle", "хихиканье"},
    {"hmm", "задумчивое «хмм»"},
    {"yawn", "зевок"},
    {"purr", "мурлыканье"},
    {"beep_happy", "радостный писк"},
    {"beep_sad", "грустный писк"},
    {"growl", "ворчание"},
    {"whee", "«уиии!»"},
};

static const cph_action_info_t k_actions[CPH_ACT_COUNT] = {
    {"steer_look", CP_GESTURE_STEER_LOOK, -100, 100, 0, 200, 1500, 400,
     "повернуть передние колёса к собеседнику; param — куда, -100 (влево) .. 100 (вправо)", false, false},
    {"pet_wiggle", CP_GESTURE_PET_WIGGLE, 1, 4, 2, 300, 1500, 600, "радостное виляние; param — число покачиваний 1..4", true, false},
    {"suspension_nod", CP_GESTURE_SUSPENSION_NOD, 1, 3, 1, 200, 900, 300,
     "кивок подвеской (короткий толчок вперёд и торможение); param — число кивков 1..3", true, false},
    {"sly_creep", CP_GESTURE_SLY_CREEP, 5, 30, 15, 500, 2000, 1500,
     "хитрое медленное подкрадывание вперёд; param — скорость 5..30 (проценты от лимита)", true, false},
    {"startled_back", CP_GESTURE_STARTLED_BACK, 10, 40, 25, 200, 600, 300,
     "испуганный отскок назад; param — сила 10..40 (проценты от лимита)", true, false},
    {"air_panic_wiggle", CP_GESTURE_AIR_PANIC_WIGGLE, 1, 5, 3, 300, 2000, 1000,
     "паника в воздухе, только когда тебя подняли; param — интенсивность 1..5", false, true},
    {"grumpy_shimmy", CP_GESTURE_GRUMPY_SHIMMY, 1, 4, 2, 300, 1500, 800,
     "недовольное ёрзание на месте; param — число ёрзаний 1..4", true, false},
};

const cph_mood_info_t *cph_mood_info(cph_mood_t m)
{
    return ((unsigned)m < (unsigned)CPH_MOOD_COUNT) ? &k_moods[m] : NULL;
}

const cph_sfx_info_t *cph_sfx_info(cph_sfx_t s)
{
    return ((unsigned)s < (unsigned)CPH_SFX_COUNT) ? &k_sfx[s] : NULL;
}

const cph_action_info_t *cph_action_info(cph_action_t a)
{
    return ((unsigned)a < (unsigned)CPH_ACT_COUNT) ? &k_actions[a] : NULL;
}

const char *cph_mood_name(cph_mood_t m)
{
    const cph_mood_info_t *i = cph_mood_info(m);
    return i != NULL ? i->name : "?";
}

const char *cph_sfx_name(cph_sfx_t s)
{
    const cph_sfx_info_t *i = cph_sfx_info(s);
    return i != NULL ? i->name : "?";
}

const char *cph_action_name(cph_action_t a)
{
    const cph_action_info_t *i = cph_action_info(a);
    return i != NULL ? i->name : "?";
}

cph_contract_limits_t cph_contract_limits_default(void)
{
    cph_contract_limits_t l;
    l.speech_max_bytes = 768;
    l.speech_max_chars = 280;
    l.plan_max_total_ms = 6000;
    return l;
}

cph_contract_limits_t cph_contract_limits_sanitize(cph_contract_limits_t l)
{
    cph_contract_limits_t d = cph_contract_limits_default();
    if (l.speech_max_bytes == 0) {
        l.speech_max_bytes = d.speech_max_bytes;
    }
    if (l.speech_max_bytes > CPH_SPEECH_MAX_BYTES) {
        l.speech_max_bytes = (uint16_t)CPH_SPEECH_MAX_BYTES;
    }
    if (l.speech_max_chars == 0) {
        l.speech_max_chars = d.speech_max_chars;
    }
    if (l.speech_max_chars > CPH_SPEECH_MAX_CHARS) {
        l.speech_max_chars = (uint16_t)CPH_SPEECH_MAX_CHARS;
    }
    if (l.plan_max_total_ms == 0) {
        l.plan_max_total_ms = d.plan_max_total_ms;
    }
    return l;
}

const char *cph_contract_result_name(cph_contract_result_t r)
{
    switch (r) {
    case CPH_CONTRACT_OK: return "ok";
    case CPH_CONTRACT_NO_OBJECT: return "no_object";
    case CPH_CONTRACT_TOO_COMPLEX: return "too_complex";
    case CPH_CONTRACT_SYNTAX: return "syntax";
    case CPH_CONTRACT_NO_SPEECH: return "no_speech";
    case CPH_CONTRACT_BAD_UTF8: return "bad_utf8";
    case CPH_CONTRACT_WRONG_TYPE: return "wrong_type";
    }
    return "unknown";
}

void cph_reply_reset(cph_reply_t *out)
{
    memset(out, 0, sizeof(*out));
    out->mood = CPH_MOOD_NEUTRAL;
    out->eye_r = k_moods[CPH_MOOD_NEUTRAL].r;
    out->eye_g = k_moods[CPH_MOOD_NEUTRAL].g;
    out->eye_b = k_moods[CPH_MOOD_NEUTRAL].b;
    out->sfx = CPH_SFX_NONE;
}

/* ---- validator ---- */

/* Schema / prompt order: speech_ru FIRST (so that streaming can start speaking early - generation order
 * following schema order is [НЕ ПРОВЕРЕНО], measure with cph_cli ask --stream), thought last. */
static const char *const k_known_keys[] = {"speech_ru", "mood", "eye_color_hex", "local_sfx", "motion_plan",
                                           "thought"};
#define KNOWN_KEY_COUNT (sizeof(k_known_keys) / sizeof(k_known_keys[0]))

static bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void trim(const char **s, size_t *len)
{
    while (*len > 0 && is_ws((*s)[0])) {
        (*s)++;
        (*len)--;
    }
    while (*len > 0 && is_ws((*s)[*len - 1])) {
        (*len)--;
    }
}

/* Enum lookup: exact match, else trimmed ASCII case-insensitive match (*folded = true). -1 if none. */
static int match_name(const char *v, const char *(*name_of)(unsigned), unsigned count, bool *folded)
{
    unsigned i;
    const char *t = v;
    size_t tl = strlen(v);
    *folded = false;
    for (i = 0; i < count; i++) {
        if (strcmp(v, name_of(i)) == 0) {
            return (int)i;
        }
    }
    trim(&t, &tl);
    for (i = 0; i < count; i++) {
        if (cph_ascii_ieq_n(t, tl, name_of(i))) {
            *folded = true;
            return (int)i;
        }
    }
    return -1;
}

static const char *mood_name_u(unsigned i)
{
    return k_moods[i].name;
}

static const char *sfx_name_u(unsigned i)
{
    return k_sfx[i].name;
}

static const char *action_name_u(unsigned i)
{
    return k_actions[i].name;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool parse_color(const char *s, uint8_t *r, uint8_t *g, uint8_t *b)
{
    int v[6];
    int i;
    if (strlen(s) != 7 || s[0] != '#') {
        return false;
    }
    for (i = 0; i < 6; i++) {
        v[i] = hexval(s[i + 1]);
        if (v[i] < 0) {
            return false;
        }
    }
    *r = (uint8_t)(v[0] * 16 + v[1]);
    *g = (uint8_t)(v[2] * 16 + v[3]);
    *b = (uint8_t)(v[4] * 16 + v[5]);
    return true;
}

/* Rounds and clamps a JSON number into [lo, hi]; *changed if the value had to be modified. */
static int32_t clamp_number(double d, int32_t lo, int32_t hi, bool *changed)
{
    double r;
    int32_t v;
    if (!(d >= (double)lo)) { /* also catches -inf */
        *changed = true;
        return lo;
    }
    if (!(d <= (double)hi)) { /* also catches +inf */
        *changed = true;
        return hi;
    }
    r = d >= 0.0 ? d + 0.5 : d - 0.5;
    v = (int32_t)r; /* truncation toward zero after the +-0.5 shift = round half away from zero */
    if (v < lo) {
        v = lo;
    }
    if (v > hi) {
        v = hi;
    }
    if ((double)v != d) {
        *changed = true;
    }
    return v;
}

/* "absent" for optional fields: missing or JSON null. */
static bool absent(const cJSON *it)
{
    return it == NULL || cJSON_IsNull(it);
}

static bool gated_out(const cph_action_info_t *ai, const cph_motion_gate_t *g)
{
    if (g == NULL) {
        return false; /* cph_contract_parse: no robot state known, no gating */
    }
    if (g->motion_inhibited) {
        return true;
    }
    if (g->lifted) {
        return ai->drives_wheels;
    }
    return ai->only_lifted;
}

static void parse_plan(const cJSON *plan, const cph_contract_limits_t *lim, const cph_motion_gate_t *gate,
                       cph_reply_t *out)
{
    const cJSON *step;
    uint32_t total_ms = 0;
    bool total_exceeded = false;
    cJSON_ArrayForEach(step, plan)
    {
        const cJSON *jact, *jparam, *jdur;
        const cph_action_info_t *ai;
        int idx;
        bool folded = false, changed = false;
        int32_t param, dur;
        if (!cJSON_IsObject(step)) {
            out->steps_dropped++;
            continue;
        }
        jact = cJSON_GetObjectItemCaseSensitive(step, "action");
        jparam = cJSON_GetObjectItemCaseSensitive(step, "param");
        jdur = cJSON_GetObjectItemCaseSensitive(step, "duration_ms");
        if (!cJSON_IsString(jact)) {
            out->steps_dropped++;
            continue;
        }
        idx = match_name(jact->valuestring, action_name_u, (unsigned)CPH_ACT_COUNT, &folded);
        if (idx < 0 || (!absent(jparam) && !cJSON_IsNumber(jparam)) || (!absent(jdur) && !cJSON_IsNumber(jdur))) {
            out->steps_dropped++;
            continue;
        }
        if (folded) {
            out->repairs |= CPH_REPAIR_ENUM_CASE;
        }
        ai = &k_actions[idx];
        if (gated_out(ai, gate)) {
            out->steps_dropped++;
            out->steps_gated++;
            out->repairs |= CPH_REPAIR_STEP_GATED;
            continue;
        }
        if (absent(jparam)) {
            param = ai->param_default;
            out->repairs |= CPH_REPAIR_DEFAULTED;
        } else {
            param = clamp_number(jparam->valuedouble, ai->param_min, ai->param_max, &changed);
        }
        if (absent(jdur)) {
            dur = ai->duration_default_ms;
            out->repairs |= CPH_REPAIR_DEFAULTED;
        } else {
            dur = clamp_number(jdur->valuedouble, ai->duration_min_ms, ai->duration_max_ms, &changed);
        }
        if (out->plan_len >= CPH_PLAN_MAX_STEPS || total_exceeded ||
            total_ms + (uint32_t)dur > (uint32_t)lim->plan_max_total_ms) {
            total_exceeded = total_exceeded || out->plan_len < CPH_PLAN_MAX_STEPS;
            out->steps_dropped++;
            continue;
        }
        if (changed) {
            out->steps_clamped++;
            out->repairs |= CPH_REPAIR_STEP_CLAMPED;
        }
        out->plan[out->plan_len].action = (cph_action_t)idx;
        out->plan[out->plan_len].gesture_id = ai->gesture_id;
        out->plan[out->plan_len].param = (int16_t)param;
        out->plan[out->plan_len].duration_ms = (uint16_t)dur;
        out->plan_len++;
        total_ms += (uint32_t)dur;
    }
    if (out->steps_dropped > 0) {
        out->repairs |= CPH_REPAIR_STEP_DROPPED;
    }
}

static cph_contract_result_t parse_speech(const cJSON *js, const cph_contract_limits_t *lim, cph_reply_t *out)
{
    const char *s;
    size_t len, cut, i, chars = 0;
    if (!cJSON_IsString(js)) {
        return js == NULL || cJSON_IsNull(js) ? CPH_CONTRACT_NO_SPEECH : CPH_CONTRACT_WRONG_TYPE;
    }
    s = js->valuestring;
    len = strlen(s);
    if (!cph_utf8_valid(s, len, NULL)) {
        return CPH_CONTRACT_BAD_UTF8;
    }
    trim(&s, &len);
    cut = cph_utf8_clip_pretty(s, len, lim->speech_max_bytes, lim->speech_max_chars);
    if (cut < len) {
        out->repairs |= CPH_REPAIR_SPEECH_CLIPPED;
    }
    /* clean: control / C1 / line separators -> space, zero-width and bidi controls removed (the streaming
     * segmenter applies exactly the same rules), then trim spaces at both ends */
    {
        size_t pos = 0, o = 0;
        while (pos < cut) {
            size_t st = pos;
            uint32_t cp = cph_utf8_next(s, cut, &pos);
            cph_cp_class_t k = cph_cp_class(cp);
            if (k == CPH_CP_DROP) {
                out->repairs |= CPH_REPAIR_SPEECH_CONTROL;
                continue;
            }
            if (k == CPH_CP_SPACE) {
                if (cp != ' ') {
                    out->repairs |= CPH_REPAIR_SPEECH_CONTROL;
                }
                out->speech[o++] = ' ';
                continue;
            }
            memcpy(out->speech + o, s + st, pos - st);
            o += pos - st;
        }
        while (o > 0 && out->speech[o - 1] == ' ') {
            o--;
        }
        i = 0;
        while (i < o && out->speech[i] == ' ') {
            i++;
        }
        memmove(out->speech, out->speech + i, o - i);
        cut = o - i;
        out->speech[cut] = '\0';
    }
    (void)cph_utf8_valid(out->speech, cut, &chars);
    out->speech_len = (uint16_t)cut;
    out->speech_chars = (uint16_t)chars;
    return CPH_CONTRACT_OK;
}

static cph_contract_result_t parse_root(const cJSON *root, const cph_contract_limits_t *lim,
                                        const cph_motion_gate_t *gate, cph_reply_t *out)
{
    const cJSON *child;
    const cJSON *jmood = NULL, *jcolor = NULL, *jsfx = NULL, *jspeech = NULL, *jplan = NULL, *jthought = NULL;
    const cJSON **slots[KNOWN_KEY_COUNT];
    cph_contract_result_t r;
    bool folded;
    size_t k;

    slots[0] = &jspeech;
    slots[1] = &jmood;
    slots[2] = &jcolor;
    slots[3] = &jsfx;
    slots[4] = &jplan;
    slots[5] = &jthought;
    cJSON_ArrayForEach(child, root)
    {
        bool known = false;
        for (k = 0; k < KNOWN_KEY_COUNT; k++) {
            if (child->string != NULL && strcmp(child->string, k_known_keys[k]) == 0) {
                known = true;
                if (*slots[k] == NULL) {
                    *slots[k] = child;
                } else {
                    out->repairs |= CPH_REPAIR_DUPLICATE_KEY;
                }
                break;
            }
        }
        if (!known) {
            out->repairs |= CPH_REPAIR_UNKNOWN_FIELD;
        }
    }

    /* I3: type checks first, so that a wrong type is never partially executed. */
    if ((!absent(jmood) && !cJSON_IsString(jmood)) || (!absent(jcolor) && !cJSON_IsString(jcolor)) ||
        (!absent(jsfx) && !cJSON_IsString(jsfx)) || (!absent(jthought) && !cJSON_IsString(jthought)) ||
        (!absent(jplan) && !cJSON_IsArray(jplan))) {
        return CPH_CONTRACT_WRONG_TYPE;
    }
    r = parse_speech(jspeech, lim, out);
    if (r != CPH_CONTRACT_OK) {
        return r;
    }

    if (absent(jmood)) {
        out->repairs |= CPH_REPAIR_DEFAULTED;
    } else {
        int idx = match_name(jmood->valuestring, mood_name_u, (unsigned)CPH_MOOD_COUNT, &folded);
        if (idx < 0) {
            out->repairs |= CPH_REPAIR_ENUM_UNKNOWN;
        } else {
            out->mood = (cph_mood_t)idx;
            if (folded) {
                out->repairs |= CPH_REPAIR_ENUM_CASE;
            }
        }
    }
    out->eye_r = k_moods[out->mood].r;
    out->eye_g = k_moods[out->mood].g;
    out->eye_b = k_moods[out->mood].b;
    if (absent(jcolor)) {
        out->repairs |= CPH_REPAIR_DEFAULTED;
    } else {
        uint8_t cr, cg, cb;
        if (parse_color(jcolor->valuestring, &cr, &cg, &cb)) {
            out->eye_r = cr;
            out->eye_g = cg;
            out->eye_b = cb;
        } else {
            out->repairs |= CPH_REPAIR_COLOR;
        }
    }

    if (absent(jsfx)) {
        out->repairs |= CPH_REPAIR_DEFAULTED;
    } else {
        int idx = match_name(jsfx->valuestring, sfx_name_u, (unsigned)CPH_SFX_COUNT, &folded);
        if (idx < 0) {
            out->repairs |= CPH_REPAIR_ENUM_UNKNOWN;
        } else {
            out->sfx = (cph_sfx_t)idx;
            if (folded) {
                out->repairs |= CPH_REPAIR_ENUM_CASE;
            }
        }
    }

    if (absent(jplan)) {
        out->repairs |= CPH_REPAIR_DEFAULTED;
    } else {
        parse_plan(jplan, lim, gate, out);
    }

    if (absent(jthought)) {
        out->repairs |= CPH_REPAIR_DEFAULTED;
    } else {
        const char *t = jthought->valuestring;
        size_t tl = strlen(t);
        if (!cph_utf8_valid(t, tl, NULL)) {
            out->repairs |= CPH_REPAIR_THOUGHT;
        } else {
            size_t cut = cph_utf8_clip(t, tl, CPH_THOUGHT_MAX_BYTES, CPH_THOUGHT_MAX_BYTES);
            size_t i;
            if (cut < tl) {
                out->repairs |= CPH_REPAIR_THOUGHT;
            }
            memcpy(out->thought, t, cut);
            out->thought[cut] = '\0';
            for (i = 0; i < cut; i++) {
                if ((unsigned char)out->thought[i] < 0x20u) {
                    out->thought[i] = ' ';
                }
            }
        }
    }
    return CPH_CONTRACT_OK;
}

cph_contract_result_t cph_contract_parse(const char *text, size_t len, const cph_contract_limits_t *limits,
                                         cph_reply_t *out)
{
    return cph_contract_parse_gated(text, len, limits, NULL, out);
}

cph_contract_result_t cph_contract_parse_gated(const char *text, size_t len, const cph_contract_limits_t *limits,
                                               const cph_motion_gate_t *gate, cph_reply_t *out)
{
    cph_contract_limits_t lim;
    bool wrapped = false, too_complex = false;
    cJSON *root;
    cph_contract_result_t r;
    cph_reply_reset(out);
    lim = cph_contract_limits_sanitize(limits != NULL ? *limits : cph_contract_limits_default());
    if (text == NULL || len == 0) {
        return CPH_CONTRACT_NO_OBJECT;
    }
    if (memchr(text, '{', len) == NULL) {
        return CPH_CONTRACT_NO_OBJECT;
    }
    root = cph_json_parse_object_in_text(text, len, &wrapped, &too_complex);
    if (root == NULL) {
        return too_complex ? CPH_CONTRACT_TOO_COMPLEX : CPH_CONTRACT_SYNTAX;
    }
    if (wrapped) {
        out->repairs |= CPH_REPAIR_EXTRACTED;
    }
    r = parse_root(root, &lim, gate, out);
    cJSON_Delete(root);
    if (r != CPH_CONTRACT_OK) {
        cph_reply_reset(out);
    }
    return r;
}

/* ---- schema (generated from the tables) ---- */

static cJSON *enum_string_schema(const char *(*name_of)(unsigned), unsigned count)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    unsigned i;
    if (o == NULL || arr == NULL) {
        cJSON_Delete(o);
        cJSON_Delete(arr);
        return NULL;
    }
    cJSON_AddItemToObjectCS(o, "type", cJSON_CreateStringReference("string"));
    for (i = 0; i < count; i++) {
        cJSON *s = cJSON_CreateStringReference(name_of(i));
        if (s == NULL) {
            cJSON_Delete(o);
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, s);
    }
    cJSON_AddItemToObjectCS(o, "enum", arr);
    return o;
}

static cJSON *type_schema(const char *type)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *t = cJSON_CreateStringReference(type);
    if (o == NULL || t == NULL) {
        cJSON_Delete(o);
        cJSON_Delete(t);
        return NULL;
    }
    cJSON_AddItemToObjectCS(o, "type", t);
    return o;
}

static cJSON *required_list(const char *const *names, size_t n)
{
    cJSON *arr = cJSON_CreateArray();
    size_t i;
    if (arr == NULL) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        cJSON *s = cJSON_CreateStringReference(names[i]);
        if (s == NULL) {
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, s);
    }
    return arr;
}

/* Adds item to obj under a constant key; deletes item and returns false if item is NULL. */
static bool add_cs(cJSON *obj, const char *key, cJSON *item)
{
    if (item == NULL) {
        return false;
    }
    if (!cJSON_AddItemToObjectCS(obj, key, item)) {
        cJSON_Delete(item);
        return false;
    }
    return true;
}

void *cph_contract_schema_create(void)
{
    static const char *const step_keys[] = {"action", "param", "duration_ms"};
    cJSON *root = cJSON_CreateObject();
    cJSON *props = cJSON_CreateObject();
    cJSON *plan = NULL, *step = NULL, *step_props = NULL;
    bool ok = root != NULL && props != NULL;

    ok = ok && add_cs(root, "type", cJSON_CreateStringReference("object"));
    if (ok) {
        ok = add_cs(root, "properties", props);
        if (!ok) {
            props = NULL;
        }
    } else {
        cJSON_Delete(props);
        props = NULL;
    }
    ok = ok && add_cs(props, "speech_ru", type_schema("string"));
    ok = ok && add_cs(props, "mood", enum_string_schema(mood_name_u, (unsigned)CPH_MOOD_COUNT));
    ok = ok && add_cs(props, "eye_color_hex", type_schema("string"));
    ok = ok && add_cs(props, "local_sfx", enum_string_schema(sfx_name_u, (unsigned)CPH_SFX_COUNT));
    if (ok) {
        plan = type_schema("array");
        step = type_schema("object");
        step_props = cJSON_CreateObject();
        ok = plan != NULL && step != NULL && step_props != NULL;
        ok = ok && add_cs(step_props, "action", enum_string_schema(action_name_u, (unsigned)CPH_ACT_COUNT));
        ok = ok && add_cs(step_props, "param", type_schema("integer"));
        ok = ok && add_cs(step_props, "duration_ms", type_schema("integer"));
        if (ok) {
            ok = add_cs(step, "properties", step_props);
            step_props = NULL;
        }
        ok = ok && add_cs(step, "required", required_list(step_keys, 3));
        ok = ok && add_cs(step, "additionalProperties", cJSON_CreateFalse());
        if (ok) {
            ok = add_cs(plan, "items", step);
            step = NULL;
        }
        if (ok) {
            ok = add_cs(props, "motion_plan", plan);
            plan = NULL;
        }
        cJSON_Delete(step_props);
        cJSON_Delete(step);
        cJSON_Delete(plan);
    }
    ok = ok && add_cs(props, "thought", type_schema("string"));
    ok = ok && add_cs(root, "required", required_list(k_known_keys, KNOWN_KEY_COUNT));
    ok = ok && add_cs(root, "additionalProperties", cJSON_CreateFalse());
    if (!ok) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

/* ---- prompt description (generated from the tables) ---- */

size_t cph_contract_describe(char *buf, size_t cap, const cph_contract_limits_t *limits)
{
    cph_contract_limits_t lim = cph_contract_limits_sanitize(limits != NULL ? *limits : cph_contract_limits_default());
    cph_sbuf_t b;
    unsigned i;
    cph_sbuf_init(&b, buf, cap);
    cph_sbuf_put(&b, "ФОРМАТ ОТВЕТА. Отвечай только одним JSON-объектом, без markdown и без текста до или после "
                     "него. Все поля обязательны:\n");
    cph_sbuf_put(&b, "- speech_ru (первым полем): что ты скажешь вслух, по-русски, живой разговорной речью, не длиннее ");
    cph_sbuf_put_uint(&b, lim.speech_max_chars);
    cph_sbuf_put(&b, " символов. Без эмодзи, без разметки, без списков, цифры словами там, где так говорят.\n");
    cph_sbuf_put(&b, "- mood: настроение, управляет глазами. Одно из: ");
    for (i = 0; i < (unsigned)CPH_MOOD_COUNT; i++) {
        cph_sbuf_put(&b, i ? ", " : "");
        cph_sbuf_put(&b, k_moods[i].name);
        cph_sbuf_put(&b, " (");
        cph_sbuf_put(&b, k_moods[i].hint_ru);
        cph_sbuf_put(&b, ")");
    }
    cph_sbuf_put(&b, ".\n- eye_color_hex: цвет глаз строкой \"#RRGGBB\", под настроение.\n");
    cph_sbuf_put(&b, "- local_sfx: короткий записанный звук до речи. Одно из: ");
    for (i = 0; i < (unsigned)CPH_SFX_COUNT; i++) {
        cph_sbuf_put(&b, i ? ", " : "");
        cph_sbuf_put(&b, k_sfx[i].name);
        cph_sbuf_put(&b, " (");
        cph_sbuf_put(&b, k_sfx[i].hint_ru);
        cph_sbuf_put(&b, ")");
    }
    cph_sbuf_put(&b, ".\n");
    cph_sbuf_put(&b, "- motion_plan: массив из 0..");
    cph_sbuf_put_uint(&b, CPH_PLAN_MAX_STEPS);
    cph_sbuf_put(&b, " шагов {\"action\", \"param\", \"duration_ms\"}, выполняются по порядку, всего не дольше ");
    cph_sbuf_put_uint(&b, lim.plan_max_total_ms);
    cph_sbuf_put(&b, " мс. Пустой массив — стоять на месте. action — одно из:\n");
    for (i = 0; i < (unsigned)CPH_ACT_COUNT; i++) {
        const cph_action_info_t *a = &k_actions[i];
        cph_sbuf_put(&b, "  * ");
        cph_sbuf_put(&b, a->name);
        cph_sbuf_put(&b, ": ");
        cph_sbuf_put(&b, a->hint_ru);
        cph_sbuf_put(&b, "; duration_ms ");
        cph_sbuf_put_uint(&b, a->duration_min_ms);
        cph_sbuf_put(&b, "..");
        cph_sbuf_put_uint(&b, a->duration_max_ms);
        cph_sbuf_put(&b, ".\n");
    }
    cph_sbuf_put(&b, "- thought: одна короткая фраза о том, что ты хочешь сделать (для журнала, вслух не "
                     "звучит).\n");
    return cph_sbuf_finish(&b);
}

/* ---- canonical serialisation for the history ---- */

size_t cph_reply_to_json(const cph_reply_t *r, char *buf, size_t cap)
{
    char color[8];
    cJSON *root = cJSON_CreateObject();
    cJSON *plan = cJSON_CreateArray();
    bool ok = root != NULL && plan != NULL;
    size_t i, n = 0;
    (void)snprintf(color, sizeof(color), "#%02X%02X%02X", (unsigned)r->eye_r, (unsigned)r->eye_g,
                   (unsigned)r->eye_b);
    ok = ok && add_cs(root, "speech_ru", cJSON_CreateStringReference(r->speech));
    ok = ok && add_cs(root, "mood", cJSON_CreateStringReference(cph_mood_name(r->mood)));
    ok = ok && add_cs(root, "eye_color_hex", cJSON_CreateString(color));
    ok = ok && add_cs(root, "local_sfx", cJSON_CreateStringReference(cph_sfx_name(r->sfx)));
    for (i = 0; ok && i < r->plan_len && i < CPH_PLAN_MAX_STEPS; i++) {
        cJSON *s = cJSON_CreateObject();
        ok = s != NULL;
        ok = ok && add_cs(s, "action", cJSON_CreateStringReference(cph_action_name(r->plan[i].action)));
        ok = ok && add_cs(s, "param", cJSON_CreateNumber((double)r->plan[i].param));
        ok = ok && add_cs(s, "duration_ms", cJSON_CreateNumber((double)r->plan[i].duration_ms));
        if (s != NULL && !cJSON_AddItemToArray(plan, s)) {
            cJSON_Delete(s);
            ok = false;
        }
    }
    if (ok) {
        ok = add_cs(root, "motion_plan", plan);
        plan = NULL;
    }
    if (ok) {
        n = cph_json_print(root, buf, cap);
    }
    cJSON_Delete(plan);
    cJSON_Delete(root);
    return n;
}
