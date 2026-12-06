/*
 * Early speech from a growing JSON document:
 *
 * cph_jscan - streaming JSON scanner that tracks the top-level object keys and string state (escapes,
 *   \uXXXX incl. surrogate pairs, strings in other fields that contain the text "speech_ru", nested
 *   objects / arrays) and emits the DECODED bytes of the first top-level "speech_ru" string value as
 *   they arrive. Field order is not assumed. It never builds a DOM and allocates nothing.
 *   Candidate rule (review 3 #10) - the same as the batch extraction cph_json_parse_object_in_text:
 *   only values that start at a top-level position of the text count; prose is skipped; a top-level
 *   array is skipped with its whole span (balanced brackets, strings respected); an object that closes
 *   without a speech_ru key, is malformed before speech_ru was seen, or exceeds CPH_JSON_MAX_DEPTH /
 *   CPH_JSON_MAX_VALUES is skipped with its span and the scan continues; at most 8 objects are
 *   considered; an unbalanced span ends the scan. Once speech bytes were emitted the candidate is
 *   committed (a later defect of that object is caught by the final validator: the harness then treats
 *   the answer as partial).
 *
 * cph_segmenter - cuts the emitted speech into sentences for TTS: at . ! ? U+2026 and newline when the
 *   terminator run is followed by whitespace (so "3.5" and "т.е." are not cuts), closing quotes /
 *   brackets stay with their sentence, short abbreviations (word <= 2 letters before '.') are not cut,
 *   segments shorter than min_chars are merged with the next one, a sentence longer than max_chars is
 *   cut at its last space. Each segment gets the same treatment as the final validator: leading
 *   whitespace of the whole speech dropped, control characters -> space, valid UTF-8, never cut inside a
 *   code point. The byte / char caps of cph_contract_limits_t apply to the CLEANED text: when the next
 *   code point does not fit, the speech is cut at the last space (if that keeps at least half), else at
 *   the cap, and nothing more is emitted. The contract validator computes speech_ru with this very
 *   segmenter (cph_speech_clean), so for any document the concatenation of the emitted segments equals
 *   the validated speech_ru (prefix while streaming, equal at the end). Trailing whitespace is never
 *   emitted at the end of a segment - it is carried to the start of the next one.
 */
#ifndef CPH_SPEECH_STREAM_H
#define CPH_SPEECH_STREAM_H

#include "cph_contract.h"
#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cph_bytes_cb)(void *user, const char *bytes, size_t len);

typedef enum {
    CPH_JS_BEFORE = 0, /* before the top-level '{' */
    CPH_JS_KEY_OR_END, /* top level: expecting a key string or '}' */
    CPH_JS_KEY,        /* inside a top-level key string */
    CPH_JS_COLON,
    CPH_JS_VALUE,      /* expecting a top-level value */
    CPH_JS_STR,        /* inside a top-level string value */
    CPH_JS_NESTED,     /* inside a nested object / array (depth > 1) or a scalar */
    CPH_JS_AFTER_VALUE,/* expecting ',' or '}' */
    CPH_JS_DONE,       /* top-level object closed */
    CPH_JS_ERROR,
    CPH_JS_SKIP        /* skipping the span of a top-level array / rejected object */
} cph_jscan_state_t;

typedef struct {
    cph_jscan_state_t state;
    unsigned depth;        /* nesting depth inside NESTED */
    bool in_str;           /* inside a string within NESTED / scalar */
    bool esc;              /* previous char was a backslash */
    uint8_t uni_left;      /* hex digits still expected of \uXXXX */
    uint32_t uni;
    uint32_t hi_surrogate; /* pending high surrogate (0 = none) */
    bool expect_low;       /* a \u low surrogate must follow */
    char key[16];
    size_t key_len;
    bool key_overflow;
    bool target;           /* current top-level string is the speech_ru value */
    bool speech_seen;      /* speech_ru value started */
    bool speech_done;      /* speech_ru value closed */
    bool speech_not_string;
    cph_bytes_cb emit;
    void *user;
    size_t emitted_bytes;
    /* span of the current top-level value, tracked exactly like the batch extraction */
    unsigned span_depth;
    unsigned span_values;
    bool span_in_str, span_esc, span_complex, span_is_object;
    uint8_t candidates;    /* top-level objects started */
} cph_jscan_t;

void cph_jscan_init(cph_jscan_t *s, cph_bytes_cb emit, void *user);
void cph_jscan_feed(cph_jscan_t *s, const char *text, size_t len);

typedef struct {
    uint16_t min_chars; /* default 20 */
    uint16_t max_chars; /* default 140 */
} cph_segmenter_cfg_t;

cph_segmenter_cfg_t cph_segmenter_defaults(void);

/* Return false to stop further segments (e.g. the speaker refused audio). */
typedef bool (*cph_segment_cb)(void *user, const char *text, size_t len);

#define CPH_SEG_BUF_BYTES (CPH_SPEECH_MAX_BYTES + 8u)

typedef struct {
    cph_segmenter_cfg_t cfg;
    cph_contract_limits_t limits;
    cph_segment_cb cb;
    void *user;
    char buf[CPH_SEG_BUF_BYTES]; /* pending text (already cleaned) */
    size_t len;
    uint8_t utf8_pending[4];     /* incomplete UTF-8 sequence at the end of the input so far */
    size_t utf8_len;
    bool started;                /* leading whitespace already skipped */
    bool blocked;                /* invalid UTF-8 / caps reached / callback refused: no more segments */
    bool cb_refused;
    size_t out_bytes, out_chars; /* emitted so far */
    size_t buf_chars;            /* code points in buf */
    bool space_over;             /* a space did not fit under the caps */
    bool clipped;                /* the caps cut the speech (CPH_REPAIR_SPEECH_CLIPPED) */
    bool had_control;            /* control / invisible characters were replaced or removed */
    uint32_t segments;
} cph_segmenter_t;

void cph_segmenter_init(cph_segmenter_t *g, const cph_segmenter_cfg_t *cfg, const cph_contract_limits_t *limits,
                        cph_segment_cb cb, void *user);
void cph_segmenter_feed(cph_segmenter_t *g, const char *bytes, size_t len);
/* End of the speech string: emits what is pending (trailing whitespace trimmed). */
void cph_segmenter_finish(cph_segmenter_t *g);

/* Batch form used by the contract validator: cleans + caps `raw` (valid UTF-8) into out (cap >=
 * limits.speech_max_bytes + 1, NUL-terminated). Returns the length; *clipped / *control report repairs.
 * The segmenter state is taken from the cJSON allocator (freed before return); 0 with *oom on failure. */
size_t cph_speech_clean(const char *raw, size_t len, const cph_contract_limits_t *limits, char *out, size_t cap,
                        bool *clipped, bool *control, bool *oom);

#ifdef __cplusplus
}
#endif

#endif
