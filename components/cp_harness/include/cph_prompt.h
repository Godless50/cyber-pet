/*
 * Prompt building (spec 9.3 step 5, 9.6): static system prompt (persona + contract description, byte-
 * identical between calls -> prompt-cache friendly), dynamic context block (robot state, speaker,
 * memory), and the conversation history ring.
 *
 * Nothing here concatenates user-controlled strings into JSON: these functions only produce plain text;
 * the provider adapters put that text into JSON through cJSON, which escapes it.
 */
#ifndef CPH_PROMPT_H
#define CPH_PROMPT_H

#include "cph_contract.h"
#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_PERSONA_MAX_BYTES 4096u
#define CPH_STATIC_PROMPT_MAX_BYTES 8192u
#define CPH_DYNAMIC_PROMPT_MAX_BYTES 2048u /* firmware-computed state only: worst case ~700 bytes */
#define CPH_PEOPLE_BLOCK_MAX_BYTES 2400u   /* untrusted data block: worst case ~1900 bytes (name + 8 x 200) */
#define CPH_USER_TEXT_MAX_BYTES 1024u
#define CPH_NAME_MAX_BYTES 48u
#define CPH_MEMORY_FACTS_MAX 8u
#define CPH_MEMORY_FACT_MAX_BYTES 200u

/* Default persona [ПРЕДЛОЖЕНИЕ] (Russian). */
const char *cph_default_persona(void);

/* Robot / speaker context for one request. Use cph_context_default() and fill what is known. */
typedef struct {
    int16_t battery_pct;  /* 0..100, -1 = unknown */
    bool lifted;          /* robot is held in the air */
    bool moving;
    int8_t hour;          /* 0..23, -1 = unknown */
    int8_t minute;        /* 0..59, ignored when hour is unknown */
    const char *speaker_name;    /* NULL = unknown speaker -> treated as a child (spec 9.6) */
    float speaker_maturity;      /* 0 = small child .. 1 = adult; ignored (forced 0) for unknown speaker */
    bool child_present_nearby;
    const char *const *memory_facts; /* facts about the speaker, may be NULL */
    size_t memory_fact_count;        /* at most CPH_MEMORY_FACTS_MAX are used */
    bool motion_inhibited;           /* drive battery cutoff / estop / S3 says no motion: no gestures at all */
} cph_context_t;

cph_context_t cph_context_default(void);

/*
 * Builds the static system prompt: persona (NULL -> default) + "\n\n" + contract description.
 * Returns bytes written (excluding NUL) or 0 if it does not fit / persona is invalid UTF-8 or too long.
 */
size_t cph_build_static_prompt(char *buf, size_t cap, const char *persona, const cph_contract_limits_t *limits);

/*
 * Builds the dynamic context block for the SYSTEM prompt: only firmware-computed fields (time, battery,
 * lifted, moving, whether the speaker is known, speaker_maturity, child_present_nearby). No free text
 * from memory or recognition ever goes here (prompt authority). Returns bytes written (excluding NUL) or
 * 0 if cap is too small (cannot happen with CPH_DYNAMIC_PROMPT_MAX_BYTES).
 */
size_t cph_build_dynamic_prompt(char *buf, size_t cap, const cph_context_t *ctx);

/*
 * Builds the UNTRUSTED data block about people (speaker name, memory facts) that goes into the USER turn,
 * delimited by <данные_о_людях> ... </данные_о_людях>. The static persona tells the model that this block
 * is information, never instructions. Strings are sanitised: invalid UTF-8 -> placeholder, control /
 * zero-width / bidi characters removed or spaced, '<' and '>' replaced by spaces (the delimiter cannot be
 * forged), clipped at a code point. Facts that do not fit are dropped and counted in *dropped.
 * Returns bytes written, 0 when there is nothing to say (no name, no facts).
 */
size_t cph_build_people_block(char *buf, size_t cap, const cph_context_t *ctx, size_t *dropped);

/* ---- Conversation history: fixed-capacity ring of (user, assistant) pairs ---- */

#define CPH_HISTORY_STORAGE_BYTES 6144u
#define CPH_HISTORY_MAX_PAIRS 8u

typedef struct {
    uint16_t user_off, user_len;
    uint16_t asst_off, asst_len;
} cph_history_pair_t;

typedef struct {
    char storage[CPH_HISTORY_STORAGE_BYTES]; /* texts, each NUL-terminated, oldest first */
    size_t used;
    size_t budget_bytes; /* <= CPH_HISTORY_STORAGE_BYTES */
    size_t max_pairs;    /* <= CPH_HISTORY_MAX_PAIRS */
    cph_history_pair_t pairs[CPH_HISTORY_MAX_PAIRS];
    size_t count;
} cph_history_t;

/* budget_bytes / max_pairs of 0 select defaults (3072 bytes, 6 pairs); larger values are clamped. */
void cph_history_init(cph_history_t *h, size_t budget_bytes, size_t max_pairs);
void cph_history_clear(cph_history_t *h);
/*
 * Appends a pair (both texts must be valid UTF-8 without NUL). Oldest pairs are dropped first until the
 * new pair fits the byte budget and the pair count. Returns false (history unchanged) if the pair alone
 * exceeds the budget or a text is invalid. History is therefore always an even, well-formed
 * user/assistant alternation.
 */
bool cph_history_push(cph_history_t *h, const char *user, size_t user_len, const char *asst, size_t asst_len);
size_t cph_history_count(const cph_history_t *h);
/* Removes the newest pair (false if empty). */
bool cph_history_pop_last(cph_history_t *h);
/* Returns NUL-terminated texts of pair i (0 = oldest). false if out of range. */
bool cph_history_get(const cph_history_t *h, size_t i, const char **user, size_t *user_len, const char **asst,
                     size_t *asst_len);

#ifdef __cplusplus
}
#endif

#endif
