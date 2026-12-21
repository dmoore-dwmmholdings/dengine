/* de_http.h — HTTPS client with the system trust store (DENG-943, PFL-R89). Part of the platform
 * module (layer foundation).
 *
 * A small asynchronous HTTP/1.1 and HTTP/2 client for calls to web APIs: send a request, get one
 * completion callback with the status, the headers and the body.
 *
 * Security. Certificates are always checked by the operating system against its trust store, with
 * host name validation. There is no option to turn this off, to pin a certificate or to accept a
 * self-signed one: a server with an invalid certificate fails with DE_HTTP_ERR_TLS (PFL-R89.AC1).
 * Only `https://` URLs are accepted. `http://` is accepted only for a loopback host (localhost,
 * 127.0.0.0/8, [::1]) and only when the client's `allow_loopback_http` is set (tests, local dev
 * servers). URLs with user info (`user:pass@host`) are refused. A redirect from https to http is not
 * followed. No cookies or responses are stored.
 *
 * Backends. de_http_client_create() picks the platform's backend:
 *   - Apple (macOS, iOS, iPadOS): NSURLSession with an ephemeral configuration, TLS 1.2 or later,
 *     default server trust evaluation (src/platform/http_apple.m).
 *   - Windows: WinHTTP, TLS 1.2 or later (TLS 1.3 where the OS has it), automatic proxy
 *     (src/platform/http_win32.c).
 *   - everywhere else: none; de_http_client_create() returns DE_ERR_UNSUPPORTED
 *     (src/platform/http_stub.c).
 *
 * Threading. Requests run on the client's own worker threads. Completion callbacks run only inside
 * de_http_poll(), on the thread that calls it (the game thread, once per frame). de_http_send() and
 * de_http_cancel() may be called from any thread, also from inside a callback. A callback must not
 * destroy the client.
 *
 * Timeouts and retries. Each attempt has a time limit (`timeout_ms`). A failed attempt is tried again
 * up to `max_attempts` attempts in all, only when the request is safe to repeat (GET, HEAD, PUT,
 * DELETE, or `idempotent` set by the caller, for example with an Idempotency-Key header) and only
 * for a transient failure: a timeout, a DNS or connection failure, a dropped connection, or status
 * 408, 429, 502, 503 or 504. A TLS failure, a cancellation or a too large response is never retried.
 * Between attempts the client waits `retry_base_ms * 2^(n-1)` (at most `retry_max_ms`), with
 * random jitter down to half of that. A `Retry-After: <seconds>` header raises the wait; when it
 * asks for more than `retry_max_ms` the response is returned without another attempt.
 *
 * This header is not part of dengine.h. */
#ifndef DE_HTTP_H
#define DE_HTTP_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/** Most headers a request may carry. */
#define DE_HTTP_MAX_REQUEST_HEADERS 64u
/** Longest URL accepted, in bytes. */
#define DE_HTTP_URL_MAX 8192u
/** Most worker threads (requests running at the same time) of a client. */
#define DE_HTTP_MAX_WORKERS 16u
/** Most attempts of one request. */
#define DE_HTTP_MAX_ATTEMPTS 10u

typedef enum de_http_method {
    DE_HTTP_GET = 0, /**< the default, so `(de_http_request){0}` with a URL is a GET */
    DE_HTTP_HEAD,
    DE_HTTP_POST,
    DE_HTTP_PUT,
    DE_HTTP_PATCH,
    DE_HTTP_DELETE,
    DE_HTTP_METHOD_COUNT_
} de_http_method;

/** How a request ended. DE_HTTP_OK means a response arrived, whatever its status. */
typedef enum de_http_error {
    DE_HTTP_OK = 0,
    DE_HTTP_ERR_TLS,         /**< TLS failed: invalid, untrusted, expired or wrong-host certificate */
    DE_HTTP_ERR_TIMEOUT,     /**< the attempt took longer than its timeout */
    DE_HTTP_ERR_DNS,         /**< the host name did not resolve */
    DE_HTTP_ERR_CONNECT,     /**< no connection (refused, unreachable, offline) */
    DE_HTTP_ERR_NETWORK,     /**< the connection broke, or another transport failure */
    DE_HTTP_ERR_CANCELLED,   /**< de_http_cancel() */
    DE_HTTP_ERR_TOO_LARGE,   /**< the response body is larger than `max_response_bytes` */
    DE_HTTP_ERR_OUT_OF_MEMORY,
    DE_HTTP_ERR_COUNT_
} de_http_error;

