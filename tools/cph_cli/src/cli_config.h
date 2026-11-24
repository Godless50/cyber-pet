/*
 * cph_cli configuration file (JSON). Keys starting with "_" are comments and ignored; any other unknown
 * key is an error (typos must not silently change behaviour). API keys are NEVER in the file: each
 * provider names an environment variable ("key_env") that holds the key.
 */
#ifndef CPH_CLI_CONFIG_H
#define CPH_CLI_CONFIG_H

#include <stddef.h>

#include "cph_harness.h"
#include "cph_stt.h"
#include "cph_stt_stream.h"
#include "cph_tts.h"
#include "cph_tts_ws.h"

typedef struct {
    cph_provider_t providers[CPH_MAX_PROVIDERS];
    size_t provider_count;
    cph_header_t headers[CPH_MAX_PROVIDERS][CPH_MAX_EXTRA_HEADERS];
    char *extra_body[CPH_MAX_PROVIDERS];
    char *keys[CPH_MAX_PROVIDERS];       /* heap copies of the env values, wiped on free */
    const char *key_env[CPH_MAX_PROVIDERS];
    int key_present[CPH_MAX_PROVIDERS];
    uint32_t total_deadline_ms;
    uint32_t min_attempt_ms;
    uint8_t breaker_threshold;
    uint32_t breaker_cooldown_ms;
    char *persona; /* NULL = default */
    cph_context_t ctx;
    bool has_context; /* false: no "context" section -> the robot state is unknown, motions withheld */
    const char *facts[CPH_MEMORY_FACTS_MAX];
    /* speech (optional sections "stt", "stt_live", "tts") */
    bool has_stt, has_live, has_tts;
    const cph_stt_adapter_t *stt_adapter;
    cph_stt_cfg_t stt;
    uint32_t stt_deadline_ms;
    cph_stt_stream_cfg_t live;
    const cph_tts_adapter_t *tts_adapter;
    cph_tts_cfg_t tts;
    uint32_t tts_deadline_ms;
    char *extra_tts_body;
    char *speech_keys[4]; /* stt, live, tts, tts_ws (heap, wiped) */
    const char *speech_key_env[4];
    bool has_tts_ws;
    cph_tts_ws_cfg_t tts_ws;
    bool tts_ws_preopen;
    void *root; /* cJSON DOM; all config strings point into it */
} cli_config_t;

/* Returns 0 on success, otherwise fills err. Missing keys are allowed here (see key_present). */
int cli_config_load(cli_config_t *c, const char *path, char *err, size_t errcap);
void cli_config_free(cli_config_t *c);

#endif
