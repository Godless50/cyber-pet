#include <stdint.h>

#include "cph_utf8.h"

/* Length of the valid sequence starting at s[i], or 0 if invalid / truncated / NUL. */
static size_t seq_len(const unsigned char *s, size_t i, size_t len)
{
    unsigned char c = s[i];
    size_t n, k;
    uint32_t cp;
    if (c == 0x00u) {
        return 0;
    }
    if (c < 0x80u) {
        return 1;
    }
    if (c >= 0xC2u && c <= 0xDFu) {
        n = 2;
        cp = c & 0x1Fu;
    } else if (c >= 0xE0u && c <= 0xEFu) {
        n = 3;
        cp = c & 0x0Fu;
    } else if (c >= 0xF0u && c <= 0xF4u) {
        n = 4;
        cp = c & 0x07u;
    } else {
        return 0; /* continuation byte, C0/C1 overlong lead, F5..FF */
    }
    if (len - i < n) {
        return 0;
    }
    for (k = 1; k < n; k++) {
        unsigned char cc = s[i + k];
        if ((cc & 0xC0u) != 0x80u) {
            return 0;
        }
        cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
    }
    if ((n == 3 && cp < 0x800u) || (n == 4 && cp < 0x10000u) || cp > 0x10FFFFu ||
        (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return 0;
    }
    return n;
}

bool cph_utf8_valid(const char *s, size_t len, size_t *out_chars)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0, chars = 0;
    if (s == NULL) {
        return len == 0;
    }
    while (i < len) {
        size_t n = seq_len(u, i, len);
        if (n == 0) {
            return false;
        }
        i += n;
        chars++;
    }
    if (out_chars != NULL) {
        *out_chars = chars;
    }
    return true;
}

size_t cph_utf8_clip(const char *s, size_t len, size_t max_bytes, size_t max_chars)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0, chars = 0;
    while (i < len && chars < max_chars) {
        size_t n = seq_len(u, i, len);
        if (n == 0) {
            n = 1; /* defensive: invalid input is clipped bytewise */
        }
        if (i + n > max_bytes) {
            break;
        }
        i += n;
        chars++;
    }
    return i;
}

size_t cph_utf8_clip_pretty(const char *s, size_t len, size_t max_bytes, size_t max_chars)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t cut = cph_utf8_clip(s, len, max_bytes, max_chars);
    size_t i, best_sentence = 0, best_space = 0;
    if (cut < len) {
        for (i = 0; i < cut; i++) {
            if (u[i] == '.' || u[i] == '!' || u[i] == '?') {
                best_sentence = i + 1;
            } else if (u[i] == 0xE2u && i + 2 < cut && u[i + 1] == 0x80u && u[i + 2] == 0xA6u) {
                best_sentence = i + 3; /* U+2026 HORIZONTAL ELLIPSIS */
                i += 2;
            } else if (u[i] == ' ') {
                best_space = i;
            }
        }
        if (best_sentence > 0 && best_sentence * 2 >= cut) {
            cut = best_sentence;
        } else if (best_space > 0 && best_space * 2 >= cut) {
            cut = best_space;
        }
    }
    while (cut > 0 && (u[cut - 1] == ' ' || u[cut - 1] == '\t' || u[cut - 1] == '\n')) {
        cut--;
    }
    return cut;
}

uint32_t cph_utf8_next(const char *s, size_t len, size_t *pos)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t i = *pos, n = seq_len(u, i, len), k;
    uint32_t cp;
    if (n == 0) {
        *pos = i + 1; /* defensive: invalid input advances one byte */
        return 0xFFFDu;
    }
    if (n == 1) {
        *pos = i + 1;
        return u[i];
    }
    cp = u[i] & (n == 2 ? 0x1Fu : (n == 3 ? 0x0Fu : 0x07u));
    for (k = 1; k < n; k++) {
        cp = (cp << 6) | (uint32_t)(u[i + k] & 0x3Fu);
    }
    *pos = i + n;
    return cp;
}

cph_cp_class_t cph_cp_class(uint32_t cp)
{
    if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu) || cp == 0x2028u || cp == 0x2029u) {
        return CPH_CP_SPACE;
    }
    if ((cp >= 0x200Bu && cp <= 0x200Fu) || cp == 0x2060u || cp == 0xFEFFu || cp == 0x00ADu || cp == 0x061Cu ||
        (cp >= 0x202Au && cp <= 0x202Eu) || (cp >= 0x2066u && cp <= 0x2069u)) {
        return CPH_CP_DROP;
    }
    return CPH_CP_KEEP;
}