/** One header. Names are case-insensitive; neither part may hold CR, LF or NUL. */
typedef struct de_http_header {
    const char *name;
    const char *value;
} de_http_header;

/** Client settings. `(de_http_client_desc){0}` is valid. */
typedef struct de_http_client_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    const char *user_agent;               /**< NULL = "DEngine"; a request header overrides it */
    u32 worker_count;       /**< requests in flight at once; 0 = 4, at most DE_HTTP_MAX_WORKERS */
    u32 timeout_ms;         /**< per attempt, connect to last byte; 0 = 30000 */
    u32 connect_timeout_ms; /**< name lookup and connect (Windows; Apple uses timeout_ms); 0 = 10000 */
    u32 max_attempts;       /**< 0 = 3; 1 = no retries; at most DE_HTTP_MAX_ATTEMPTS */
    u32 retry_base_ms;      /**< first backoff; 0 = 250 */
    u32 retry_max_ms;       /**< longest backoff and longest Retry-After honoured; 0 = 8000 */
    u32 max_response_bytes; /**< larger bodies fail with DE_HTTP_ERR_TOO_LARGE; 0 = 16 MiB */
    bool allow_loopback_http; /**< accept `http://` to a loopback host (tests, local servers) */
} de_http_client_desc;

/** One request. The client copies everything it needs during de_http_send(). */
typedef struct de_http_request {
    de_http_method method;
    const char *url; /**< `https://host[:port]/path?query`, at most DE_HTTP_URL_MAX bytes */
    const de_http_header *headers;
    u32 header_count; /**< at most DE_HTTP_MAX_REQUEST_HEADERS */
    const void *body; /**< not allowed for GET and HEAD */
    u32 body_len;
    u32 timeout_ms;   /**< 0 = the client's */
    u32 max_attempts; /**< 0 = the client's; 1 = no retries */
    bool idempotent;  /**< allow retries of POST and PATCH (the server deduplicates) */
} de_http_request;

/** What a request produced. Pointers are valid during the callback only. */
typedef struct de_http_response {
    u64 id;             /**< the id de_http_send() gave */
    de_http_error error;
    u16 status;         /**< HTTP status when error is DE_HTTP_OK, else 0 */
    const de_http_header *headers; /**< response headers, in the order received (may be merged) */
    u32 header_count;
    const u8 *body;     /**< NULL when empty */
    u32 body_len;
    u32 attempts;       /**< attempts made, at least 1 unless cancelled before the first */
} de_http_response;

typedef void (*de_http_done_fn)(void *user, const de_http_response *res);

typedef struct de_http_client de_http_client;

/**
 * Creates a client and starts its worker threads.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL out, a setting out of range);
 *         DE_ERR_UNSUPPORTED (no HTTPS stack on this platform); DE_ERR_OUT_OF_MEMORY;
 *         DE_ERR_INTERNAL (the OS refused a thread or the HTTP session).
 */
DE_API de_result de_http_client_create(const de_http_client_desc *desc, de_http_client **out);

/** Cancels every request, joins the workers and frees the client. No callback runs. NULL is
 * ignored. Not from inside a callback. */
DE_API void de_http_client_destroy(de_http_client *c);

/**
 * Queues a request. `done` runs exactly once for it, inside a later de_http_poll(), unless the
 * client is destroyed first.
 * @param out_id optional; receives the request's id (never 0).
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL client, request or callback, a URL that is not
 *         https (see above), user info in the URL, a bad header, a body on GET or HEAD, a value
 *         out of range); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_http_send(de_http_client *c, const de_http_request *req, de_http_done_fn done,
                              void *user, u64 *out_id);

/** Cancels a request: its callback reports DE_HTTP_ERR_CANCELLED, unless it had already finished.
 * Unknown ids are ignored. */
DE_API void de_http_cancel(de_http_client *c, u64 id);

/** Runs the callbacks of the requests that finished, on the calling thread. Never blocks on the
 * network. Call it from one thread at a time.
 * @return the number of callbacks run. */
DE_API u32 de_http_poll(de_http_client *c);

/** Requests not yet reported by de_http_poll() (queued, running, waiting to retry or finished). */
DE_API u32 de_http_pending(de_http_client *c);

/** The first response header named `name` (ASCII case-insensitive), or NULL. */
DE_API const char *de_http_response_header(const de_http_response *res, const char *name);

/** `"GET"`, `"POST"` …; NULL for an unknown value. */
DE_API const char *de_http_method_name(de_http_method m);
/** `"DE_HTTP_ERR_TLS"` …; never NULL. */
DE_API const char *de_http_error_name(de_http_error e);

DE_EXTERN_C_END
#endif
