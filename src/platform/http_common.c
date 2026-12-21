/* http_common.c: the HTTPS client core (DENG-943, PFL-R89). Platform-neutral: request checks and
 * copies, the worker threads, retries with backoff, cancellation and the completion queue that
 * de_http_poll() drains. One attempt is performed by the backend (http_apple.m, http_win32.c,
 * http_stub.c, or a test fake).
 *
 * Locking: one mutex per client guards the queues, every job's `cancelled` and `native`, and the
 * jitter state. A worker holds no lock while the backend performs an attempt. Response data is
 * written only by the worker that runs the job, and read by de_http_poll() after the job moved to
 * the done queue under the lock. */
#include "platform/http_internal.h"

#include "dengine/de_platform.h"

#include <string.h>

#define DE__HTTP_DEFAULT_WORKERS 4u
#define DE__HTTP_DEFAULT_TIMEOUT_MS 30000u
#define DE__HTTP_DEFAULT_CONNECT_MS 10000u
#define DE__HTTP_DEFAULT_ATTEMPTS 3u
#define DE__HTTP_DEFAULT_RETRY_BASE_MS 250u
#define DE__HTTP_DEFAULT_RETRY_MAX_MS 8000u
#define DE__HTTP_DEFAULT_MAX_BYTES (16u * 1024u * 1024u)
#define DE__HTTP_MAX_TIMEOUT_MS (10u * 60u * 1000u)
#define DE__HTTP_MAX_RETRY_MS (5u * 60u * 1000u)
#define DE__HTTP_MAX_UA 256u

typedef enum de__http_state {
    DE__HTTP_QUEUED = 0,
    DE__HTTP_RUNNING,
    DE__HTTP_DONE
} de__http_state;

struct de__http_job {
    de__http_job *next; /* in the pending or done queue */
    de__http_job *prev_active;
    de__http_job *next_active;
    de_http_client *client;
    u64 id;
    de__http_state state;
    bool retry_ok;
    u32 max_attempts;
    de_http_done_fn done;
    void *user;

    /* one block: the copied request (url, header array, header strings, body) */
    void *req_block;
    size_t req_block_size;
    de__http_job_req req;

    /* guarded by the client lock */
    bool cancelled;
    void *native;

    /* result, written by the worker */
    de_http_error error;
    u16 status;
    u32 attempts;
    u8 *body;
    size_t body_len;
    size_t body_cap;
    char *hdr_text; /* name\0value\0 … */
    size_t hdr_len;
    size_t hdr_cap;
    u32 hdr_count;
    u32 max_bytes;
};

struct de_http_client {
    de_allocator alloc;
    de__http_backend be;
    de_mutex mu;
    de_cond cv;
    de_thread *workers[DE_HTTP_MAX_WORKERS];
    u32 worker_count;
    bool shutdown;
    u64 next_id;
    u64 rng;
    u32 outstanding; /* sent and not yet reported */

    de__http_job *queue_head; /* pending, FIFO */
    de__http_job *queue_tail;
    de__http_job *active; /* running or waiting to retry */
    de__http_job *done_head;
    de__http_job *done_tail;

    char user_agent[DE__HTTP_MAX_UA];
    u32 timeout_ms;
    u32 connect_timeout_ms;
    u32 max_attempts;
    u32 retry_base_ms;
    u32 retry_max_ms;
    u32 max_bytes;
    bool allow_loopback_http;
};

/* ---- names ---- */

static const char *const k_methods[DE_HTTP_METHOD_COUNT_] = {"GET", "HEAD", "POST",
                                                              "PUT", "PATCH", "DELETE"};

const char *de_http_method_name(de_http_method m) {
    return ((u32)m < DE_HTTP_METHOD_COUNT_) ? k_methods[m] : NULL;
}

