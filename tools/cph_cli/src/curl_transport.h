/*
 * cph_transport_t implemented by running the system `curl` binary (POSIX: fork/execvp, no shell).
 *
 * Secrets: the URL, headers (incl. the API key) and options are written to curl's stdin as a config
 * file (`curl -q -K -`), so the key never appears in argv (visible in `ps`) or on disk. The request
 * body goes through a 0600 file inside a fresh 0700 temp directory (mkdtemp), as does the response;
 * the directory is removed after every call and the in-memory config buffer is wiped.
 * `-q` makes curl ignore ~/.curlrc; redirects are not followed (no --location); only the URL's own
 * protocol is allowed (--proto). Timeout: curl --max-time plus a SIGKILL backstop 2 s later;
 * req->stall_timeout_ms: no byte from curl for that long -> SIGKILL, CPH_TR_TIMEOUT. Streamed bodies
 * arrive unbuffered (`no-buffer`). Re-entrant (per-call state on the heap): a TTS call may run inside the
 * LLM call's on_chunk. SIGINT / SIGTERM / SIGHUP: the curl children are killed and the temp files and
 * directories of all calls in flight are removed before the process ends.
 */
#ifndef CPH_CURL_TRANSPORT_H
#define CPH_CURL_TRANSPORT_H

#include "cph_transport.h"

typedef struct {
    const char *curl_path; /* default "curl" (looked up in PATH) */
    const char *tmp_dir;   /* default $TMPDIR or /tmp */
    char last_error[256];  /* curl's stderr of the last failed call (never contains headers) */
} curl_transport_t;

void curl_transport_init(curl_transport_t *t);
cph_transport_t curl_transport_iface(curl_transport_t *t);
cph_clock_t monotonic_clock(void);

#endif
