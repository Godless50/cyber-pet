#include <string.h>

#include "cJSON.h"
#include "cph_speech_stream.h"
#include "cph_utf8.h"

/* ---- cph_jscan ---- */

void cph_jscan_init(cph_jscan_t *s, cph_bytes_cb emit, void *user)
{
    memset(s, 0, sizeof(*s));
    s->emit = emit;
    s->user = user;
}

static bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int hexv(char c)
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

/* Delivers decoded bytes of the current string (key buffer or speech output). */
static void str_out(cph_jscan_t *s, const char *b, size_t n)
{
    if (s->state == CPH_JS_KEY) {
        if (s->key_len + n < sizeof(s->key)) {
            memcpy(s->key + s->key_len, b, n);
            s->key_len += n;
            s->key[s->key_len] = '\0';
        } else {
            s->key_overflow = true;
        }
    } else if (s->target && s->emit != NULL) {
        s->emit(s->user, b, n);
        s->emitted_bytes += n;
    }
}

static void out_cp(cph_jscan_t *s, uint32_t cp)
{
    char b[4];
    size_t n;
    if (cp < 0x80u) {
        b[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800u) {
        b[0] = (char)(0xC0u | (cp >> 6));
        b[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp < 0x10000u) {
        b[0] = (char)(0xE0u | (cp >> 12));
        b[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else {
        b[0] = (char)(0xF0u | (cp >> 18));
        b[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        b[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    str_out(s, b, n);
}

/* One char of a decoded string (KEY or STR). Returns true when the string closed. */
static bool str_char(cph_jscan_t *s, char c)
{
    if (s->uni_left > 0) {
        int v = hexv(c);
        if (v < 0) {
            s->state = CPH_JS_ERROR;
            return false;
        }
        s->uni = (s->uni << 4) | (uint32_t)v;
        if (--s->uni_left == 0) {
            uint32_t cp = s->uni;
            if (s->expect_low) {
                if (cp < 0xDC00u || cp > 0xDFFFu) {
                    s->state = CPH_JS_ERROR; /* high surrogate without a low one */
                    return false;
                }
                cp = 0x10000u + ((s->hi_surrogate - 0xD800u) << 10) + (cp - 0xDC00u);
                s->expect_low = false;
                s->hi_surrogate = 0;
                out_cp(s, cp);
            } else if (cp >= 0xD800u && cp <= 0xDBFFu) {
                s->hi_surrogate = cp;
                s->expect_low = true;
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                s->state = CPH_JS_ERROR; /* lone low surrogate */
            } else {
                out_cp(s, cp);
            }
        }
        return false;
    }
    if (s->esc) {
        char o;
        s->esc = false;
        if (s->expect_low && c != 'u') {
            s->state = CPH_JS_ERROR;
            return false;
        }
        switch (c) {
        case '"': o = '"'; break;
        case '\\': o = '\\'; break;
        case '/': o = '/'; break;
        case 'b': o = '\b'; break;
        case 'f': o = '\f'; break;
        case 'n': o = '\n'; break;
        case 'r': o = '\r'; break;
        case 't': o = '\t'; break;
        case 'u':
            s->uni_left = 4;
            s->uni = 0;
            return false;
        default: s->state = CPH_JS_ERROR; return false;
        }
        str_out(s, &o, 1);
        return false;
    }
    if (c == '\\') {
        s->esc = true;
        return false;
    }
    if (s->expect_low) {
        s->state = CPH_JS_ERROR;
        return false;
    }
    if (c == '"') {
        return true;
    }
    str_out(s, &c, 1);
    return false;
}

static void begin_value(cph_jscan_t *s, char c)
{
    bool is_speech = !s->key_overflow && strcmp(s->key, "speech_ru") == 0;
    if (c == '"') {
        s->state = CPH_JS_STR;
        s->target = is_speech && !s->speech_seen;
        if (s->target) {
            s->speech_seen = true;
        }
        return;
    }
    if (is_speech && !s->speech_seen) {
        s->speech_seen = true;
        s->speech_not_string = true;
    }
    s->state = CPH_JS_NESTED;
    s->in_str = false;
    s->esc = false;
    if (c == '{' || c == '[') {
        s->depth = 1;
    } else {
        s->depth = 0; /* scalar: ends at ',' / '}' / whitespace */
    }
}

/* The span tracker: the same rules as balanced_object_len / balanced_array_len / cph_json_within_limits
 * of the batch extraction. Returns 1 when the span closed with this char, -1 when it is unbalanced
 * (the batch extraction gives up on the whole text), 0 otherwise. */
static int span_char(cph_jscan_t *s, char c)
{
    if (s->span_in_str) {
        if (s->span_esc) {
            s->span_esc = false;
        } else if (c == '\\') {
            s->span_esc = true;
        } else if (c == '"') {
            s->span_in_str = false;
        }
        return 0;
    }
    if (c == '"') {
        s->span_in_str = true;
    } else if (c == '{' || c == '[') {
        if (++s->span_depth > CPH_JSON_MAX_DEPTH) {
            s->span_complex = true;
        }
        s->span_values++;
    } else if (c == '}' || c == ']') {
        if (--s->span_depth == 0) {
            return s->span_is_object && c != '}' ? -1 : 1;
        }
    } else if (c == ',') {
        s->span_values++;
    }
    if (s->span_values > CPH_JSON_MAX_VALUES) {
        s->span_complex = true;
    }
    return 0;
}

/* back to the prose between top-level values (a rejected candidate never emitted anything) */
static void next_candidate(cph_jscan_t *s)
{
    s->state = CPH_JS_BEFORE;
    s->depth = 0;
    s->in_str = false;
    s->esc = false;
    s->uni_left = 0;
    s->hi_surrogate = 0;
    s->expect_low = false;
    s->key_len = 0;
    s->key[0] = '\0';
    s->key_overflow = false;
    s->target = false;
}

static void scan_char(cph_jscan_t *s, char c);

void cph_jscan_feed(cph_jscan_t *s, const char *text, size_t len)
{
    size_t i;
    for (i = 0; i < len && s->state != CPH_JS_ERROR; i++) {
        char c = text[i];
        int span;
        if (s->state == CPH_JS_DONE) {
            return;
        }
        if (s->state == CPH_JS_BEFORE) {
            if (c == '[' || c == '{') {
                if (c == '{' && s->candidates >= 8u) {
                    s->state = CPH_JS_ERROR; /* the batch extraction considers 8 objects at most */
                    return;
                }
                s->span_depth = 1;
                s->span_values = 2; /* within_limits: 1 + one for the container */
                s->span_in_str = false;
                s->span_esc = false;
                s->span_complex = false;
                s->span_is_object = c == '{';
                if (c == '{') {
                    s->candidates++;
                    s->state = CPH_JS_KEY_OR_END;
                } else {
                    s->state = CPH_JS_SKIP; /* a top-level array is never the reply */
                }
            }
            continue;
        }
        span = span_char(s, c);
        if (span < 0) {
            s->state = CPH_JS_ERROR;
            return;
        }
        if (s->state != CPH_JS_SKIP) {
            scan_char(s, c);
        }
        if (s->speech_seen) {
            continue; /* committed to this candidate */
        }
        if (s->state == CPH_JS_ERROR || s->span_complex || (s->state == CPH_JS_DONE && span == 0)) {
            s->state = CPH_JS_SKIP; /* malformed / too complex: skip the rest of its span */
        }
        if (span > 0) {
            next_candidate(s); /* the span ended: an object without speech_ru or a skipped value */
        }
    }
}

static void scan_char(cph_jscan_t *s, char c)
{
    {
        switch (s->state) {
        case CPH_JS_BEFORE:
        case CPH_JS_SKIP:
            break;
        case CPH_JS_KEY_OR_END:
            if (is_ws(c)) {
                break;
            }
            if (c == '"') {
                s->state = CPH_JS_KEY;
                s->key_len = 0;
                s->key[0] = '\0';
                s->key_overflow = false;
            } else if (c == '}') {
                s->state = CPH_JS_DONE;
            } else {
                s->state = CPH_JS_ERROR;
            }
            break;
        case CPH_JS_KEY:
            if (str_char(s, c)) {
                s->state = CPH_JS_COLON;
            }
            break;
        case CPH_JS_COLON:
            if (c == ':') {
                s->state = CPH_JS_VALUE;
            } else if (!is_ws(c)) {
                s->state = CPH_JS_ERROR;
            }
            break;
        case CPH_JS_VALUE:
            if (!is_ws(c)) {
                begin_value(s, c);
            }
            break;
        case CPH_JS_STR:
            if (str_char(s, c)) {
                if (s->target) {
                    s->speech_done = true;
                }
                s->target = false;
                s->state = CPH_JS_AFTER_VALUE;
            }
            break;
        case CPH_JS_NESTED:
            if (s->in_str) {
                if (s->esc) {
                    s->esc = false;
                } else if (c == '\\') {
                    s->esc = true;
                } else if (c == '"') {
                    s->in_str = false;
                }
                break;
            }
            if (s->depth == 0) { /* scalar */
                if (c == ',') {
                    s->state = CPH_JS_KEY_OR_END;
                } else if (c == '}') {
                    s->state = CPH_JS_DONE;
                } else if (is_ws(c)) {
                    s->state = CPH_JS_AFTER_VALUE;
                }
                break;
            }
            if (c == '"') {
                s->in_str = true;
            } else if (c == '{' || c == '[') {
                s->depth++;
            } else if (c == '}' || c == ']') {
                if (--s->depth == 0) {
                    s->state = CPH_JS_AFTER_VALUE;
                }
            }
            break;
        case CPH_JS_AFTER_VALUE:
            if (c == ',') {
                s->state = CPH_JS_KEY_OR_END;
            } else if (c == '}') {
                s->state = CPH_JS_DONE;
            } else if (!is_ws(c)) {
                s->state = CPH_JS_ERROR;
            }
            break;
        case CPH_JS_DONE:
        case CPH_JS_ERROR:
            return;
        }
    }
}

/* ---- cph_segmenter ---- */

cph_segmenter_cfg_t cph_segmenter_defaults(void)
{
    cph_segmenter_cfg_t c;
    c.min_chars = 20;
    c.max_chars = 140;
    return c;
}

void cph_segmenter_init(cph_segmenter_t *g, const cph_segmenter_cfg_t *cfg, const cph_contract_limits_t *limits,
                        cph_segment_cb cb, void *user)
{
    memset(g, 0, sizeof(*g));
    g->cfg = cfg != NULL ? *cfg : cph_segmenter_defaults();
    if (g->cfg.min_chars == 0) {
        g->cfg.min_chars = 1;
    }
    if (g->cfg.max_chars < g->cfg.min_chars + 10u) {
        g->cfg.max_chars = (uint16_t)(g->cfg.min_chars + 10u);
    }
    g->limits = cph_contract_limits_sanitize(limits != NULL ? *limits : cph_contract_limits_default());
    g->cb = cb;
    g->user = user;
}

static size_t count_chars(const char *s, size_t n)
{
    size_t i, c = 0;
    for (i = 0; i < n; i++) {
        if (((unsigned char)s[i] & 0xC0u) != 0x80u) {
            c++;
        }
    }
    return c;
}

/* Emits buf[0..end) (trailing spaces excluded), keeps buf[end..len). */
static void emit_prefix(cph_segmenter_t *g, size_t end)
{
    size_t seg = end, chars;
    while (seg > 0 && g->buf[seg - 1] == ' ') {
        seg--;
    }
    if (seg == 0 || g->blocked) {
        return;
    }
    chars = count_chars(g->buf, seg);
    if (g->out_bytes + seg > g->limits.speech_max_bytes || g->out_chars + chars > g->limits.speech_max_chars ||
        !cph_utf8_valid(g->buf, seg, NULL)) {
        g->blocked = true; /* the final validator decides what is left */
        return;
    }
    if (g->cb != NULL && !g->cb(g->user, g->buf, seg)) {
        g->blocked = true;
        g->cb_refused = true;
        return;
    }
    g->out_bytes += seg;
    g->out_chars += chars;
    g->buf_chars -= chars;
    g->segments++;
    memmove(g->buf, g->buf + seg, g->len - seg);
    g->len -= seg;
}

/*
 * The speech cap (review M4: ONE definition for the batch validator and the stream). The text is cleaned
 * first; the caps apply to the cleaned text. When the next code point does not fit, the speech ends at the
 * last space of the cleaned text if that keeps at least half of what fits (a word boundary; every
 * segment the stream already emitted ends right before such a space, so this never cuts into emitted
 * text), otherwise at the exact cap (mid-word). Nothing after the cut is used.
 */
static void clip_at_cap(cph_segmenter_t *g, bool boundary_here)
{
    size_t cut = g->len, i;
    size_t cap_abs = g->out_bytes + g->len;
    if (!boundary_here) {
        for (i = g->len; i > 0; i--) {
            if (g->buf[i - 1] == ' ') {
                if ((g->out_bytes + i - 1u) * 2u >= cap_abs) {
                    cut = i - 1u;
                }
                break;
            }
        }
    }
    g->clipped = true;
    emit_prefix(g, cut);
    g->blocked = true;
}

static bool is_closer(const char *b, size_t start, size_t len)
{
    size_t n = len - start;
    if (n == 1) {
        char c = b[start];
        return c == '"' || c == '\'' || c == ')' || c == ']';
    }
    /* » U+00BB = C2 BB, ” U+201D = E2 80 9D, ’ U+2019 = E2 80 99 */
    if (n == 2) {
        return (unsigned char)b[start] == 0xC2u && (unsigned char)b[start + 1] == 0xBBu;
    }
    if (n == 3) {
        return (unsigned char)b[start] == 0xE2u && (unsigned char)b[start + 1] == 0x80u &&
               ((unsigned char)b[start + 2] == 0x9Du || (unsigned char)b[start + 2] == 0x99u);
    }
    return false;
}

static size_t prev_cp_start(const char *b, size_t pos)
{
    if (pos == 0) {
        return 0;
    }
    pos--;
    while (pos > 0 && ((unsigned char)b[pos] & 0xC0u) == 0x80u) {
        pos--;
    }
    return pos;
}

static bool is_term_at(const char *b, size_t start, size_t end, bool *is_dot)
{
    *is_dot = false;
    if (end - start == 1) {
        char c = b[start];
        *is_dot = c == '.';
        return c == '.' || c == '!' || c == '?';
    }
    return end - start == 3 && (unsigned char)b[start] == 0xE2u && (unsigned char)b[start + 1] == 0x80u &&
           (unsigned char)b[start + 2] == 0xA6u;
}

/* Called right after a space was appended at buf[len-1]: is buf[0..len-1) a sentence end? */
static bool sentence_end_before_space(const cph_segmenter_t *g)
{
    size_t end = g->len - 1, s, e, word = 0;
    bool dot, run_has_other = false;
    unsigned dots = 0;
    /* skip closing quotes / brackets */
    e = end;
    while (e > 0) {
        s = prev_cp_start(g->buf, e);
        if (!is_closer(g->buf, s, e)) {
            break;
        }
        e = s;
    }
    /* terminator run */
    if (e == 0) {
        return false;
    }
    s = prev_cp_start(g->buf, e);
    if (!is_term_at(g->buf, s, e, &dot)) {
        return false;
    }
    while (e > 0) {
        s = prev_cp_start(g->buf, e);
        if (!is_term_at(g->buf, s, e, &dot)) {
            break;
        }
        if (dot) {
            dots++;
        } else {
            run_has_other = true;
        }
        e = s;
    }
    if (dots == 1 && !run_has_other) {
        /* single '.': not after a short word (abbreviation) or a word containing '.' (т.е.) */
        size_t w = e;
        while (w > 0) {
            size_t ps = prev_cp_start(g->buf, w);
            if (g->buf[ps] == ' ') {
                break;
            }
            if (g->buf[ps] == '.') {
                return false;
            }
            word++;
            w = ps;
        }
        if (word <= 2) {
            return false;
        }
    }
    return true;
}

static void add_cp(cph_segmenter_t *g, const char *cp, size_t n)
{
    size_t pos = 0;
    uint32_t code = cph_utf8_next(cp, n, &pos);
    cph_cp_class_t cls = cph_cp_class(code);
    bool newline = code == '\n' || code == 0x2028u || code == 0x2029u;
    if (cls == CPH_CP_DROP) {
        g->had_control = true;
        return; /* zero-width / bidi controls vanish (as in the validator) */
    }
    if (!g->started) {
        if (cls == CPH_CP_SPACE || code == ' ') {
            return; /* leading whitespace / control characters vanish (as in the validator) */
        }
        g->started = true;
    }
    if (cls == CPH_CP_SPACE && code != ' ') {
        g->had_control = true;
    }
    {
        size_t add = cls == CPH_CP_SPACE ? 1u : n;
        bool fits = g->out_bytes + g->len + add <= g->limits.speech_max_bytes &&
                    g->out_chars + g->buf_chars + 1u <= g->limits.speech_max_chars && g->len + add <= sizeof(g->buf);
        if (cls == CPH_CP_SPACE) {
            if (!fits) {
                g->space_over = true; /* nothing after it can fit either; trailing spaces are dropped anyway */
                return;
            }
        } else if (g->space_over || !fits) {
            clip_at_cap(g, g->space_over);
            return;
        }
    }
    if (cls == CPH_CP_SPACE) {
        g->buf[g->len++] = ' '; /* same as the final validator */
    } else {
        memcpy(g->buf + g->len, cp, n);
        g->len += n;
    }
    g->buf_chars++;
    if (g->blocked) {
        return;
    }
    if (g->buf[g->len - 1] == ' ') {
        size_t chars = count_chars(g->buf, g->len - 1);
        if (chars >= g->cfg.min_chars && (newline || sentence_end_before_space(g))) {
            emit_prefix(g, g->len - 1);
            return;
        }
    }
    if (count_chars(g->buf, g->len) >= g->cfg.max_chars) {
        size_t i = g->len, last_space = 0;
        while (i > 0) {
            i--;
            if (g->buf[i] == ' ' && i > 0) {
                last_space = i;
                break;
            }
        }
        if (last_space > 0) {
            emit_prefix(g, last_space);
        }
    }
}

static size_t seq_len_of(unsigned char c)
{
    if (c < 0x80u) {
        return 1;
    }
    if (c >= 0xC2u && c <= 0xDFu) {
        return 2;
    }
    if (c >= 0xE0u && c <= 0xEFu) {
        return 3;
    }
    if (c >= 0xF0u && c <= 0xF4u) {
        return 4;
    }
    return 0;
}

void cph_segmenter_feed(cph_segmenter_t *g, const char *bytes, size_t len)
{
    size_t i;
    for (i = 0; i < len && !g->blocked; i++) {
        size_t need;
        g->utf8_pending[g->utf8_len++] = (uint8_t)bytes[i];
        need = seq_len_of(g->utf8_pending[0]);
        if (need == 0 || g->utf8_len > need) {
            g->blocked = true;
            return;
        }
        if (g->utf8_len < need) {
            continue;
        }
        if (!cph_utf8_valid((const char *)g->utf8_pending, need, NULL)) {
            /* invalid sequence, or U+0000 (the final validator sees the string end there) */
            g->blocked = true;
            return;
        }
        add_cp(g, (const char *)g->utf8_pending, need);
        g->utf8_len = 0;
    }
}

void cph_segmenter_finish(cph_segmenter_t *g)
{
    if (g->utf8_len != 0) {
        g->blocked = true;
    }
    emit_prefix(g, g->len);
}

typedef struct {
    char *out;
    size_t cap, len;
} clean_sink_t;

static bool clean_collect(void *user, const char *text, size_t len)
{
    clean_sink_t *k = (clean_sink_t *)user;
    if (k->len + len >= k->cap) {
        return false;
    }
    memcpy(k->out + k->len, text, len);
    k->len += len;
    k->out[k->len] = '\0';
    return true;
}

size_t cph_speech_clean(const char *raw, size_t len, const cph_contract_limits_t *limits, char *out, size_t cap,
                        bool *clipped, bool *control, bool *oom)
{
    cph_segmenter_t *g;
    clean_sink_t k;
    *clipped = false;
    *control = false;
    *oom = false;
    if (cap == 0) {
        return 0;
    }
    out[0] = '\0';
    g = (cph_segmenter_t *)cJSON_malloc(sizeof(*g)); /* ~0.9 KB: kept off the task stack */
    if (g == NULL) {
        *oom = true;
        return 0;
    }
    k.out = out;
    k.cap = cap;
    k.len = 0;
    cph_segmenter_init(g, NULL, limits, clean_collect, &k);
    cph_segmenter_feed(g, raw, len);
    cph_segmenter_finish(g);
    *clipped = g->clipped;
    *control = g->had_control;
    cJSON_free(g);
    return k.len;
}