const char *de_http_error_name(de_http_error e) {
    static const char *const names[DE_HTTP_ERR_COUNT_] = {
        "DE_HTTP_OK",          "DE_HTTP_ERR_TLS",       "DE_HTTP_ERR_TIMEOUT",
        "DE_HTTP_ERR_DNS",     "DE_HTTP_ERR_CONNECT",   "DE_HTTP_ERR_NETWORK",
        "DE_HTTP_ERR_CANCELLED", "DE_HTTP_ERR_TOO_LARGE", "DE_HTTP_ERR_OUT_OF_MEMORY"};
    return ((u32)e < DE_HTTP_ERR_COUNT_) ? names[e] : "DE_HTTP_ERR_UNKNOWN";
}

/* ---- checks ---- */

static char de__http_lower(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
}

static bool de__http_ieq(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen)
        return false;
    for (size_t i = 0; i < alen; i++)
        if (de__http_lower(a[i]) != de__http_lower(b[i]))
            return false;
    return true;
}

static bool de__http_is_loopback(const char *h, size_t n, bool bracketed) {
    if (bracketed)
        return n == 3 && memcmp(h, "::1", 3) == 0;
    if (de__http_ieq(h, n, "localhost"))
        return true;
    /* 127.a.b.c, all decimal */
    if (n < 9 || memcmp(h, "127.", 4) != 0)
        return false;
    u32 dots = 0, digits = 0, value = 0;
    for (size_t i = 4; i < n; i++) {
        if (h[i] == '.') {
            if (digits == 0)
                return false;
            dots++;
            digits = 0;
            value = 0;
        } else if (h[i] >= '0' && h[i] <= '9') {
            value = value * 10u + (u32)(h[i] - '0');
            if (++digits > 3 || value > 255u)
                return false;
        } else {
            return false;
        }
    }
    return dots == 2 && digits > 0;
}

bool de__http_url_parse(const char *url, de__http_url *out) {
    if (url == NULL || out == NULL)
        return false;
    memset(out, 0, sizeof *out);
    size_t len = strlen(url);
    if (len == 0 || len > DE_HTTP_URL_MAX)
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)url[i];
        if (ch <= 0x20 || ch == 0x7f || ch == '#' || ch == '\\')
            return false; /* spaces, controls, fragments, backslashes (parser confusion) */
    }
    size_t p;
    if (len > 8 && de__http_ieq(url, 8, "https://")) {
        out->https = true;
        p = 8;
    } else if (len > 7 && de__http_ieq(url, 7, "http://")) {
        p = 7;
    } else {
        return false;
    }
    size_t end = p;
    while (end < len && url[end] != '/' && url[end] != '?')
        end++;
    const char *auth = url + p;
    size_t alen = end - p;
    if (alen == 0 || memchr(auth, '@', alen) != NULL)
        return false;
    const char *host;
    size_t hlen;
    const char *rest;
    bool bracketed = false;
    if (auth[0] == '[') {
        const char *close = memchr(auth, ']', alen);
        if (close == NULL || close == auth + 1)
            return false;
        host = auth + 1;
        hlen = (size_t)(close - host);
        for (size_t i = 0; i < hlen; i++) {
            char ch = host[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                  (ch >= 'A' && ch <= 'F') || ch == ':' || ch == '.'))
                return false;
        }
        rest = close + 1;
        bracketed = true;
    } else {
        const char *colon = memchr(auth, ':', alen);
        host = auth;
        hlen = colon ? (size_t)(colon - auth) : alen;
        rest = auth + hlen;
        if (hlen == 0 || hlen > 253)
            return false;
        for (size_t i = 0; i < hlen; i++) {
            char ch = host[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '.'))
                return false; /* IDNs must be given in punycode */
        }
    }
    const char *aend = auth + alen;
    if (rest < aend) {
        if (*rest != ':' || rest + 1 == aend)
            return false;
        u32 port = 0;
        for (const char *q = rest + 1; q < aend; q++) {
            if (*q < '0' || *q > '9')
                return false;
            port = port * 10u + (u32)(*q - '0');
            if (port > 65535u)
                return false;
        }
        if (port == 0)
            return false;
        out->port = (u16)port;
    }
    out->host = (de_str){host, hlen};
    out->loopback = de__http_is_loopback(host, hlen, bracketed);
    return true;
}

