/*
 * Strict UTF-8 helpers (RFC 3629): rejects overlong forms, surrogates (U+D800..U+DFFF), code points
 * above U+10FFFF, stray continuation bytes and truncated sequences. NUL bytes are reported separately.
 */
#ifndef CPH_UTF8_H
#define CPH_UTF8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Returns true if s[0..len) is valid UTF-8 and contains no NUL byte. *out_chars (optional) receives the
 * number of code points when valid.
 */
bool cph_utf8_valid(const char *s, size_t len, size_t *out_chars);

/*
 * Length in bytes of the longest prefix of a VALID UTF-8 string that holds at most max_bytes bytes and
 * at most max_chars code points and ends on a code point boundary. Never cuts a code point.
 */
size_t cph_utf8_clip(const char *s, size_t len, size_t max_bytes, size_t max_chars);

/*
 * Like cph_utf8_clip, but if the string had to be cut, prefers to end after the last sentence
 * terminator ('.', '!', '?', U+2026) or, failing that, before the last space, provided that keeps at
 * least half of the clipped length. Trailing spaces are removed from the result.
 */
size_t cph_utf8_clip_pretty(const char *s, size_t len, size_t max_bytes, size_t max_chars);

/* Decodes the code point at s[*pos] of a VALID UTF-8 string and advances *pos. */
uint32_t cph_utf8_next(const char *s, size_t len, size_t *pos);

/*
 * Classification of code points in text that is spoken or shown to the model:
 *   CPH_CP_KEEP  - normal character;
 *   CPH_CP_SPACE - becomes a space: C0 controls, DEL, C1 controls (U+0080..U+009F), U+2028, U+2029;
 *   CPH_CP_DROP  - removed: zero-width (U+200B..U+200D, U+2060, U+FEFF, U+00AD) and bidi controls
 *                  (U+061C, U+200E, U+200F, U+202A..U+202E, U+2066..U+2069).
 */
typedef enum { CPH_CP_KEEP = 0, CPH_CP_SPACE = 1, CPH_CP_DROP = 2 } cph_cp_class_t;
cph_cp_class_t cph_cp_class(uint32_t cp);

#ifdef __cplusplus
}
#endif

#endif
