/*
 * Response contract (spec 9.4, ADR-013): the JSON object the LLM must return, the closed enums, the
 * per-action firmware limits, the validator, and the JSON schema / prompt description generated from
 * the SAME tables (single source of truth).
 *
 * Strictness rules (also in components/cp_harness/README.md):
 *   INVALID - reply is not executed, the harness retries / falls back:
 *     I1 no JSON object can be found in the text, or it does not parse, or it nests deeper than
 *        CPH_JSON_MAX_DEPTH, or it holds more than CPH_JSON_MAX_VALUES values;
 *     I2 `speech_ru` is missing, or is not a string, or is not valid UTF-8;
 *     I3 a known top-level field has the wrong JSON type (mood / eye_color_hex / local_sfx / thought not
 *        a string, motion_plan not an array). JSON null counts as "absent", not as a wrong type.
 *   REPAIRABLE - reply is executed, the repair is recorded in cph_reply_t.repairs (bit set) and counted:
 *     R_EXTRACTED      object was wrapped in markdown fences or prose and had to be cut out;
 *     R_DEFAULTED      an optional field was absent / null and got its default;
 *     R_ENUM_CASE      enum matched only after trimming / ASCII case folding ("Happy " -> happy);
 *     R_ENUM_UNKNOWN   unknown mood -> neutral, unknown sfx -> none;
 *     R_COLOR          eye_color_hex not "#RRGGBB" -> default colour of the final mood;
 *     R_SPEECH_CLIPPED speech longer than the limits -> cut at a code point (sentence end if possible);
 *     R_SPEECH_CONTROL control characters in speech replaced by spaces;
 *     R_THOUGHT        thought clipped, or invalid UTF-8 in thought (log-only field) -> emptied;
 *     R_STEP_DROPPED   a motion step was dropped: not an object, unknown action, param/duration not a
 *                      number, beyond CPH_PLAN_MAX_STEPS, or beyond the total duration cap;
 *     R_STEP_CLAMPED   param / duration out of the firmware range or not an integer -> rounded, clamped;
 *     R_UNKNOWN_FIELD  extra top-level fields were ignored;
 *     R_DUPLICATE_KEY  a known key appeared twice; the first occurrence is used.
 *   Every value that reaches cph_reply_t is inside its table range - the LLM never sets raw PWM.
 */
#ifndef CPH_CONTRACT_H
#define CPH_CONTRACT_H

#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Compile-time capacities (hard ceilings). Runtime limits in cph_contract_limits_t may only be lower. */
#define CPH_SPEECH_MAX_BYTES 1024u
#define CPH_SPEECH_MAX_CHARS 400u
#define CPH_THOUGHT_MAX_BYTES 240u
#define CPH_PLAN_MAX_STEPS 6u
#define CPH_JSON_MAX_DEPTH 8u     /* pre-checked before cJSON sees the text (bounds recursion / stack) */
#define CPH_JSON_MAX_VALUES 1024u /* pre-checked: bounds the cJSON DOM size (heap) */

/* [ПРЕДЛОЖЕНИЕ] enum values, owner must approve. Order = wire/table order, never reorder (logs). */
typedef enum {
    CPH_MOOD_NEUTRAL = 0,
    CPH_MOOD_HAPPY,
    CPH_MOOD_CURIOUS,
    CPH_MOOD_EXCITED,
    CPH_MOOD_SLEEPY,
    CPH_MOOD_SAD,
    CPH_MOOD_GRUMPY,
    CPH_MOOD_SCARED,
    CPH_MOOD_SLY,
    CPH_MOOD_LOVE,
    CPH_MOOD_COUNT
} cph_mood_t;

typedef enum {
    CPH_SFX_NONE = 0,
    CPH_SFX_GASP,
    CPH_SFX_GIGGLE,
    CPH_SFX_HMM,
    CPH_SFX_YAWN,
    CPH_SFX_PURR,
    CPH_SFX_BEEP_HAPPY,
    CPH_SFX_BEEP_SAD,
    CPH_SFX_GROWL,
    CPH_SFX_WHEE,
    CPH_SFX_COUNT
} cph_sfx_t;