static bool de__http_tchar(char ch) {
    if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))
        return true;
    return ch != '\0' && strchr("!#$%&'*+-.^_`|~", ch) != NULL;
}

bool de__http_header_name_valid(const char *name) {
    if (name == NULL || name[0] == '\0')
        return false;
    size_t n = 0;
    for (const char *q = name; *q; q++, n++)
        if (!de__http_tchar(*q) || n >= 256)
            return false;
    return true;
}

bool de__http_header_value_valid(const char *value) {
    if (value == NULL)
        return false;
    size_t n = 0;
    for (const unsigned char *q = (const unsigned char *)value; *q; q++, n++) {
        if (n >= 8192 || *q == '\r' || *q == '\n' || *q == 0x7f || (*q < 0x20 && *q != '\t'))
            return false;
    }
    return true;
}

bool de__http_retryable(de_http_error err, u16 status) {
    switch (err) {
    case DE_HTTP_OK:
        return status == 408 || status == 429 || status == 502 || status == 503 || status == 504;
    case DE_HTTP_ERR_TIMEOUT:
    case DE_HTTP_ERR_DNS:
    case DE_HTTP_ERR_CONNECT:
    case DE_HTTP_ERR_NETWORK:
        return true;
    default:
        return false; /* TLS, cancelled, too large, out of memory */
    }
}

bool de__http_parse_retry_after(const char *value, u64 *out_ms) {
    if (value == NULL || out_ms == NULL)
        return false;
    while (*value == ' ' || *value == '\t')
        value++;
    if (*value < '0' || *value > '9')
        return false;
    u64 s = 0;
    for (; *value >= '0' && *value <= '9'; value++) {
        s = s * 10u + (u64)(*value - '0');
        if (s > 86400u)
            s = 86400u; /* clamp; the caller compares against retry_max_ms */
    }
    while (*value == ' ' || *value == '\t')
        value++;
    if (*value != '\0')
        return false; /* an HTTP date: not honoured, the normal backoff applies */
    *out_ms = s * 1000u;
    return true;
}

/* ---- job helpers for backends ---- */

const de__http_job_req *de__http_job_request(const de__http_job *job) {
    return &job->req;
}

bool de__http_job_attach(de__http_job *job, void *native) {
    de_http_client *c = job->client;
    de_mutex_lock(&c->mu);
    bool ok = !job->cancelled;
    if (ok)
        job->native = native;
    de_mutex_unlock(&c->mu);
    return ok;
}

void *de__http_job_detach(de__http_job *job) {
    de_http_client *c = job->client;
    de_mutex_lock(&c->mu);
    void *n = job->native;
    job->native = NULL;
    de_mutex_unlock(&c->mu);
    return n;
}

bool de__http_job_cancelled(de__http_job *job) {
    de_http_client *c = job->client;
    de_mutex_lock(&c->mu);
    bool r = job->cancelled;
    de_mutex_unlock(&c->mu);
    return r;
}

void de__http_job_set_status(de__http_job *job, u16 status) {
    job->status = status;
}

static bool de__http_grow(const de_allocator *a, void **buf, size_t *cap, size_t need) {
    if (need <= *cap)
        return true;
    size_t ncap = *cap ? *cap : 256;
    while (ncap < need)
        ncap = (ncap > ((size_t)-1) / 2) ? need : ncap * 2;
    void *p = *buf ? DE_REALLOC(a, *buf, *cap, ncap, 16, DE_MEM_NET)
                   : DE_ALLOC(a, ncap, 16, DE_MEM_NET);
    if (p == NULL)
        return false;
    *buf = p;
    *cap = ncap;
    return true;
}

bool de__http_job_body_expect(de__http_job *job, u64 len) {
    if (len > job->max_bytes)
        return false;
    void *b = job->body;
    if (de__http_grow(&job->client->alloc, &b, &job->body_cap, (size_t)len))
        job->body = b; /* best effort: on failure body_append grows on demand */
    return true;
}

