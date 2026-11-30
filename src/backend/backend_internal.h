/* backend_internal.h: internal interfaces of the backend module (DENG-938, DBE-R1).
 *
 * arena.c       request arena (chunk list from a de_allocator, with a byte cap)
 * json.c        strict JSON parser (DOM in an arena) and the streaming writer
 * http.c        HTTP/1.1 request-head parser (pure: no sockets, unit-tested directly)
 * sock_*.c      non-blocking TCP sockets and poll for POSIX and Winsock
 * db.c          SQLite wrapper and forward migrations
 * server.c      routing, tenants, connections, timeouts and request logs */
#ifndef DE_BACKEND_INTERNAL_H
#define DE_BACKEND_INTERNAL_H

#include <dengine/de_backend.h>
#include <dengine/de_memory.h>

#include "core/de_strbuf.h"

/* ---------- Arena ---------- */

typedef struct de__bchunk de__bchunk;

typedef struct de__barena {
    const de_allocator *alloc;
    de__bchunk *head;
    size_t used_total; /* bytes allocated in chunks */
    size_t cap;        /* 0 = no cap */
    u32 tag;
} de__barena;

void de__barena_init(de__barena *a, const de_allocator *alloc, size_t cap, u32 tag);
/* NULL when out of memory or over the cap. Zeroed memory. */
void *de__barena_push(de__barena *a, size_t size, size_t align);
void de__barena_reset(de__barena *a); /* frees every chunk */

u32 de__backend_tag(void);

/* ---------- JSON ---------- */

struct de_backend_json {
    u8 type;     /* de_backend_json_type */
    bool is_int; /* number without fraction/exponent that fits i64 */
    u32 count;   /* array elements / object members */
    i64 i;
    f64 n;
    const char *s; /* string bytes (decoded) */
    size_t slen;
    struct de_backend_json *items; /* array elements / member values */
    de_str *keys;                  /* member keys (objects) */
};

/* Parses into `arena`. On DE_ERR_PARSE fills `err`. Never sets the thread error context for a
 * parse error (request input is not an engine error). */
de_result de__json_parse(de__barena *arena, de_str text, u32 max_depth, de_backend_json **out,
                         de_backend_json_error *err);

/* Writer embedded in a response. */
void de__jw_init(de_backend_jw *jw, const de_allocator *alloc);
void de__jw_free(de_backend_jw *jw);
void de__jw_clear(de_backend_jw *jw);
/* Appends a JSON string literal (with quotes) for `s`; false when `s` is not valid UTF-8. */
bool de__json_append_string(de_strbuf *b, de_str s);
/* Strict UTF-8 check (no overlongs, no surrogates, at most U+10FFFF). */
bool de__utf8_valid(const char *p, size_t n);

#define DE__JW_STACK_MAX 64

struct de_backend_jw {
    de_strbuf buf;
    u8 stack[DE__JW_STACK_MAX]; /* 1 = array, 2 = object */
    u32 depth;
    bool need_comma;
    bool want_value; /* in an object: a key was written, the value is due */
    bool done;       /* the top-level value is complete */
    bool failed;
    bool standalone;
};

/* ---------- HTTP head parser ---------- */

#define DE__HTTP_MAX_HEADERS_HARD 256

typedef struct de__http_header {
    de_str name;
    de_str value;
} de__http_header;

typedef struct de__http_head {
    de_str method_text;
    int method; /* de_backend_method, or -1 for an unsupported method */
    de_str target;
    de_str path;  /* target up to '?' */
    de_str query; /* after '?', may be empty */
    int minor;    /* HTTP/1.<minor> */
    de__http_header *headers; /* caller's array */
    u32 header_count;
    i64 content_length; /* -1 when absent */
    bool keep_alive;
    bool expect_continue;
} de__http_head;

typedef struct de__http_limits {
    u32 max_header_bytes;
    u32 max_headers;
} de__http_limits;

/*
 * Parses a request head from `buf[0..len)`.
 * Returns > 0: the head is complete and that many bytes (through the blank line) were used.
 * Returns 0: more bytes are needed.
 * Returns < 0: a malformed head; -status is the HTTP status to answer (400, 417, 431, 501, 505),
 * and `*code` the error code string.
 * `headers` must hold `limits->max_headers` entries.
 */
i64 de__http_parse_head(const char *buf, size_t len, const de__http_limits *limits,
                        de__http_header *headers, de__http_head *out, const char **code);

/* Case-insensitive header lookup in a parsed head. */
de_str de__http_find_header(const de__http_head *h, const char *name);
/* Percent-decodes `in` into `out` (room for in.len bytes). `plus_space` turns '+' into ' '.
 * False on a malformed escape or an encoded NUL. */
bool de__http_pct_decode(de_str in, char *out, size_t *out_len, bool plus_space);
const char *de__http_reason(u16 status);

/* ---------- Sockets ---------- */

typedef intptr_t de__bsock;
#define DE__BSOCK_INVALID ((de__bsock)-1)

typedef struct de__bpoll {
    de__bsock sock;
    bool want_read, want_write;
    bool readable, writable, hangup; /* out */
} de__bpoll;

de_result de__bs_startup(void);
void de__bs_cleanup(void);
/* Parses a numeric IPv4/IPv6 address; `*loopback` tells whether it is a loopback address. */
de_result de__bs_check_address(const char *addr, bool *loopback);
de_result de__bs_listen(const char *addr, u16 port, de__bsock *out, u16 *bound_port);
/* A non-blocking accepted socket, or DE__BSOCK_INVALID when none is pending. */
de__bsock de__bs_accept(de__bsock listener);
/* > 0 bytes, 0 at end of stream, -1 would block, -2 error (reset). */
i64 de__bs_recv(de__bsock s, void *buf, size_t n);
i64 de__bs_send(de__bsock s, const void *buf, size_t n);
void de__bs_shutdown_write(de__bsock s);
void de__bs_close(de__bsock s);
/* Waits up to timeout_ms (-1 = forever). Returns the number of ready entries, or -1. */
int de__bs_poll(de__bpoll *fds, u32 count, int timeout_ms);
/* Blocking connect to a numeric address (tests); the socket is non-blocking afterwards. */
de_result de__bs_connect(const char *addr, u16 port, de__bsock *out);

/* ---------- Database ---------- */

/* Core schema of the server (component "core"). */
extern const de_backend_migration de__backend_core_migrations[];
extern const u32 de__backend_core_migration_count;

#endif /* DE_BACKEND_INTERNAL_H */
