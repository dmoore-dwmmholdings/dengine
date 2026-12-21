/* http_internal.h: shared by the HTTPS client core (http_common.c) and its backends (DENG-943).
 * Not a public header.
 *
 * The core owns the queue, the worker threads, retries, cancellation and the completion queue. A
 * backend performs one attempt at a time, blocking on the worker thread that calls it. */
#ifndef DE_PLATFORM_HTTP_INTERNAL_H
#define DE_PLATFORM_HTTP_INTERNAL_H
#include "dengine/de_http.h"
#include "dengine/de_memory.h"

#include <stddef.h>

typedef struct de__http_job de__http_job;

/* What one attempt needs. Valid while the job lives; backends only read it. */
typedef struct de__http_job_req {
    de_http_method method;
    const char *method_name; /* "GET" … */
    const char *url;         /* validated: https, or http to loopback when allowed */
    bool https;
    const de_http_header *headers; /* user headers; User-Agent added by the core when missing */
    u32 header_count;
    const u8 *body; /* NULL when body_len is 0 */
    u32 body_len;
    u32 timeout_ms;
    u32 connect_timeout_ms;
    bool allow_loopback_http; /* a redirect may go to http only on loopback when this is set */
} de__http_job_req;

/* A backend. perform() blocks until the attempt ends and returns how it ended; on DE_HTTP_OK it has
 * set the status and appended headers and body with the helpers below. abort() is called with the
 * client's lock held, from another thread, with the native handle the backend attached; it must
 * make perform() return soon and must not block. */
typedef struct de__http_backend {
    void *user;
    de_http_error (*perform)(void *user, de__http_job *job);
    void (*abort)(void *user, de__http_job *job, void *native);
    void (*destroy)(void *user);
} de__http_backend;

/* The platform backend (http_apple.m, http_win32.c or http_stub.c). */
de_result de__http_backend_create(const de_allocator *a, const de_http_client_desc *desc,
                                  de__http_backend *out);

/* Creates a client over any backend (tests inject a fake). On failure the backend is destroyed. */
de_result de__http_client_create_with(const de_http_client_desc *desc, de__http_backend backend,
                                      de_http_client **out);

/* ---- helpers for backends, callable from the worker thread during perform() ---- */

const de__http_job_req *de__http_job_request(const de__http_job *job);
/* Attaches the native handle abort() gets. False when the job is already cancelled: the backend
 * then releases the handle and returns DE_HTTP_ERR_CANCELLED. */
bool de__http_job_attach(de__http_job *job, void *native);
/* Detaches it again. NULL when abort() already ran (the backend then must not use the handle
 * after this; Windows closed it in abort()). */
void *de__http_job_detach(de__http_job *job);
bool de__http_job_cancelled(de__http_job *job);
void de__http_job_set_status(de__http_job *job, u16 status);
/* Appends to the response body. False when it would pass max_response_bytes (`*too_large` set) or
 * memory ran out. */
bool de__http_job_body_append(de__http_job *job, const void *data, size_t len, bool *too_large);
/* Hint of the full body size, to reserve once; larger than the limit returns false. */
bool de__http_job_body_expect(de__http_job *job, u64 len);
/* Adds a response header. False when memory ran out. */
bool de__http_job_header_add(de__http_job *job, const char *name, size_t name_len,
                             const char *value, size_t value_len);

/* ---- URL and header checks (http_common.c), exposed for tests ---- */

typedef struct de__http_url {
    bool https;
    de_str host; /* without brackets for IPv6 */
    u16 port;    /* 0 = scheme default */
    bool loopback;
} de__http_url;

/* Parses an absolute http or https URL. False for any other scheme, user info, an empty or bad
 * host, a bad port, a fragment, a space or control byte, or more than DE_HTTP_URL_MAX bytes. */
bool de__http_url_parse(const char *url, de__http_url *out);
bool de__http_header_name_valid(const char *name);
bool de__http_header_value_valid(const char *value);
/* Status codes and errors worth another attempt (for an idempotent request). */
bool de__http_retryable(de_http_error err, u16 status);
/* `Retry-After` delta-seconds in ms; false when absent or not a plain number. */
bool de__http_parse_retry_after(const char *value, u64 *out_ms);

#endif
