/*
 * cph_cli configuration file (JSON). Keys starting with "_" are comments and ignored; any other unknown
 * key is an error (typos must not silently change behaviour). API keys are NEVER in the file: each
 * provider names an environment variable ("key_env") that holds the key.
 */
#ifndef CPH_CLI_CONFIG_H
#define CPH_CLI_CONFIG_H

#include <stddef.h>

#include "cph_harness.h"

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
    const char *facts[CPH_MEMORY_FACTS_MAX];
    void *root; /* cJSON DOM; all config strings point into it */
} cli_config_t;

/* Returns 0 on success, otherwise fills err. Missing keys are allowed here (see key_present). */
int cli_config_load(cli_config_t *c, const char *path, char *err, size_t errcap);
void cli_config_free(cli_config_t *c);

#endif