/* The 7 gestures of spec 9.5, in cp_proto gesture-id order. */
typedef enum {
    CPH_ACT_STEER_LOOK = 0,
    CPH_ACT_PET_WIGGLE,
    CPH_ACT_SUSPENSION_NOD,
    CPH_ACT_SLY_CREEP,
    CPH_ACT_STARTLED_BACK,
    CPH_ACT_AIR_PANIC_WIGGLE,
    CPH_ACT_GRUMPY_SHIMMY,
    CPH_ACT_COUNT
} cph_action_t;

typedef struct {
    const char *name;
    uint8_t r, g, b; /* default eye colour */
    const char *hint_ru;
} cph_mood_info_t;

typedef struct {
    const char *name;
    const char *hint_ru;
} cph_sfx_info_t;

typedef struct {
    const char *name;
    uint8_t gesture_id; /* cp_gesture_id_t (cp_proto.h) */
    int16_t param_min, param_max, param_default;
    uint16_t duration_min_ms, duration_max_ms, duration_default_ms;
    const char *hint_ru; /* meaning of the action and of param, shown to the model */
    bool drives_wheels;  /* moves the car (throttle) - never while lifted or inhibited */
    bool only_lifted;    /* allowed only while the robot is held in the air */
} cph_action_info_t;

const cph_mood_info_t *cph_mood_info(cph_mood_t m);       /* NULL if out of range */
const cph_sfx_info_t *cph_sfx_info(cph_sfx_t s);          /* NULL if out of range */
const cph_action_info_t *cph_action_info(cph_action_t a); /* NULL if out of range */

/* Runtime limits [ПРЕДЛОЖЕНИЕ] defaults from cph_contract_limits_default(). */
typedef struct {
    uint16_t speech_max_bytes;    /* default 768, <= CPH_SPEECH_MAX_BYTES */
    uint16_t speech_max_chars;    /* default 280, <= CPH_SPEECH_MAX_CHARS */
    uint16_t plan_max_total_ms;   /* default 6000: sum of kept step durations */
} cph_contract_limits_t;

cph_contract_limits_t cph_contract_limits_default(void);
/* Clamps a limits struct into the compile-time ceilings (0 -> default). */
cph_contract_limits_t cph_contract_limits_sanitize(cph_contract_limits_t l);

typedef struct {
    cph_action_t action;
    uint8_t gesture_id;
    int16_t param;
    uint16_t duration_ms;
} cph_motion_step_t;

/* Repair bits (see the strictness rules above). */
#define CPH_REPAIR_EXTRACTED (1u << 0)
#define CPH_REPAIR_DEFAULTED (1u << 1)
#define CPH_REPAIR_ENUM_CASE (1u << 2)
#define CPH_REPAIR_ENUM_UNKNOWN (1u << 3)
#define CPH_REPAIR_COLOR (1u << 4)
#define CPH_REPAIR_SPEECH_CLIPPED (1u << 5)
#define CPH_REPAIR_SPEECH_CONTROL (1u << 6)
#define CPH_REPAIR_THOUGHT (1u << 7)
#define CPH_REPAIR_STEP_DROPPED (1u << 8)
#define CPH_REPAIR_STEP_CLAMPED (1u << 9)
#define CPH_REPAIR_UNKNOWN_FIELD (1u << 10)
#define CPH_REPAIR_DUPLICATE_KEY (1u << 11)
#define CPH_REPAIR_STEP_GATED (1u << 12) /* a step was removed because of the robot state (lifted / inhibited) */
#define CPH_REPAIR_PLAN_WITHHELD (1u << 13) /* extracted object was not the only JSON value: motions dropped */
/* Repairs that change what the robot does or says (DEFAULTED, ENUM_CASE, SPEECH_CONTROL, THOUGHT,
 * UNKNOWN_FIELD, DUPLICATE_KEY are cosmetic). The CLI counts replies with these bits as "repaired". */
#define CPH_REPAIR_SIGNIFICANT_MASK                                                                    \
    (CPH_REPAIR_EXTRACTED | CPH_REPAIR_ENUM_UNKNOWN | CPH_REPAIR_COLOR | CPH_REPAIR_SPEECH_CLIPPED |     \
     CPH_REPAIR_STEP_DROPPED | CPH_REPAIR_STEP_CLAMPED | CPH_REPAIR_PLAN_WITHHELD)