bool de__http_job_body_append(de__http_job *job, const void *data, size_t len, bool *too_large) {
    if (too_large)
        *too_large = false;
    if (len == 0)
        return true;
    if (len > job->max_bytes || job->body_len > job->max_bytes - len) {
        if (too_large)
            *too_large = true;
        return false;
    }
    size_t need = job->body_len + len;
    void *b = job->body;
    size_t cap = job->body_cap;
    if (need > cap) {
        size_t want = cap ? cap : 4096;
        while (want < need)
            want *= 2;
        if (want > job->max_bytes)
            want = need > job->max_bytes ? need : job->max_bytes;
        if (!de__http_grow(&job->client->alloc, &b, &cap, want))
            return false;
        job->body = b;
        job->body_cap = cap;
    }
    memcpy(job->body + job->body_len, data, len);
    job->body_len = need;
    return true;
}

bool de__http_job_header_add(de__http_job *job, const char *name, size_t name_len,
                             const char *value, size_t value_len) {
    if (job->hdr_count >= 1024u)
        return true; /* drop absurd header floods */
    size_t need = job->hdr_len + name_len + value_len + 2;
    void *t = job->hdr_text;
    if (!de__http_grow(&job->client->alloc, &t, &job->hdr_cap, need))
        return false;
    job->hdr_text = t;
    memcpy(job->hdr_text + job->hdr_len, name, name_len);
    job->hdr_text[job->hdr_len + name_len] = '\0';
    memcpy(job->hdr_text + job->hdr_len + name_len + 1, value, value_len);
    job->hdr_text[need - 1] = '\0';
    job->hdr_len = need;
    job->hdr_count++;
    return true;
}

static void de__http_job_reset_response(de__http_job *job) {
    job->status = 0;
    job->body_len = 0;
    job->hdr_len = 0;
    job->hdr_count = 0;
}

static void de__http_job_free(de_http_client *c, de__http_job *job) {
    const de_allocator *a = &c->alloc;
    if (job->body)
        DE_FREE(a, job->body, job->body_cap);
    if (job->hdr_text)
        DE_FREE(a, job->hdr_text, job->hdr_cap);
    if (job->req_block)
        DE_FREE(a, job->req_block, job->req_block_size);
    DE_FREE(a, job, sizeof *job);
}

/* ---- queues (lock held) ---- */

static void de__http_done_push(de_http_client *c, de__http_job *job) {
    job->state = DE__HTTP_DONE;
    job->next = NULL;
    if (c->done_tail)
        c->done_tail->next = job;
    else
        c->done_head = job;
    c->done_tail = job;
}

static void de__http_active_remove(de_http_client *c, de__http_job *job) {
    if (job->prev_active)
        job->prev_active->next_active = job->next_active;
    else
        c->active = job->next_active;
    if (job->next_active)
        job->next_active->prev_active = job->prev_active;
    job->prev_active = job->next_active = NULL;
}

static u64 de__http_rand(de_http_client *c) {
    u64 x = c->rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    c->rng = x;
    return x;
}

/* ---- worker ---- */

static u64 de__http_backoff_ms(de_http_client *c, const de__http_job *job, u32 attempt,
                               bool *give_up) {
    *give_up = false;
    u64 d = c->retry_base_ms;
    for (u32 i = 1; i < attempt && d < c->retry_max_ms; i++)
        d *= 2;
    if (d > c->retry_max_ms)
        d = c->retry_max_ms;
    de_mutex_lock(&c->mu);
    u64 r = de__http_rand(c);
    de_mutex_unlock(&c->mu);
    d = d / 2 + (d > 1 ? r % (d / 2 + 1) : 0);
    /* Retry-After from the response that is being retried */
    const char *t = job->hdr_text;
    for (u32 i = 0; t != NULL && i < job->hdr_count; i++) {
        size_t nl = strlen(t);
        const char *v = t + nl + 1;
        if (de__http_ieq(t, nl, "retry-after")) {
            u64 ms;
            if (de__http_parse_retry_after(v, &ms)) {
                if (ms > c->retry_max_ms)
                    *give_up = true;
                else if (ms > d)
                    d = ms;
            }
            break;
        }
        t = v + strlen(v) + 1;
    }
    return d;
}

