/*
 * CyberPet AI Harness - common types. Portable C99, no platform headers, no mutable globals.
 */
#ifndef CPH_TYPES_H
#define CPH_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_MAX_PROVIDERS 4u      /* length of the provider chain */
#define CPH_MAX_HEADERS 16u       /* headers of one HTTP request (built-in + extra) */
#define CPH_MAX_EXTRA_HEADERS 8u  /* static extra headers per provider */
#define CPH_MAX_ATTEMPTS 16u      /* attempts (incl. skipped providers) per ask; also a hard cap */
/* Guard of the configuration structs (review 3 #13): set by their *_defaults() function, which is
 * mandatory; every init / open / validate entry point rejects a config without it (CPH_ERR_ARG /
 * CPH_WS_BAD_ARG), so a struct filled field by field on the stack never reaches the code half-set. */
#define CPH_CFG_MAGIC 0x43464733u

typedef enum {
    CPH_OK = 0,
    CPH_ERR_ARG = 1,      /* NULL pointer or impossible argument */
    CPH_ERR_CONFIG = 2,   /* configuration rejected (see the function's documentation) */
    CPH_ERR_NO_SPACE = 3, /* a caller-provided buffer / workspace is too small */
    CPH_ERR_INPUT = 4,    /* user input rejected (empty, too long, invalid UTF-8, NUL byte) */
    CPH_ERR_JSON = 5      /* JSON construction failed (allocation failure inside cJSON) */
} cph_status_t;

/* One HTTP header. `secret` marks values that must never be printed or logged (the API key). */
typedef struct {
    const char *name;
    const char *value;
    bool secret;
} cph_header_t;

/* Token usage as reported by the provider (all zero and reported == false if absent). */
typedef struct {
    uint32_t input_tokens;
    uint32_t output_tokens;
    uint32_t cache_read_input_tokens;     /* Anthropic cache_read_input_tokens / OpenAI cached_tokens */
    uint32_t cache_creation_input_tokens; /* Anthropic only */
    bool reported;
} cph_usage_t;

/* Time source in milliseconds, monotonic, wrap-around is handled (uint32 arithmetic). */
typedef struct {
    uint32_t (*now_ms)(void *ctx);
    void *ctx;
} cph_clock_t;

const char *cph_status_name(cph_status_t s);

/* Overwrites memory in a way the compiler may not elide (used for key buffers). */
void cph_secure_zero(void *p, size_t n);

#ifdef __cplusplus
}
#endif

#endif
