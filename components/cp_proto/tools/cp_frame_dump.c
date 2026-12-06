/*
 * cp_frame_dump: reads lines of hex bytes from stdin, feeds each line through a fresh parser and prints
 * "OK <TYPE> <SEQ> <LEN> <PAYLOADHEX>" per valid frame, or "ERR" when a line yields none.
 * Contract: docs/protocol.md section 4. Empty (whitespace-only) lines are ignored. Exit code 0.
 */
#include <stdio.h>

#include "cp_proto.h"

static int hexval(int c)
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

static void print_frame(const cp_frame_t *f)
{
    unsigned i;
    printf("OK %02x %02x %u ", (unsigned)f->type, (unsigned)f->seq, (unsigned)f->len);
    if (f->len == 0) {
        putchar('-');
    }
    for (i = 0; i < f->len; i++) {
        printf("%02x", (unsigned)f->payload[i]);
    }
    putchar('\n');
}

/* Feeds len bytes and drains every frame; returns the number of frames printed. */
static unsigned feed_all(cp_parser_t *p, const uint8_t *data, size_t len)
{
    unsigned n = 0;
    cp_frame_t f;
    size_t used;
    for (;;) {
        bool ok = cp_parser_feed(p, data, len, &used, &f);
        data += used;
        len -= used;
        if (!ok) {
            break;
        }
        print_frame(&f);
        n++;
    }
    return n;
}

static void finish_line(cp_parser_t *p, int *any, unsigned *frames)
{
    if (*any) {
        if (*frames == 0) {
            puts("ERR");
        }
    }
    cp_parser_init(p);
    *any = 0;
    *frames = 0;
}

int main(void)
{
    cp_parser_t p;
    int c;
    int hi = -1;
    int any = 0;
    unsigned frames = 0;

    cp_parser_init(&p);
    while ((c = getchar()) != EOF) {
        int v;
        if (c == '\n') {
            finish_line(&p, &any, &frames);
            hi = -1;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            continue;
        }
        any = 1;
        v = hexval(c);
        if (v < 0) {
            continue;
        }
        if (hi < 0) {
            hi = v;
        } else {
            uint8_t b = (uint8_t)((hi << 4) | v);
            hi = -1;
            frames += feed_all(&p, &b, 1);
        }
    }
    finish_line(&p, &any, &frames);
    return 0;
}