static void de__http_run(de_http_client *c, de__http_job *job) {
    for (u32 attempt = 1;; attempt++) {
        if (de__http_job_cancelled(job)) {
            job->error = DE_HTTP_ERR_CANCELLED;
            break;
        }
        de__http_job_reset_response(job);
        de_http_error err = c->be.perform(c->be.user, job);
        job->attempts = attempt;
        job->error = err;
        if (err != DE_HTTP_OK)
            job->status = 0;
        if (de__http_job_cancelled(job)) {
            job->error = DE_HTTP_ERR_CANCELLED;
            break;
        }
        if (attempt >= job->max_attempts || !job->retry_ok ||
            !de__http_retryable(err, job->status))
            break;
        bool give_up;
        u64 wait_ms = de__http_backoff_ms(c, job, attempt, &give_up);
        if (give_up)
            break;
        u64 deadline = de_time_now_ns() + wait_ms * 1000000ull;
        bool stop = false;
        de_mutex_lock(&c->mu);
        for (;;) {
            if (job->cancelled || c->shutdown) {
                stop = true;
                break;
            }
            u64 now = de_time_now_ns();
            if (now >= deadline)
                break;
            de_cond_wait_timeout(&c->cv, &c->mu, deadline - now);
        }
        de_mutex_unlock(&c->mu);
        if (stop) {
            job->error = DE_HTTP_ERR_CANCELLED;
            break;
        }
    }
    if (job->error != DE_HTTP_OK) {
        job->status = 0;
        job->body_len = 0;
        job->hdr_count = 0;
        job->hdr_len = 0;
    }
}

static i32 de__http_worker(void *user) {
    de_http_client *c = user;
    de_mutex_lock(&c->mu);
    for (;;) {
        if (c->shutdown)
            break;
        de__http_job *job = c->queue_head;
        if (job == NULL) {
            de_cond_wait(&c->cv, &c->mu);
            continue;
        }
        c->queue_head = job->next;
        if (c->queue_head == NULL)
            c->queue_tail = NULL;
        job->next = NULL;
        job->state = DE__HTTP_RUNNING;
        job->next_active = c->active;
        job->prev_active = NULL;
        if (c->active)
            c->active->prev_active = job;
        c->active = job;
        de_mutex_unlock(&c->mu);

        de__http_run(c, job);

        de_mutex_lock(&c->mu);
        de__http_active_remove(c, job);
        if (c->shutdown) {
            de__http_job_free(c, job);
            continue;
        }
        de__http_done_push(c, job);
    }
    de_mutex_unlock(&c->mu);
    return 0;
}

/* ---- client ---- */