typedef struct {
    char thought[CPH_THOUGHT_MAX_BYTES + 1]; /* log only, never spoken */
    cph_mood_t mood;
    uint8_t eye_r, eye_g, eye_b;
    cph_sfx_t sfx;
    char speech[CPH_SPEECH_MAX_BYTES + 1]; /* valid UTF-8, NUL-terminated */
    uint16_t speech_len;                   /* bytes */
    uint16_t speech_chars;                 /* code points */
    cph_motion_step_t plan[CPH_PLAN_MAX_STEPS];
    uint8_t plan_len;
    uint8_t steps_dropped;
    uint8_t steps_clamped;
    uint32_t repairs; /* CPH_REPAIR_* */
    uint8_t steps_gated; /* steps removed by the robot-state gate (also counted in steps_dropped) */
} cph_reply_t;

typedef enum {
    CPH_CONTRACT_OK = 0,
    CPH_CONTRACT_NO_OBJECT,     /* I1 */
    CPH_CONTRACT_TOO_COMPLEX,   /* I1: depth / value count */
    CPH_CONTRACT_SYNTAX,        /* I1 */
    CPH_CONTRACT_NO_SPEECH,     /* I2 */
    CPH_CONTRACT_BAD_UTF8,      /* I2 */
    CPH_CONTRACT_WRONG_TYPE,    /* I3 */
    CPH_CONTRACT_NO_MEMORY      /* the validator's temporary state could not be allocated */
} cph_contract_result_t;

const char *cph_contract_result_name(cph_contract_result_t r);

/*
 * Validates the model's text (the contract JSON, possibly wrapped) into *out. On anything other than
 * CPH_CONTRACT_OK, *out is reset to a safe neutral reply and must not be executed.
 * Allocates a temporary cJSON DOM (bounded by CPH_JSON_MAX_VALUES) and frees it on every path.
 */
cph_contract_result_t cph_contract_parse(const char *text, size_t len, const cph_contract_limits_t *limits,
                                         cph_reply_t *out);

/*
 * Robot-state gate applied by the validator (defence in depth, the S3 enforces its own limits):
 *   motion_inhibited (battery cutoff, estop, S3 refuses motion): every step is removed;
 *   lifted: only steps that do not drive the wheels remain (steer_look, air_panic_wiggle);
 *   not lifted: air_panic_wiggle is removed.
 */
typedef struct {
    bool lifted;
    bool motion_inhibited;
} cph_motion_gate_t;

/* cph_contract_parse with the gate (gate NULL = no gating; the harness always passes its context). */
cph_contract_result_t cph_contract_parse_gated(const char *text, size_t len, const cph_contract_limits_t *limits,
                                               const cph_motion_gate_t *gate, cph_reply_t *out);

/* Fills *out with a valid, empty neutral reply. */
void cph_reply_reset(cph_reply_t *out);

/* ---- Generated from the tables (single source of truth) ---- */

/*
 * Builds the JSON schema of the contract as a new cJSON object (caller frees with cJSON_Delete).
 * Uses only the JSON-schema subset that Anthropic structured outputs support: type, enum, properties,
 * required, items, additionalProperties:false; no numeric / length / maxItems constraints (those are
 * enforced by the validator). Returns NULL on allocation failure. Declared as void* to keep cJSON.h out
 * of this header; the result is a `cJSON *`.
 */
void *cph_contract_schema_create(void);

/* Writes the Russian description of the contract for the system prompt. Returns bytes written
 * (excluding NUL) or 0 if cap is too small. */
size_t cph_contract_describe(char *buf, size_t cap, const cph_contract_limits_t *limits);

/*
 * Serialises a validated reply back to compact contract JSON without `thought` (used as the assistant
 * turn in the conversation history). Returns bytes written (excluding NUL), 0 if cap is too small or
 * allocation failed.
 */
size_t cph_reply_to_json(const cph_reply_t *r, char *buf, size_t cap);

/* Name lookups for the CLI / logs. */
const char *cph_mood_name(cph_mood_t m);
const char *cph_sfx_name(cph_sfx_t s);
const char *cph_action_name(cph_action_t a);

#ifdef __cplusplus
}
#endif

#endif
