#include "cph_utf8.h"
#include "test_util.h"

static void test_valid_sequences(void)
{
    size_t chars = 0;
    CHECK(cph_utf8_valid("", 0, &chars));
    CHECK_EQ(chars, 0);
    CHECK(cph_utf8_valid("hello", 5, &chars));
    CHECK_EQ(chars, 5);
    CHECK(cph_utf8_valid("Привет", 12, &chars));
    CHECK_EQ(chars, 6);
    CHECK(cph_utf8_valid("\xE2\x82\xAC", 3, &chars)); /* EUR sign */
    CHECK_EQ(chars, 1);
    CHECK(cph_utf8_valid("\xF0\x9F\x98\x80", 4, &chars)); /* emoji U+1F600 */
    CHECK_EQ(chars, 1);
    CHECK(cph_utf8_valid("\xF4\x8F\xBF\xBF", 4, &chars)); /* U+10FFFF */
    CHECK(cph_utf8_valid("\xEF\xBF\xBF", 3, NULL));       /* U+FFFF */
    CHECK(cph_utf8_valid("\xED\x9F\xBF", 3, NULL));       /* U+D7FF just below surrogates */
}

static void test_invalid_sequences(void)
{
    CHECK(!cph_utf8_valid("\xC0\x80", 2, NULL));             /* overlong NUL */
    CHECK(!cph_utf8_valid("\xC1\xBF", 2, NULL));             /* overlong */
    CHECK(!cph_utf8_valid("\xE0\x80\x80", 3, NULL));         /* overlong 3-byte */
    CHECK(!cph_utf8_valid("\xE0\x9F\xBF", 3, NULL));         /* overlong 3-byte (U+07FF) */
    CHECK(!cph_utf8_valid("\xF0\x8F\xBF\xBF", 4, NULL));     /* overlong 4-byte */
    CHECK(!cph_utf8_valid("\xED\xA0\x80", 3, NULL));         /* U+D800 surrogate */
    CHECK(!cph_utf8_valid("\xED\xBF\xBF", 3, NULL));         /* U+DFFF surrogate */
    CHECK(!cph_utf8_valid("\xF4\x90\x80\x80", 4, NULL));     /* > U+10FFFF */
    CHECK(!cph_utf8_valid("\xF5\x80\x80\x80", 4, NULL));     /* invalid lead */
    CHECK(!cph_utf8_valid("\xFF", 1, NULL));
    CHECK(!cph_utf8_valid("\x80", 1, NULL));                 /* stray continuation */
    CHECK(!cph_utf8_valid("a\xD0", 2, NULL));                /* truncated 2-byte */
    CHECK(!cph_utf8_valid("\xE2\x82", 2, NULL));             /* truncated 3-byte */
    CHECK(!cph_utf8_valid("\xF0\x9F\x98", 3, NULL));         /* truncated emoji */
    CHECK(!cph_utf8_valid("\xD0\x41", 2, NULL));             /* bad continuation */
    CHECK(!cph_utf8_valid("a\0b", 3, NULL));                 /* embedded NUL */
}

/* Clipping at every byte budget never produces an invalid prefix. */
static void test_clip_every_boundary(void)
{
    const char *s = "aПр\xF0\x9F\x98\x80ив€t"; /* mixed 1/2/4/3-byte sequences */
    size_t len = strlen(s), total = 0, b;
    REQUIRE(cph_utf8_valid(s, len, &total));
    for (b = 0; b <= len + 2; b++) {
        size_t cut = cph_utf8_clip(s, len, b, 1000);
        size_t chars;
        CHECK(cut <= b);
        CHECK(cut <= len);
        CHECK(cph_utf8_valid(s, cut, &chars));
    }
    /* exact multi-byte boundary cases */
    CHECK_EQ(cph_utf8_clip(s, len, 2, 100), 1);  /* 'a' + half of 'П' -> just 'a' */
    CHECK_EQ(cph_utf8_clip(s, len, 3, 100), 3);
    CHECK_EQ(cph_utf8_clip(s, len, 7, 100), 5);  /* emoji (4 bytes) does not fit in 2 remaining */
    CHECK_EQ(cph_utf8_clip(s, len, 9, 100), 9);
    /* character limit */
    CHECK_EQ(cph_utf8_clip(s, len, 1000, 0), 0);
    CHECK_EQ(cph_utf8_clip(s, len, 1000, 1), 1);
    CHECK_EQ(cph_utf8_clip(s, len, 1000, 4), 9);
    CHECK_EQ(cph_utf8_clip(s, len, 1000, total), len);
}

static void test_clip_pretty(void)
{
    const char *s = "Привет! Как дела у тебя сегодня";
    size_t len = strlen(s);
    size_t cut = cph_utf8_clip_pretty(s, len, len, 25);
    /* 25 chars reach into "сегодня"; the last sentence end ("!") is too early (< half) -> last space */
    CHECK(cut < len);
    CHECK(cph_utf8_valid(s, cut, NULL));
    CHECK(s[cut - 1] != ' ');
    CHECK(s[cut] == ' ');
    {
        const char *t = "Один. Два три четыре. Пять шесть";
        size_t tl = strlen(t);
        size_t c2 = cph_utf8_clip_pretty(t, tl, tl, 26);
        CHECK_EQ(c2, strlen("Один. Два три четыре."));
    }
    /* nothing to cut -> untouched except trailing spaces */
    CHECK_EQ(cph_utf8_clip_pretty("ok  ", 4, 100, 100), 2);
    /* ellipsis counts as a sentence end */
    {
        const char *e = "Ну\xE2\x80\xA6 потом ещё кое-что";
        size_t el = strlen(e);
        size_t c3 = cph_utf8_clip_pretty(e, el, el, 8);
        CHECK(cph_utf8_valid(e, c3, NULL));
    }
    /* emoji at the boundary is never split */
    {
        const char *em = "ab\xF0\x9F\x98\x80\xF0\x9F\x98\x80";
        size_t c4 = cph_utf8_clip_pretty(em, strlen(em), 7, 100);
        CHECK_EQ(c4, 6);
    }
}

int main(void)
{
    RUN(test_valid_sequences);
    RUN(test_invalid_sequences);
    RUN(test_clip_every_boundary);
    RUN(test_clip_pretty);
    return test_summary("test_utf8");
}