de_result de__http_client_create_with(const de_http_client_desc *desc, de__http_backend backend,
                                      de_http_client **out) {
    de_http_client_desc d = desc ? *desc : (de_http_client_desc){0};
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    de_result r = DE_OK;
    if (d.worker_count > DE_HTTP_MAX_WORKERS || d.max_attempts > DE_HTTP_MAX_ATTEMPTS ||
        d.timeout_ms > DE__HTTP_MAX_TIMEOUT_MS || d.connect_timeout_ms > DE__HTTP_MAX_TIMEOUT_MS ||
        d.retry_base_ms > DE__HTTP_MAX_RETRY_MS || d.retry_max_ms > DE__HTTP_MAX_RETRY_MS ||
        (d.user_agent != NULL &&
         (!de__http_header_value_valid(d.user_agent) || strlen(d.user_agent) >= DE__HTTP_MAX_UA))) {
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_client_create: setting out of range");
        goto fail_backend;
    }
    de_http_client *c = DE_NEW(a, de_http_client, DE_MEM_NET);
    if (c == NULL) {
        r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_http_client_create: client");
        goto fail_backend;
    }
    memset(c, 0, sizeof *c);
    c->alloc = *a;
    c->be = backend;
    c->next_id = 1;
    c->rng = de_time_now_ns() ^ (u64)(uintptr_t)c ^ 0x9E3779B97F4A7C15ull;
    if (c->rng == 0)
        c->rng = 1;
    c->timeout_ms = d.timeout_ms ? d.timeout_ms : DE__HTTP_DEFAULT_TIMEOUT_MS;
    c->connect_timeout_ms = d.connect_timeout_ms ? d.connect_timeout_ms : DE__HTTP_DEFAULT_CONNECT_MS;
    c->max_attempts = d.max_attempts ? d.max_attempts : DE__HTTP_DEFAULT_ATTEMPTS;
    c->retry_base_ms = d.retry_base_ms ? d.retry_base_ms : DE__HTTP_DEFAULT_RETRY_BASE_MS;
    c->retry_max_ms = d.retry_max_ms ? d.retry_max_ms : DE__HTTP_DEFAULT_RETRY_MAX_MS;
    if (c->retry_max_ms < c->retry_base_ms)
        c->retry_max_ms = c->retry_base_ms;
    c->max_bytes = d.max_response_bytes ? d.max_response_bytes : DE__HTTP_DEFAULT_MAX_BYTES;
    c->allow_loopback_http = d.allow_loopback_http;
    const char *ua = d.user_agent ? d.user_agent : "DEngine";
    memcpy(c->user_agent, ua, strlen(ua) + 1);
    de_mutex_init(&c->mu);
    de_cond_init(&c->cv);
    u32 n = d.worker_count ? d.worker_count : DE__HTTP_DEFAULT_WORKERS;
    for (u32 i = 0; i < n; i++) {
        r = de_thread_create(de__http_worker, c, "de_http", DE_THREAD_NORMAL, 256u * 1024u,
                             &c->workers[i]);
        if (r != DE_OK) {
            c->worker_count = i;
            de_http_client_destroy(c);
            return DE_FAIL_WRAP(r, "de_http_client_create: worker thread");
        }
    }
    c->worker_count = n;
    *out = c;
    return DE_OK;

fail_backend:
    if (backend.destroy)
        backend.destroy(backend.user);
    return r;
}

de_result de_http_client_create(const de_http_client_desc *desc, de_http_client **out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_client_create: out is NULL");
    *out = NULL;
    de_http_client_desc d = desc ? *desc : (de_http_client_desc){0};
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    d.allocator = a;
    de__http_backend be = {0};
    DE_TRY(de__http_backend_create(a, &d, &be));
    return de__http_client_create_with(&d, be, out);
}

void de_http_client_destroy(de_http_client *c) {
    if (c == NULL)
        return;
    de_mutex_lock(&c->mu);
    c->shutdown = true;
    for (de__http_job *j = c->active; j != NULL; j = j->next_active) {
        j->cancelled = true;
        if (j->native != NULL && c->be.abort != NULL) {
            c->be.abort(c->be.user, j, j->native);
            j->native = NULL;
        }
    }
    de_cond_broadcast(&c->cv);
    de_mutex_unlock(&c->mu);
    for (u32 i = 0; i < c->worker_count; i++)
        de_thread_join(c->workers[i]);
    /* workers freed their running jobs; free what never ran or was never reported */
    for (de__http_job *j = c->queue_head, *n; j != NULL; j = n) {
        n = j->next;
        de__http_job_free(c, j);
    }
    for (de__http_job *j = c->done_head, *n; j != NULL; j = n) {
        n = j->next;
        de__http_job_free(c, j);
    }
    if (c->be.destroy)
        c->be.destroy(c->be.user);
    de_cond_destroy(&c->cv);
    de_mutex_destroy(&c->mu);
    de_allocator a = c->alloc;
    DE_FREE(&a, c, sizeof *c);
}

static size_t de__http_align8(size_t n) {
    return (n + 7u) & ~(size_t)7u;
}

