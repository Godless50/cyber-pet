/*
 * Strict UTF-8 helpers (RFC 3629): rejects overlong forms, surrogates (U+D800..U+DFFF), code points
 * above U+10FFFF, stray continuation bytes and truncated sequences. NUL bytes are reported separately.
 */
#ifndef CPH_UTF8_H
#define CPH_UTF8_H

#include <stdbool.h>
#include <stddef.h>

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

#ifdef __cplusplus
}
#endif

#endif
