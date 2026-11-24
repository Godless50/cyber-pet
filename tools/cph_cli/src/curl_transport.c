#if defined(__linux__)
#define _GNU_SOURCE /* pipe2 */
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "curl_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Calls in flight (the streaming turn nests a TTS call inside the LLM call's on_chunk, so up to
 * CT_MAX_ACTIVE at once). On SIGINT / SIGTERM the handler kills the curl children, removes their temp
 * files and directories (the body file holds the user's text / audio) and re-raises the signal with the
 * default action. Only async-signal-safe calls (kill, unlink, rmdir, signal, raise) are used.
 */
#define CT_MAX_ACTIVE 4
typedef struct {
    volatile sig_atomic_t used;
    volatile pid_t pid;
    char dir[512], body[600], err[600];
} active_call_t;
static active_call_t g_active[CT_MAX_ACTIVE];
static int g_handlers_installed;

static void on_fatal_signal(int sig)
{
    int i;
    for (i = 0; i < CT_MAX_ACTIVE; i++) {
        if (g_active[i].used) {
            if (g_active[i].pid > 0) {
                kill(g_active[i].pid, SIGKILL);
            }
            unlink(g_active[i].body);
            unlink(g_active[i].err);
            rmdir(g_active[i].dir);
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_handlers(void)
{
    struct sigaction sa;
    if (g_handlers_installed) {
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    g_handlers_installed = 1;
}

/* Registers a call; the paths are filled before the slot is marked used. NULL if all slots are busy. */
static active_call_t *active_begin(const char *dir, const char *body, const char *err)
{
    int i;
    for (i = 0; i < CT_MAX_ACTIVE; i++) {
        if (!g_active[i].used) {
            g_active[i].pid = 0;
            snprintf(g_active[i].dir, sizeof(g_active[i].dir), "%s", dir);
            snprintf(g_active[i].body, sizeof(g_active[i].body), "%s", body);
            snprintf(g_active[i].err, sizeof(g_active[i].err), "%s", err);
            g_active[i].used = 1;
            return &g_active[i];
        }
    }
    return NULL;
}

static void active_end(active_call_t *a)
{
    if (a != NULL) {
        a->used = 0;
        a->pid = 0;
    }
}

void curl_transport_init(curl_transport_t *t)
{
    memset(t, 0, sizeof(*t));
    t->curl_path = "curl";
    t->tmp_dir = getenv("TMPDIR");
    if (t->tmp_dir == NULL || t->tmp_dir[0] == '\0') {
        t->tmp_dir = "/tmp";
    }
    install_handlers();
}

static uint32_t mono_now(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* review 3 #12: every descriptor of this process is close-on-exec, so a curl child (and the children of
 * nested calls) never inherits the pipes of another call or the TLS sockets */
static int cloexec_pipe(int p[2])
{
#if defined(__linux__)
    return pipe2(p, O_CLOEXEC);
#else
    if (pipe(p) != 0) {
        return -1;
    }
    if (fcntl(p[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(p[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(p[0]);
        close(p[1]);
        p[0] = p[1] = -1;
        return -1;
    }
    return 0;
#endif
}

/* in the child, before exec: nothing above fd 3 survives (async-signal-safe: close only) */
static void close_from(int lowfd)
{
    long max = sysconf(_SC_OPEN_MAX);
    int fd;
    if (max < 0 || max > (1L << 20)) {
        max = 1L << 20;
    }
    for (fd = lowfd; fd < (int)max; fd++) {
        (void)close(fd);
    }
}

cph_clock_t monotonic_clock(void)
{
    cph_clock_t c;
    c.now_ms = mono_now;
    c.ctx = NULL;
    return c;
}

/* Growable buffer for the curl config text (wiped before free). */
typedef struct {
    char *p;
    size_t len, cap;
    int oom;
} cfgbuf_t;

static void cb_put(cfgbuf_t *b, const char *s, size_t n)
{
    if (b->oom) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = (b->cap == 0 ? 1024 : b->cap * 2);
        char *np;
        while (ncap < b->len + n + 1) {
            ncap *= 2;
        }
        np = (char *)malloc(ncap);
        if (np == NULL) {
            b->oom = 1;
            return;
        }
        if (b->p != NULL) {
            memcpy(np, b->p, b->len);
            memset(b->p, 0, b->cap);
            free(b->p);
        }
        b->p = np;
        b->cap = ncap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void cb_str(cfgbuf_t *b, const char *s)
{
    cb_put(b, s, strlen(s));
}

/* Appends a double-quoted curl config string; returns 0 if the value contains CR/LF. */
static int cb_quoted(cfgbuf_t *b, const char *s)
{
    cb_put(b, "\"", 1);
    for (; *s != '\0'; s++) {
        if (*s == '\r' || *s == '\n') {
            return 0;
        }
        if (*s == '"' || *s == '\\') {
            cb_put(b, "\\", 1);
        }
        cb_put(b, s, 1);
    }
    cb_put(b, "\"", 1);
    return 1;
}

static void cb_free(cfgbuf_t *b)
{
    if (b->p != NULL) {
        volatile char *v = b->p;
        size_t i;
        for (i = 0; i < b->cap; i++) {
            v[i] = 0;
        }
        free(b->p);
    }
    memset(b, 0, sizeof(*b));
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

static cph_transport_err_t map_exit(int code)
{
    switch (code) {
    case 0: return CPH_TR_OK;
    case 28: return CPH_TR_TIMEOUT;
    case 5: /* could not resolve proxy */
    case 6: /* could not resolve host */
    case 7: /* failed to connect */
        return CPH_TR_CONNECT;
    case 35: case 51: case 53: case 54: case 58: case 59: case 60: case 64: case 66: case 77: case 80:
    case 82: case 83: case 90: case 91:
        return CPH_TR_TLS;
    case 1: case 2: case 3: /* unsupported protocol, init failed, malformed URL */
        return CPH_TR_BAD_ARG;
    case 27: return CPH_TR_NO_MEM;
    default: return CPH_TR_IO;
    }
}

static void read_small_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    buf[0] = '\0';
    if (f == NULL) {
        return;
    }
    n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
    fclose(f);
}

/*
 * Response parser. Headers and body come on SEPARATE pipes (review L6): curl's dump-header goes to fd 3,
 * the decoded body to stdout, so chunked trailers (also written to dump-header) can never land in the
 * body. 1xx blocks are skipped; the first final status block gives the status and Retry-After; anything
 * on the header pipe after it (trailers) is ignored. cb_ms: time spent in on_chunk (not network time).
 */
typedef struct {
    char hdr[16384];
    size_t hlen;
    bool in_body;   /* the final header block was parsed */
    cph_http_response_t *resp;
    bool aborted;
    uint32_t cb_ms;
} outparse_t;

static void parse_header_block(outparse_t *o, size_t block_len)
{
    char *line = o->hdr, *end = o->hdr + block_len;
    int status = 0;
    if (strncmp(line, "HTTP/", 5) == 0) {
        char *sp = strchr(line, ' ');
        if (sp != NULL && sp < end) {
            status = atoi(sp + 1);
        }
    }
    o->resp->http_status = status;
    while (line < end) {
        char *eol = strstr(line, "\r\n");
        if (eol == NULL || eol >= end) {
            break;
        }
        if (strncasecmp(line, "retry-after:", 12) == 0) {
            o->resp->retry_after_ms = cph_parse_retry_after_ms(line + 12, (size_t)(eol - line - 12));
        }
        line = eol + 2;
    }
}

static void body_bytes(outparse_t *o, const char *d, size_t n)
{
    cph_http_response_t *r = o->resp;
    if (n == 0 || o->aborted) {
        return;
    }
    if (r->on_chunk != NULL && r->http_status >= 200 && r->http_status <= 299) {
        uint32_t c0 = mono_now(NULL);
        bool go = r->on_chunk(r->chunk_user, d, n);
        o->cb_ms += mono_now(NULL) - c0;
        if (!go) {
            o->aborted = true;
            return;
        }
        r->body_len += n;
        return;
    }
    {
        size_t room = r->body_cap - 1 - r->body_len, m = n < room ? n : room;
        if (m < n) {
            r->truncated = true;
        }
        memcpy(r->body + r->body_len, d, m);
        r->body_len += m;
        r->body[r->body_len] = '\0';
    }
}

static void hdr_feed(outparse_t *o, const char *d, size_t n)
{
    while (n > 0 && !o->in_body) {
        char *term;
        size_t take = n < sizeof(o->hdr) - 1 - o->hlen ? n : sizeof(o->hdr) - 1 - o->hlen;
        if (take == 0) { /* absurd header size: stop parsing headers, the status stays as parsed */
            o->in_body = true;
            break;
        }
        memcpy(o->hdr + o->hlen, d, take);
        o->hlen += take;
        o->hdr[o->hlen] = '\0';
        d += take;
        n -= take;
        term = strstr(o->hdr, "\r\n\r\n");
        if (term != NULL) {
            size_t block = (size_t)(term - o->hdr) + 4;
            size_t rest = o->hlen - block;
            parse_header_block(o, block);
            if (o->resp->http_status >= 100 && o->resp->http_status < 200) {
                memmove(o->hdr, o->hdr + block, rest);
                o->hlen = rest;
                o->hdr[o->hlen] = '\0';
                continue;
            }
            o->in_body = true; /* anything after the final block (trailers) is ignored */
            o->hlen = 0;
        }
    }
}

static cph_transport_err_t curl_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    curl_transport_t *t = (curl_transport_t *)ctx;
    char dir[512], body_path[600], err_path[600];
    size_t i;
    cfgbuf_t cfg;
    int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1}, hdr_pipe[2] = {-1, -1};
    sigset_t fatal_set, old_mask;
    int fd, wstatus = 0, killed = 0;
    pid_t pid;
    uint32_t t0 = mono_now(NULL);
    uint32_t hard_ms = req->timeout_ms; /* network time (callback time excluded); curl max-time is a backstop */
    char maxtime[32];
    uint32_t last_data, last_idle = 0;
    active_call_t *act = NULL;
    /* per call (not static): the streaming turn runs a TTS call inside the LLM call's on_chunk */
    outparse_t *opp = (outparse_t *)calloc(1, sizeof(outparse_t));

    memset(&cfg, 0, sizeof(cfg));
    sigemptyset(&fatal_set);
    sigaddset(&fatal_set, SIGINT);
    sigaddset(&fatal_set, SIGTERM);
    sigaddset(&fatal_set, SIGHUP);
    sigemptyset(&old_mask);
    resp->http_status = 0;
    resp->body_len = 0;
    resp->truncated = false;
    resp->retry_after_ms = 0;
    resp->body[0] = '\0';
    t->last_error[0] = '\0';
    if (opp == NULL) {
        resp->err = CPH_TR_NO_MEM;
        return resp->err;
    }
    opp->resp = resp;

    if (snprintf(dir, sizeof(dir), "%s/cph_cli.XXXXXX", t->tmp_dir) >= (int)sizeof(dir) || mkdtemp(dir) == NULL) {
        resp->err = CPH_TR_IO;
        snprintf(t->last_error, sizeof(t->last_error), "mkdtemp failed: %s", strerror(errno));
        free(opp);
        return resp->err;
    }
    snprintf(body_path, sizeof(body_path), "%s/body", dir);
    snprintf(err_path, sizeof(err_path), "%s/err", dir);
    act = active_begin(dir, body_path, err_path);
    if (act == NULL) {
        resp->err = CPH_TR_NO_MEM; /* more nested calls than CT_MAX_ACTIVE */
        rmdir(dir);
        free(opp);
        return resp->err;
    }
    fd = open(body_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    if (req->body_read != NULL) {
        size_t got = 0;
        char tmp[8192];
        while (got < req->body_len) {
            size_t want = req->body_len - got < sizeof(tmp) ? req->body_len - got : sizeof(tmp);
            size_t n = req->body_read(req->body_user, tmp, want);
            if (n == 0 || n > want || !write_all(fd, tmp, n)) {
                close(fd);
                resp->err = CPH_TR_IO;
                goto cleanup;
            }
            got += n;
        }
    } else if (!write_all(fd, req->body, req->body_len)) {
        close(fd);
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    close(fd);

    /* curl config on stdin: the only place the key goes */
    cb_str(&cfg, "url = ");
    if (!cb_quoted(&cfg, req->url)) {
        resp->err = CPH_TR_BAD_ARG;
        goto cleanup;
    }
    cb_str(&cfg, strncmp(req->url, "https://", 8) == 0 ? "\nproto = \"=https\"\n" : "\nproto = \"=http\"\n");
    cb_str(&cfg, "data-binary = ");
    {
        char at[620];
        snprintf(at, sizeof(at), "@%s", body_path);
        (void)cb_quoted(&cfg, at);
    }
    cb_str(&cfg, "\nheader = \"Expect:\"");
    for (i = 0; i < req->header_count; i++) {
        char *h;
        size_t hl = strlen(req->headers[i].name) + strlen(req->headers[i].value) + 3;
        int ok;
        h = (char *)malloc(hl);
        if (h == NULL) {
            resp->err = CPH_TR_NO_MEM;
            goto cleanup;
        }
        snprintf(h, hl, "%s: %s", req->headers[i].name, req->headers[i].value);
        cb_str(&cfg, "\nheader = ");
        ok = cb_quoted(&cfg, h);
        memset(h, 0, hl);
        free(h);
        if (!ok) {
            resp->err = CPH_TR_BAD_ARG;
            goto cleanup;
        }
    }
    /* the network deadline is enforced here (time spent in on_chunk excluded, review H1); curl's own
     * max-time is only a backstop 10 minutes later, since curl's clock also runs while we are busy in a
     * callback and do not read its output */
    snprintf(maxtime, sizeof(maxtime), "%u.%03u", (unsigned)(req->timeout_ms / 1000u + 600u), (unsigned)(req->timeout_ms % 1000u));
    cb_str(&cfg, "\nconnect-timeout = ");
    {
        char ct[32];
        snprintf(ct, sizeof(ct), "%u.%03u", (unsigned)(req->timeout_ms / 1000u), (unsigned)(req->timeout_ms % 1000u));
        (void)cb_quoted(&cfg, ct);
    }
    cb_str(&cfg, "\nmax-time = ");
    (void)cb_quoted(&cfg, maxtime);
    /* body on stdout, headers on fd 3 (never mixed); no buffering so audio / SSE streams through */
    cb_str(&cfg, "\noutput = \"-\"\ndump-header = \"/dev/fd/3\"\nsuppress-connect-headers\nno-buffer\nsilent\nshow-error\n");
    if (cfg.oom) {
        resp->err = CPH_TR_NO_MEM;
        goto cleanup;
    }

    if (cloexec_pipe(in_pipe) != 0 || cloexec_pipe(out_pipe) != 0 || cloexec_pipe(hdr_pipe) != 0) {
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    /* signals blocked while the pid is being recorded (and below while it is reaped and cleared): the
     * handler never kills a pid that was already reaped and possibly reused (review L6) */
    sigprocmask(SIG_BLOCK, &fatal_set, &old_mask);
    pid = fork();
    if (pid < 0) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    if (pid > 0) {
        act->pid = pid;
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
    }
    if (pid == 0) {
        int efd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        if (efd >= 0) {
            dup2(efd, STDERR_FILENO);
            close(efd);
        }
        {
            /* fd 3 = header pipe; moved out of the way first so closing the other pipe ends (any of which
             * may itself be fd 3) cannot close it */
            int hfd = fcntl(hdr_pipe[1], F_DUPFD_CLOEXEC, 10);
            close(hdr_pipe[0]);
            close(hdr_pipe[1]);
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
            if (hfd < 0 || dup2(hfd, 3) != 3) {
                _exit(126);
            }
            close(hfd);
            close_from(4); /* other calls' pipes, sockets, files: never inherited (dup2 cleared CLOEXEC on 0..3) */
        }
        {
            char *const argv[] = {(char *)t->curl_path, (char *)"-q", (char *)"-K", (char *)"-", NULL};
            execvp(t->curl_path, argv);
        }
        _exit(127);
    }
    close(in_pipe[0]);
    in_pipe[0] = -1;
    close(out_pipe[1]);
    out_pipe[1] = -1;
    close(hdr_pipe[1]);
    hdr_pipe[1] = -1;
    {
        struct sigaction sa, old;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigaction(SIGPIPE, &sa, &old);
        (void)write_all(in_pipe[1], cfg.p, cfg.len);
        sigaction(SIGPIPE, &old, NULL);
    }
    close(in_pipe[1]);
    in_pipe[1] = -1;
    cb_free(&cfg);

    last_data = mono_now(NULL);
    for (;;) {
        struct pollfd pfd[2];
        uint32_t now = mono_now(NULL), el = now - t0 - opp->cb_ms, wait;
        int pr, nf = 0;
        if (el >= hard_ms || (req->abs_deadline_at != 0 && (int32_t)(req->abs_deadline_at - now) <= 0)) {
            kill(pid, SIGKILL); /* network deadline, or the caller's absolute cap (callback time included) */
            killed = 1;
            break;
        }
        wait = hard_ms - el;
        if (req->abs_deadline_at != 0 && (uint32_t)(req->abs_deadline_at - now) < wait) {
            wait = req->abs_deadline_at - now;
        }
        if (req->stall_timeout_ms != 0) {
            /* stall: no byte from curl for this long while WAITING (callback time excluded) */
            uint32_t idle = now - last_data;
            if (idle >= req->stall_timeout_ms) {
                kill(pid, SIGKILL);
                killed = 1;
                break;
            }
            if (req->stall_timeout_ms - idle < wait) {
                wait = req->stall_timeout_ms - idle;
            }
        }
        if (hdr_pipe[0] >= 0) {
            pfd[nf].fd = hdr_pipe[0];
            pfd[nf].events = POLLIN;
            pfd[nf].revents = 0;
            nf++;
        }
        /* the body is consumed only once the final status is known (curl writes the headers first) */
        if (out_pipe[0] >= 0 && (opp->in_body || hdr_pipe[0] < 0)) {
            pfd[nf].fd = out_pipe[0];
            pfd[nf].events = POLLIN;
            pfd[nf].revents = 0;
            nf++;
        }
        if (nf == 0) {
            break;
        }
        if (resp->on_idle != NULL && opp->in_body && resp->http_status >= 200 && resp->http_status <= 299 &&
            now - last_idle >= 50u) {
            /* at least every 50 ms, also while bytes keep coming (drains the TTS socket) */
            uint32_t c0 = mono_now(NULL), spent;
            resp->on_idle(resp->chunk_user);
            spent = mono_now(NULL) - c0;
            opp->cb_ms += spent;
            last_data += spent;
            last_idle = mono_now(NULL);
        }
        if (resp->on_idle != NULL && opp->in_body && resp->http_status >= 200 && resp->http_status <= 299 &&
            wait > 50u) {
            wait = 50u; /* an idle hook wants control at least every 50 ms while the stream is quiet */
        }
        pr = poll(pfd, (nfds_t)nf, (int)wait);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr <= 0) {
            continue;
        }
        for (i = 0; i < (size_t)nf; i++) {
            char tmp[4096];
            ssize_t n;
            if (pfd[i].revents == 0) {
                continue;
            }
            n = read(pfd[i].fd, tmp, sizeof(tmp));
            if (n <= 0) {
                if (pfd[i].fd == hdr_pipe[0]) {
                    close(hdr_pipe[0]);
                    hdr_pipe[0] = -1;
                } else {
                    close(out_pipe[0]);
                    out_pipe[0] = -1;
                }
                continue;
            }
            last_data = mono_now(NULL);
            if (pfd[i].fd == hdr_pipe[0]) {
                hdr_feed(opp, tmp, (size_t)n);
            } else {
                uint32_t before = opp->cb_ms;
                body_bytes(opp, tmp, (size_t)n);
                last_data += opp->cb_ms - before; /* the stall clock does not run during the callback */
            }
        }
        if (opp->aborted) {
            kill(pid, SIGKILL);
            break;
        }
    }
    sigprocmask(SIG_BLOCK, &fatal_set, &old_mask);
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
    }
    act->pid = 0;
    sigprocmask(SIG_SETMASK, &old_mask, NULL);
    resp->elapsed_ms = mono_now(NULL) - t0;
    if (opp->aborted) {
        resp->err = CPH_TR_ABORTED;
    } else if (killed) {
        resp->err = CPH_TR_TIMEOUT;
    } else if (!WIFEXITED(wstatus)) {
        resp->err = CPH_TR_IO;
    } else if (WEXITSTATUS(wstatus) == 127) {
        resp->err = CPH_TR_IO;
        snprintf(t->last_error, sizeof(t->last_error), "cannot run %s", t->curl_path);
    } else {
        resp->err = map_exit(WEXITSTATUS(wstatus));
    }
    if (resp->err == CPH_TR_OK && !opp->in_body && opp->hlen > 0) {
        /* headers without the blank line (should not happen): parse what we have */
        parse_header_block(opp, opp->hlen);
    }
    if (resp->err != CPH_TR_OK && t->last_error[0] == '\0') {
        read_small_file(err_path, t->last_error, sizeof(t->last_error));
    }

cleanup:
    cb_free(&cfg);
    if (in_pipe[0] >= 0) {
        close(in_pipe[0]);
    }
    if (in_pipe[1] >= 0) {
        close(in_pipe[1]);
    }
    if (out_pipe[0] >= 0) {
        close(out_pipe[0]);
    }
    if (out_pipe[1] >= 0) {
        close(out_pipe[1]);
    }
    if (hdr_pipe[0] >= 0) {
        close(hdr_pipe[0]);
    }
    if (hdr_pipe[1] >= 0) {
        close(hdr_pipe[1]);
    }
    unlink(body_path);
    unlink(err_path);
    rmdir(dir);
    active_end(act);
    free(opp);
    return resp->err;
}

cph_transport_t curl_transport_iface(curl_transport_t *t)
{
    cph_transport_t tr;
    tr.post = curl_post;
    tr.ctx = t;
    return tr;
}