de_result de_http_send(de_http_client *c, const de_http_request *req, de_http_done_fn done,
                       void *user, u64 *out_id) {
    if (out_id)
        *out_id = 0;
    if (c == NULL || req == NULL || done == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: NULL argument");
    if ((u32)req->method >= DE_HTTP_METHOD_COUNT_)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: bad method %d", (int)req->method);
    de__http_url u;
    if (!de__http_url_parse(req->url, &u))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: bad URL");
    if (!u.https && !(u.loopback && c->allow_loopback_http))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_http_send: only https URLs (http only to loopback when allowed)");
    if (req->header_count > DE_HTTP_MAX_REQUEST_HEADERS ||
        (req->header_count > 0 && req->headers == NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: bad header list");
    if (req->body_len > 0 && req->body == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: body is NULL");
    if (req->body_len > 0 && (req->method == DE_HTTP_GET || req->method == DE_HTTP_HEAD))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: GET and HEAD carry no body");
    if (req->max_attempts > DE_HTTP_MAX_ATTEMPTS || req->timeout_ms > DE__HTTP_MAX_TIMEOUT_MS)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: value out of range");
    bool has_ua = false;
    size_t strings = 0;
    for (u32 i = 0; i < req->header_count; i++) {
        const de_http_header *h = &req->headers[i];
        if (!de__http_header_name_valid(h->name) || !de__http_header_value_valid(h->value))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_http_send: bad header %u", i);
        if (de__http_ieq(h->name, strlen(h->name), "user-agent"))
            has_ua = true;
        strings += strlen(h->name) + strlen(h->value) + 2;
    }
    u32 hcount = req->header_count + (has_ua ? 0u : 1u);
    if (!has_ua)
        strings += sizeof "User-Agent" + strlen(c->user_agent) + 1;
    size_t url_len = strlen(req->url) + 1;
    size_t off_headers = 0;
    size_t off_strings = de__http_align8(off_headers + hcount * sizeof(de_http_header));
    size_t off_url = off_strings + strings;
    size_t off_body = off_url + url_len;
    size_t total = off_body + req->body_len;

    const de_allocator *a = &c->alloc;
    de__http_job *job = DE_NEW(a, de__http_job, DE_MEM_NET);
    if (job == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_http_send: job");
    memset(job, 0, sizeof *job);
    job->req_block = DE_ALLOC(a, total, 16, DE_MEM_NET);
    if (job->req_block == NULL) {
        DE_FREE(a, job, sizeof *job);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_http_send: request copy");
    }
    job->req_block_size = total;
    u8 *blk = job->req_block;
    de_http_header *hs = (de_http_header *)(void *)(blk + off_headers);
    char *sp = (char *)blk + off_strings;
    for (u32 i = 0; i < hcount; i++) {
        const char *n = (i < req->header_count) ? req->headers[i].name : "User-Agent";
        const char *v = (i < req->header_count) ? req->headers[i].value : c->user_agent;
        size_t nl = strlen(n) + 1, vl = strlen(v) + 1;
        memcpy(sp, n, nl);
        hs[i].name = sp;
        sp += nl;
        memcpy(sp, v, vl);
        hs[i].value = sp;
        sp += vl;
    }
    memcpy(blk + off_url, req->url, url_len);
    if (req->body_len)
        memcpy(blk + off_body, req->body, req->body_len);

    job->client = c;
    job->done = done;
    job->user = user;
    job->max_bytes = c->max_bytes;
    job->max_attempts = req->max_attempts ? req->max_attempts : c->max_attempts;
    job->retry_ok = req->idempotent || req->method == DE_HTTP_GET ||
                    req->method == DE_HTTP_HEAD || req->method == DE_HTTP_PUT ||
                    req->method == DE_HTTP_DELETE;
    job->req = (de__http_job_req){
        .method = req->method,
        .method_name = k_methods[req->method],
        .url = (const char *)blk + off_url,
        .https = u.https,
        .headers = hs,
        .header_count = hcount,
        .body = req->body_len ? blk + off_body : NULL,
        .body_len = req->body_len,
        .timeout_ms = req->timeout_ms ? req->timeout_ms : c->timeout_ms,
        .connect_timeout_ms = c->connect_timeout_ms,
        .allow_loopback_http = c->allow_loopback_http,
    };

    de_mutex_lock(&c->mu);
    job->id = c->next_id++;
    job->state = DE__HTTP_QUEUED;
    if (c->queue_tail)
        c->queue_tail->next = job;
    else
        c->queue_head = job;
    c->queue_tail = job;
    c->outstanding++;
    if (out_id)
        *out_id = job->id;
    de_cond_broadcast(&c->cv);
    de_mutex_unlock(&c->mu);
    return DE_OK;
}

void de_http_cancel(de_http_client *c, u64 id) {
    if (c == NULL || id == 0)
        return;
    de_mutex_lock(&c->mu);
    de__http_job *prev = NULL;
    for (de__http_job *j = c->queue_head; j != NULL; prev = j, j = j->next) {
        if (j->id != id)
            continue;
        if (prev)
            prev->next = j->next;
        else
            c->queue_head = j->next;
        if (c->queue_tail == j)
            c->queue_tail = prev;
        j->cancelled = true;
        j->error = DE_HTTP_ERR_CANCELLED;
        de__http_done_push(c, j);
        de_mutex_unlock(&c->mu);
        return;
    }
    for (de__http_job *j = c->active; j != NULL; j = j->next_active) {
        if (j->id != id)
            continue;
        j->cancelled = true;
        if (j->native != NULL && c->be.abort != NULL) {
            c->be.abort(c->be.user, j, j->native);
            j->native = NULL;
        }
        de_cond_broadcast(&c->cv); /* wakes a backoff wait */
        break;
    }
    de_mutex_unlock(&c->mu);
}

u32 de_http_pending(de_http_client *c) {
    if (c == NULL)
        return 0;
    de_mutex_lock(&c->mu);
    u32 n = c->outstanding;
    de_mutex_unlock(&c->mu);
    return n;
}

u32 de_http_poll(de_http_client *c) {
    if (c == NULL)
        return 0;
    de_mutex_lock(&c->mu);
    de__http_job *list = c->done_head;
    c->done_head = c->done_tail = NULL;
    de_mutex_unlock(&c->mu);
    u32 ran = 0;
    while (list != NULL) {
        de__http_job *job = list;
        list = job->next;
        de_http_header *hdrs = NULL;
        u32 hn = job->hdr_count;
        if (hn > 0) {
            hdrs = DE_ALLOC(&c->alloc, hn * sizeof *hdrs, DE_ALIGNOF(de_http_header), DE_MEM_NET);
            if (hdrs == NULL) {
                hn = 0;
                job->error = DE_HTTP_ERR_OUT_OF_MEMORY;
                job->status = 0;
                job->body_len = 0;
            } else {
                const char *t = job->hdr_text;
                for (u32 i = 0; i < hn; i++) {
                    hdrs[i].name = t;
                    t += strlen(t) + 1;
                    hdrs[i].value = t;
                    t += strlen(t) + 1;
                }
            }
        }
        de_http_response res = {
            .id = job->id,
            .error = job->error,
            .status = job->error == DE_HTTP_OK ? job->status : 0,
            .headers = hdrs,
            .header_count = job->error == DE_HTTP_OK ? hn : 0,
            .body = (job->error == DE_HTTP_OK && job->body_len) ? job->body : NULL,
            .body_len = job->error == DE_HTTP_OK ? (u32)job->body_len : 0,
            .attempts = job->attempts,
        };
        job->done(job->user, &res);
        if (hdrs)
            DE_FREE(&c->alloc, hdrs, job->hdr_count * sizeof *hdrs);
        de_mutex_lock(&c->mu);
        c->outstanding--;
        de_mutex_unlock(&c->mu);
        de__http_job_free(c, job);
        ran++;
    }
    return ran;
}

const char *de_http_response_header(const de_http_response *res, const char *name) {
    if (res == NULL || name == NULL)
        return NULL;
    for (u32 i = 0; i < res->header_count; i++)
        if (de__http_ieq(res->headers[i].name, strlen(res->headers[i].name), name))
            return res->headers[i].value;
    return NULL;
}
