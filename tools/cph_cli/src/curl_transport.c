#define _POSIX_C_SOURCE 200809L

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

void curl_transport_init(curl_transport_t *t)
{
    memset(t, 0, sizeof(*t));
    t->curl_path = "curl";
    t->tmp_dir = getenv("TMPDIR");
    if (t->tmp_dir == NULL || t->tmp_dir[0] == '\0') {
        t->tmp_dir = "/tmp";
    }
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

/* Appends a double-quoted curl config string; returns 0 if the value contains CR/LF/NUL issues. */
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

static void read_file(const char *path, char *buf, size_t cap, size_t *len, bool *truncated)
{
    FILE *f = fopen(path, "rb");
    size_t n = 0;
    *len = 0;
    *truncated = false;
    buf[0] = '\0';
    if (f == NULL) {
        return;
    }
    n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    *len = n;
    if (fgetc(f) != EOF) {
        *truncated = true;
    }
    fclose(f);
}

/* Last Retry-After in the dumped headers (the final response block). */
static uint32_t retry_after_from(const char *path)
{
    FILE *f = fopen(path, "rb");
    char line[512];
    uint32_t v = 0;
    if (f == NULL) {
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "HTTP/", 5) == 0) {
            v = 0; /* new response block */
        } else if (strncasecmp(line, "retry-after:", 12) == 0) {
            const char *p = line + 12;
            v = cph_parse_retry_after_ms(p, strlen(p));
        }
    }
    fclose(f);
    return v;
}

static cph_transport_err_t curl_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    curl_transport_t *t = (curl_transport_t *)ctx;
    char dir[512], body_path[600], resp_path[600], hdr_path[600], err_path[600];
    char status_txt[16];
    size_t status_len = 0, i;
    cfgbuf_t cfg;
    int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1};
    int fd, wstatus = 0, killed = 0;
    pid_t pid;
    uint32_t t0 = mono_now(NULL);
    uint32_t hard_ms = req->timeout_ms + 2000u;
    char maxtime[32];

    memset(&cfg, 0, sizeof(cfg));
    resp->http_status = 0;
    resp->body_len = 0;
    resp->truncated = false;
    resp->retry_after_ms = 0;
    resp->body[0] = '\0';
    t->last_error[0] = '\0';

    if (snprintf(dir, sizeof(dir), "%s/cph_cli.XXXXXX", t->tmp_dir) >= (int)sizeof(dir) || mkdtemp(dir) == NULL) {
        resp->err = CPH_TR_IO;
        snprintf(t->last_error, sizeof(t->last_error), "mkdtemp failed: %s", strerror(errno));
        return resp->err;
    }
    snprintf(body_path, sizeof(body_path), "%s/body.json", dir);
    snprintf(resp_path, sizeof(resp_path), "%s/resp", dir);
    snprintf(hdr_path, sizeof(hdr_path), "%s/hdr", dir);
    snprintf(err_path, sizeof(err_path), "%s/err", dir);
    fd = open(body_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || !write_all(fd, req->body, req->body_len)) {
        if (fd >= 0) {
            close(fd);
        }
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
    snprintf(maxtime, sizeof(maxtime), "%u.%03u", (unsigned)(req->timeout_ms / 1000u), (unsigned)(req->timeout_ms % 1000u));
    cb_str(&cfg, "\nmax-time = ");
    (void)cb_quoted(&cfg, maxtime);
    cb_str(&cfg, "\noutput = ");
    (void)cb_quoted(&cfg, resp_path);
    cb_str(&cfg, "\ndump-header = ");
    (void)cb_quoted(&cfg, hdr_path);
    cb_str(&cfg, "\nsilent\nshow-error\nwrite-out = \"%{http_code}\"\n");
    if (cfg.oom) {
        resp->err = CPH_TR_NO_MEM;
        goto cleanup;
    }

    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    pid = fork();
    if (pid < 0) {
        resp->err = CPH_TR_IO;
        goto cleanup;
    }
    if (pid == 0) {
        int efd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        if (efd >= 0) {
            dup2(efd, STDERR_FILENO);
            close(efd);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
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
    {
        /* curl reads the whole config before starting; a write error means curl died early */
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

    for (;;) {
        struct pollfd pfd;
        uint32_t el = mono_now(NULL) - t0;
        int pr;
        if (el >= hard_ms) {
            kill(pid, SIGKILL);
            killed = 1;
            break;
        }
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, (int)(hard_ms - el));
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr <= 0) {
            continue; /* timeout handled at the top */
        }
        {
            char tmp[64];
            ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
            if (n <= 0) {
                break;
            }
            if (status_len + (size_t)n < sizeof(status_txt)) {
                memcpy(status_txt + status_len, tmp, (size_t)n);
                status_len += (size_t)n;
            }
        }
    }
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
    }
    status_txt[status_len] = '\0';
    resp->elapsed_ms = mono_now(NULL) - t0;
    if (killed) {
        resp->err = CPH_TR_TIMEOUT;
    } else if (!WIFEXITED(wstatus)) {
        resp->err = CPH_TR_IO;
    } else if (WEXITSTATUS(wstatus) == 127) {
        resp->err = CPH_TR_IO;
        snprintf(t->last_error, sizeof(t->last_error), "cannot run %s", t->curl_path);
    } else {
        resp->err = map_exit(WEXITSTATUS(wstatus));
    }
    if (resp->err == CPH_TR_OK) {
        resp->http_status = atoi(status_txt);
        read_file(resp_path, resp->body, resp->body_cap, &resp->body_len, &resp->truncated);
        resp->retry_after_ms = retry_after_from(hdr_path);
    } else {
        bool tr;
        size_t el;
        if (t->last_error[0] == '\0') {
            read_file(err_path, t->last_error, sizeof(t->last_error), &el, &tr);
            while (el > 0 && (t->last_error[el - 1] == '\n' || t->last_error[el - 1] == '\r')) {
                t->last_error[--el] = '\0';
            }
        }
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
    unlink(body_path);
    unlink(resp_path);
    unlink(hdr_path);
    unlink(err_path);
    rmdir(dir);
    return resp->err;
}

cph_transport_t curl_transport_iface(curl_transport_t *t)
{
    cph_transport_t tr;
    tr.post = curl_post;
    tr.ctx = t;
    return tr;
}
