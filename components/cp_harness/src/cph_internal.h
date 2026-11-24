/* Internal helpers shared by the cp_harness sources. Not part of the public API. */
#ifndef CPH_INTERNAL_H
#define CPH_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "cph_provider.h"

/* Bounded string builder: appends stop (and set overflow) when the capacity is reached. */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} cph_sbuf_t;

void cph_sbuf_init(cph_sbuf_t *b, char *buf, size_t cap);
void cph_sbuf_put(cph_sbuf_t *b, const char *s);
void cph_sbuf_putn(cph_sbuf_t *b, const char *s, size_t n);
void cph_sbuf_putc(cph_sbuf_t *b, char c);
void cph_sbuf_put_uint(cph_sbuf_t *b, uint32_t v);
void cph_sbuf_put_int(cph_sbuf_t *b, int32_t v);
/* Returns the length written, or 0 on overflow (buffer then holds an empty string). */
size_t cph_sbuf_finish(cph_sbuf_t *b);

/* Copies at most cap-1 bytes and NUL-terminates; cuts at a UTF-8 code point boundary. */
void cph_copy_clipped(char *dst, size_t cap, const char *src, size_t src_len);

bool cph_ascii_ieq(const char *a, const char *b);
bool cph_ascii_ieq_n(const char *a, size_t alen, const char *b);

/*
 * Scans JSON text (strings and escapes respected) and checks nesting depth and number of values.
 * Returns false if a limit is exceeded or a string is unterminated.
 */
bool cph_json_within_limits(const char *t, size_t len, unsigned max_depth, unsigned max_values);

/*
 * Finds a JSON object in free text. Tries each '{' (up to 8 candidates) and returns the first balanced
 * object that is within the limits and parses as a JSON object. *wrapped is set when anything other
 * than whitespace surrounds the object. Returns the parsed DOM (caller frees) or NULL;
 * *too_complex is set when at least one candidate failed only on the limits.
 */
cJSON *cph_json_parse_object_in_text(const char *t, size_t len, bool *wrapped, bool *too_complex, bool *sole);

/* Parses a complete JSON document (the provider envelope) within the limits. NULL on failure. */
cJSON *cph_json_parse_limited(const char *t, size_t len, bool *too_complex);

/* Prints compactly into buf (NUL-terminated). Returns length or 0 if it does not fit. */
size_t cph_json_print(const cJSON *item, char *buf, size_t cap);

/* Reads a non-negative integer field (clamped to uint32); returns false if absent / not a number. */
bool cph_json_get_u32(const cJSON *obj, const char *key, uint32_t *out);
const char *cph_json_get_str(const cJSON *obj, const char *key);

/*
 * Replaces every run of >= 6 bytes in s that also occurs in secret by '*' (in place). Keeps provider
 * error messages that echo a (partial) key from leaking it.
 */
void cph_redact_secret(char *s, const char *secret);

/* Fills out->error_type / error_message from a provider error envelope ({"error": {...}} shapes). */
void cph_parse_error_body(const cph_provider_cfg_t *cfg, const char *body, size_t len, cph_parse_result_t *out);

/* HTTP status -> outcome for non-2xx statuses. */
cph_outcome_t cph_classify_http_status(int status);

/* Copies text into out->text (NUL-terminated); returns false if it does not fit. */
bool cph_parse_result_set_text(cph_parse_result_t *out, const char *text, size_t len);
void cph_parse_result_reset(cph_parse_result_t *out);

/* URL = base_url without trailing '/' + path. Returns false if it does not fit. */
bool cph_build_url(char *dst, size_t cap, const char *base, const char *path);

/* Merges members of cfg->extra_body_json into root. Returns false on parse/alloc failure. */
bool cph_merge_extra_body(cJSON *root, const char *extra_json);

/* Adds common headers (Content-Type, extras). Returns false when CPH_MAX_HEADERS is exceeded. */
bool cph_req_add_header(cph_request_t *req, const char *name, const char *value, bool secret);
bool cph_req_add_extra_headers(cph_request_t *req, const cph_provider_cfg_t *cfg);

/*
 * Adds `schema` (a cJSON object owned by the caller) under the constant key "schema" as a reference:
 * no copy, not freed with obj. (cJSON_AddItemReferenceToObject leaks its node when the key copy fails.)
 */
bool cph_add_schema_ref(cJSON *obj, const void *schema);

/* Prints the request DOM into req->body. */
cph_status_t cph_req_print_body(cph_request_t *req, const cJSON *root);

#endif
