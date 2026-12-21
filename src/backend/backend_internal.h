/* backend_internal.h: internal interfaces of the backend module (DENG-938, DBE-R1).
 *
 * arena.c       request arena (chunk list from a de_allocator, with a byte cap)
 * json.c        strict JSON parser (DOM in an arena) and the streaming writer
 * http.c        HTTP/1.1 request-head parser (pure: no sockets, unit-tested directly)
 * sock_*.c      non-blocking TCP sockets and poll for POSIX and Winsock
 * db.c          SQLite wrapper and forward migrations
 * server.c      routing, tenants, connections, timeouts and request logs
 * ratelimit.c   token-bucket rate limits per IP, account and tenant (DENG-940, DBE-R35)
 * conformance.c the conformance suite: API, hooks and plug-ins (DENG-958, DBE-R39) */
#ifndef DE_BACKEND_INTERNAL_H
#define DE_BACKEND_INTERNAL_H

#include <dengine/de_backend.h>
#include <dengine/de_memory.h>

#include "core/de_json_internal.h"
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

/* ---------- Prepared-statement cache (db.c, DENG-1427) ----------
 * Each de_backend_db caches up to DE__BACKEND_STMT_CACHE_CAP DML statements keyed by SQL text;
 * de_backend_stmt_finalize returns a cached statement (reset, bindings cleared) to the cache. */
#define DE__BACKEND_STMT_CACHE_CAP 64u

typedef struct de__backend_db_cache_stats {
    u64 hits;      /* prepares served by an idle cached statement */
    u64 misses;    /* cacheable prepares that called sqlite3_prepare_v3 */
    u64 evictions; /* idle statements finalized to make room */
    u32 cached;    /* statements in the cache now */
    u32 in_use;    /* of those, handed out and not yet finalized */
} de__backend_db_cache_stats;

void de__backend_db_cache_stats_get(const de_backend_db *db, de__backend_db_cache_stats *out);
/* Off: every prepare calls sqlite3_prepare_v3 and idle statements are finalized (benchmarks). */
void de__backend_db_set_cache(de_backend_db *db, bool on);
struct sqlite3 *de__backend_db_handle(de_backend_db *db);

/* A check on the SQL text run before preparing. `known_ok` is true when a cached statement with
 * the same SQL already passed the check with the same tag, so the check may skip its scan. */
typedef de_result (*de__backend_sql_check_fn)(const char *sql, bool known_ok, void *user);
/* de_backend_db_prepare with a check; a statement that passed is tagged with `tag` (non-zero). */
de_result de__backend_db_prepare_checked(de_backend_db *db, const char *sql, u32 tag,
                                         de__backend_sql_check_fn check, void *user,
                                         de_backend_stmt **out);

/* ---------- JSON ---------- */

/* The backend's JSON is core's parser and writer (DENG-986): a de_backend_json is a core de_json
 * (same layout, same type values), and the response writer embeds a core de_json_writer. The
 * UTF-8 check and string escaping (de__utf8_valid, de__json_append_string) come from there. */
static inline const de_json *de__bjson(const de_backend_json *v) {
    return (const de_json *)(const void *)v;
}

/* Parses into `arena`. On DE_ERR_PARSE fills `err`. Never sets the thread error context for a
 * parse error (request input is not an engine error). Untrusted input: applies the default
 * per-value caps (DE_BACKEND_JSON_*_DEFAULT) and refuses "\u0000" (DENG-1025, DBE-R30). */
de_result de__json_parse(de__barena *arena, de_str text, u32 max_depth, de_backend_json **out,
                         de_backend_json_error *err);
/* The same with explicit caps; `limits` NULL = the defaults above. A zero limits struct means
 * no caps (trusted text). */
de_result de__json_parse_capped(de__barena *arena, de_str text, u32 max_depth,
                                const de__json_limits *limits, de_backend_json **out,
                                de_backend_json_error *err);
/* The defaults de__json_parse applies. */
extern const de__json_limits de__backend_json_limits_default;

/* Writer embedded in a response. */
void de__jw_init(de_backend_jw *jw, const de_allocator *alloc);
void de__jw_free(de_backend_jw *jw);
void de__jw_clear(de_backend_jw *jw);

struct de_backend_jw {
    de_json_writer w; /* compact, DE_JSON_DEPTH_DEFAULT levels */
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
    bool error; /* out: POLLERR or POLLNVAL only (a reset on Linux); hangup also holds POLLHUP,
                 * which macOS reports for a peer that only half-closed (DENG-1154) */
} de__bpoll;

de_result de__bs_startup(void);
void de__bs_cleanup(void);
/* Parses a numeric IPv4/IPv6 address; `*loopback` tells whether it is a loopback address. */
de_result de__bs_check_address(const char *addr, bool *loopback);
/* The client's built-in transport (client.c): one blocking HTTP exchange with a numeric address.
 * Connects, sends the pieces then `body`, and reads until the peer closes. Returns 0 (a reply was
 * read), 1 (could not connect), 2 (send or read failed or timed out) or 3 (more than `cap`
 * bytes): the de_backend_transport_status values. */
int de__bc_exchange(const char *host, u16 port, const de_str *pieces, u32 piece_count,
                    de_str body, u32 timeout_ms, char *out, size_t cap, size_t *out_len);
de_result de__bs_listen(const char *addr, u16 port, de__bsock *out, u16 *bound_port);
/* A non-blocking accepted socket, or DE__BSOCK_INVALID when none is pending. `peer` (may be
 * NULL) gets the client address as 16 bytes: IPv6, or IPv4 mapped to ::ffff:a.b.c.d. */
de__bsock de__bs_accept(de__bsock listener, u8 peer[16]);
/* Parses a numeric IPv4 or IPv6 address (no port, no brackets, no zone) into the 16-byte form. */
bool de__bs_parse_ip(de_str text, u8 out[16]);
/* An address block over the 16-byte form: `bits` leading bits of `addr` (an IPv4 /n is
 * ::ffff:a.b.c.d/(96 + n)). The bits past the prefix are 0. */
typedef struct de__bs_net {
    u8 addr[16];
    u32 bits;
} de__bs_net;
/* Parses "a.b.c.d/n" (n 0..32), "x::y/n" (n 0..128) or a single address (a /32 or /128) into
 * `out` (ratelimit.c; DENG-1021, DBE-R35). The prefix is decimal without a sign or leading zeros.
 * An IPv4-mapped address written in IPv6 form ("::ffff:10.0.0.0/104") takes an IPv6 prefix.
 * `strict` refuses an address with bits set past the prefix ("10.0.0.1/8", usually a typo);
 * otherwise those bits are cleared. */
bool de__bs_parse_net(de_str text, bool strict, de__bs_net *out);
/* Whether `ip` (16-byte form) is inside `n`. */
bool de__bs_net_contains(const de__bs_net *n, const u8 ip[16]);
/* > 0 bytes, 0 at end of stream, -1 would block, -2 error (reset). */
i64 de__bs_recv(de__bsock s, void *buf, size_t n);
/* Looks at the next byte without taking it (MSG_PEEK): the same results as de__bs_recv. Used to
 * watch a parked request's connection without touching its input (DENG-1154). */
i64 de__bs_peek(de__bsock s);
i64 de__bs_send(de__bsock s, const void *buf, size_t n);
void de__bs_shutdown_write(de__bsock s);
void de__bs_close(de__bsock s);
/* Waits up to timeout_ms (-1 = forever). Returns the number of ready entries, or -1. */
int de__bs_poll(de__bpoll *fds, u32 count, int timeout_ms);
/* Blocking connect to a numeric address (tests); the socket is non-blocking afterwards. */
de_result de__bs_connect(const char *addr, u16 port, de__bsock *out);

/* ---------- Crypto (crypto.c, DENG-939) ---------- */

typedef struct de__sha256_ctx {
    u32 h[8];
    u64 total;
    u8 buf[64];
    u32 fill;
} de__sha256_ctx;

void de__sha256_init(de__sha256_ctx *s);
void de__sha256_update(de__sha256_ctx *s, const void *data, size_t n);
void de__sha256_final(de__sha256_ctx *s, u8 out[32]);
void de__sha256(const void *data, size_t n, u8 out[32]);
void de__hmac_sha256(const void *key, size_t key_len, const void *msg, size_t msg_len,
                     u8 out[32]);
bool de__ct_equal(const void *a, const void *b, size_t n);
/* base64url without padding. encode writes a NUL after the text; `out` holds
 * de__b64url_encoded_len(n) + 1 bytes. decode refuses padding, other alphabets and non-zero
 * trailing bits. */
size_t de__b64url_encoded_len(size_t n);
size_t de__b64url_encode(const void *data, size_t n, char *out);
bool de__b64url_decode(de_str in, u8 *out, size_t cap, size_t *out_len);
de_result de__backend_random(void *out, size_t bytes);

/* session_lan.c (DENG-1112): one message on a LAN ticket connection other than TICKET_REQUEST
 * (TICKET_REPLY, TICKET_REFUSED, CHALLENGE, CONFIRM or SEALED_REPLY; de_session_lan.h has the
 * layouts). Checks only the type and the sizes; every pointer points into `msg`. For the fuzz
 * target and the two ends of the ticket connection. */
#define DE__SESSION_LAN_BODY_MAX 1024u /* largest reply JSON */
typedef struct de__session_lan_msg {
    u8 type;
    u32 refusal;                /* TICKET_REFUSED */
    const u8 *key;              /* CHALLENGE: the host share; CONFIRM: the mac (32 bytes) */
    const u8 *nonce, *tag;      /* SEALED_REPLY: 24 and 16 bytes */
    const u8 *body;             /* TICKET_REPLY JSON, or SEALED_REPLY ciphertext */
    u32 body_len;               /* 1..DE__SESSION_LAN_BODY_MAX */
} de__session_lan_msg;
bool de__session_lan_msg_parse(const void *msg, u32 size, de__session_lan_msg *out);

#define DE__RSA_MIN_BYTES 256u /* 2048-bit keys at least */
#define DE__RSA_MAX_BYTES 512u /* 4096-bit keys at most */
/* out = base^exp mod mod, all big-endian; base and out are mod_len bytes. False on a bad modulus
 * (even, zero top byte, too long) or base >= mod. */
bool de__rsa_modexp(const u8 *mod, size_t mod_len, const u8 *exp, size_t exp_len, const u8 *base,
                    u8 *out);
/* RSASSA-PKCS1-v1_5 with SHA-256 (RS256). */
bool de__rsa_pkcs1_sha256_verify(const u8 *mod, size_t mod_len, const u8 *exp, size_t exp_len,
                                 const u8 *sig, size_t sig_len, const u8 hash[32]);

/* ---------- Server hooks for auth (server.c) ---------- */

/* Per-request slot for the auth module's principal; cleared before every request. */
void de__backend_request_set_auth(de_backend_request *req, void *principal);
void *de__backend_request_auth(const de_backend_request *req);
de__barena *de__backend_request_arena(de_backend_request *req);
const de_allocator *de__backend_server_alloc(const de_backend_server *srv);

/* ---------- Deferred responses (server.c, DENG-1005, DBE-R2) ----------
 * A handler that has to wait for work on another thread (the auth provider fetches) parks its
 * request instead of blocking the poll thread. The server keeps polling other connections; on
 * each poll it asks `ready` whether the wait is over and then runs the same handler again, on the
 * poll thread, with the same request (route, tenant, body, arena and principal). Whatever the
 * handler wrote before it deferred is dropped. The admin gate, auth hook, limiter and
 * Idempotency-Key check run once, before the first handler run. */
typedef struct de__backend_wait_ops {
    /* True when the parked request should run again. Poll thread; `now_ns` is de_time_now_ns(). */
    bool (*ready)(void *wait, u64 now_ns);
    /* The server holds one reference to `wait` from defer until release; it releases it after the
     * handler's next run, or when the request is cancelled or its connection is freed. */
    void (*release)(void *wait);
} de__backend_wait_ops;

/* Parks `req` on `wait` when the handler returns (call it from a handler, at most once per run). */
void de__backend_request_defer(de_backend_request *req, const de__backend_wait_ops *ops,
                               void *wait, void *owner);
/* The wait the request was parked on, during the handler run that follows it; else NULL. */
void *de__backend_request_wait(const de_backend_request *req);
/* Answers every request parked by `owner` with 503 `code`, `message` and releases its wait. For
 * the owner's destroy: after it, the server holds no wait of `owner`. */
void de__backend_server_cancel_waits(de_backend_server *srv, const void *owner, const char *code,
                                     const char *message);

/* ---------- Server hooks for rate limits (server.c, DENG-940) ---------- */

typedef enum de__limit_phase {
    DE__LIMIT_BEFORE_AUTH = 0, /* the head is parsed and routed; the body is not read yet */
    DE__LIMIT_AUTH_FAILED,     /* the auth hook refused the request (the return is ignored) */
    DE__LIMIT_AFTER_AUTH       /* the auth hook accepted it (or the route needs none) */
} de__limit_phase;

/* Return false to refuse the request; the hook has written the response. */
typedef bool (*de__backend_limit_fn)(de_backend_request *req, de_backend_response *resp,
                                     de__limit_phase phase, void *user);

/* Sets (or with `fn` NULL clears) the limiter. DE_ERR_ALREADY_EXISTS when one is set. */
de_result de__backend_server_set_limiter(de_backend_server *srv, de__backend_limit_fn fn,
                                         void *user);
/* The TCP peer address of the request's connection (16 bytes, see de__bs_accept). */
const u8 *de__backend_request_peer(const de_backend_request *req);
de_backend_route_class de__backend_request_class(const de_backend_request *req);
/* True when the matched route lets a banned account in (its own export and deletion). */
bool de__backend_request_allow_banned(const de_backend_request *req);
/* The service id of a route that takes a service token (DENG-1035), or NULL. */
const char *de__backend_request_service(const de_backend_request *req);
/* True when the matched route runs the auth hook (not public, not skip_auth). */
bool de__backend_request_needs_auth(const de_backend_request *req);
/* The value of the last header field `name` (case-insensitive), or {NULL, 0}. A proxy that adds a
 * second forwarded header after a client's own one is read correctly this way. */
de_str de__backend_request_last_header(const de_backend_request *req, const char *name);

/* Runs `len` bytes of client input through one in-process connection of `srv` (no socket), as
 * if they arrived `chunk` bytes at a time (0: the server's read size), and appends every byte the
 * server would send to `out`. When the input ends before a request is complete, the head and body
 * timeouts answer it. For fuzz targets and tests (DBE-R34); the server need not be listening.
 * DE_ERR_INVALID_ARGUMENT, DE_ERR_OUT_OF_MEMORY. */
de_result de__backend_server_feed(de_backend_server *srv, const u8 peer[16], const void *data,
                                  size_t len, size_t chunk, u64 now_ns, de_strbuf *out);

/* ---------- Content hook reasons (content.c; read by conformance.c, DENG-958) ---------- */

#define DE__HOOK_REASONS_MAX 16u
#define DE__HOOK_REASON_LEN  200u

struct de_backend_hook_reasons {
    u32 count;
    char text[DE__HOOK_REASONS_MAX][DE__HOOK_REASON_LEN + 1];
};

/* ---------- Hook worker (hook_worker.c, DENG-1043, DBE-R25.AC2) ---------- */

/* Why a hook call was refused. TIMEOUT, CPU and MEMORY are its limits; CRASH is a worker that
 * died (a signal, an exit) or sent a malformed reply; SANDBOX is a worker whose sandbox could not
 * be set up (the call fails closed). */
typedef enum de__hook_fault {
    DE__HOOK_FAULT_NONE = 0,
    DE__HOOK_FAULT_TIMEOUT,
    DE__HOOK_FAULT_MEMORY,
    DE__HOOK_FAULT_CPU,
    DE__HOOK_FAULT_CRASH,
    DE__HOOK_FAULT_SANDBOX,
    /* The tenant's hook lane was full or did not start the call in time (DENG-1030). Never sent
     * by a worker. */
    DE__HOOK_FAULT_BUSY
} de__hook_fault;

/* One ref a hook looked up that its snapshot did not answer (DENG-1249). */
#define DE__HOOK_LOOKUP_TYPE_MAX 32u
typedef struct de__hook_lookup_key {
    char type[DE__HOOK_LOOKUP_TYPE_MAX + 1];
    i64 item_id;
    i64 version;
} de__hook_lookup_key;

/* What one hook call answered. The worker sends `result`, `fault`, `reasons` and `misses` back;
 * `signal` is filled by the supervisor (the signal that ended a worker, or 0). `misses` are the
 * refs the hook looked up that were not in its snapshot: the server answers them and runs the
 * hook again (DENG-1249). */
typedef struct de__hook_outcome {
    de_backend_hook_result result;
    de__hook_fault fault;
    de_backend_hook_reasons reasons;
    int signal;
    u32 miss_count;
    de__hook_lookup_key misses[DE_BACKEND_CONTENT_LOOKUP_MAX];
} de__hook_outcome;

/* Runs the hook and fills `out` (result, fault, reasons). In the worker with PROCESS isolation. */
typedef void (*de__hook_body_fn)(void *user, de__hook_outcome *out);

/* A hook's answered lookups (DENG-1249): the snapshot a ctx points at. content.c fills it;
 * hook_wire.c carries it to a Windows worker (DENG-1157). */
struct de_backend_content_lookups {
    u32 count;      /* answered refs */
    bool final;     /* the last run: a ref not answered is UNAVAILABLE, not PENDING */
    u32 miss_count; /* refs looked up in this run that are not answered */
    de__hook_lookup_key keys[DE_BACKEND_CONTENT_LOOKUP_MAX];
    de_backend_item_info info[DE_BACKEND_CONTENT_LOOKUP_MAX];
    de__hook_lookup_key misses[DE_BACKEND_CONTENT_LOOKUP_MAX];
};

/* The call itself, for a worker that does not share the server's memory (Windows, DENG-1157):
 * the hook, its `user` and its inputs. The worker finds `fn` (and `user`) again by module and
 * offset, so `user` must be NULL or point into the module that holds `fn`. */
typedef struct de__hook_spec {
    de_backend_content_hook_fn fn;
    void *user;
    const de_backend_content_ctx *ctx; /* strings, bytes and the lookups snapshot */
} de__hook_spec;

typedef struct de__hook_job {
    /* The worker key: the tenant. Each call runs in one fresh worker; with lanes (DENG-1030,
     * DBE-R12.AC1) each key has its own lane, so one tenant's calls never wait on another's. */
    const char *key;
    u32 timeout_ms;    /* wall time, from the start of the hook */
    u32 cpu_ms;        /* CPU time (RLIMIT_CPU: whole seconds, rounded up) */
    u64 memory_bytes;  /* memory the worker may add over its size at the start of the hook */
    de__hook_body_fn body;
    void *user;
    /* Optional: polled while the worker runs; true kills it (the call answers CRASH, unused). */
    bool (*cancelled)(void *cancel_user);
    void *cancel_user;
    /* The call as data (DENG-1157). POSIX ignores it (fork() copies `body` and `user`); the
     * Windows worker needs it and refuses a job without it (DE__HOOK_FAULT_SANDBOX). Lives as
     * long as `user`. */
    const de__hook_spec *spec;
} de__hook_job;

/* Whether de__hook_worker_run() runs hooks out of process here. POSIX (macOS, Linux with
 * seccomp): yes. Windows: once de_backend_hook_worker_main() has run in this process. */
bool de__hook_worker_available(void);

/* Whether the worker runs any job->body (POSIX: fork() copies it) or only jobs with a spec
 * (Windows: a new process runs de__hook_exec() on the spec). */
bool de__hook_worker_runs_bodies(void);

/* Tests only. Windows: turns the out-of-process path off or back on in this process (on only
 * takes effect once de_backend_hook_worker_main() has run), so one test executable can keep
 * its other hooks in-process. POSIX: no effect. */
void de__hook_worker_set_available(bool on);

/* Runs `spec->fn` as content.c does in a worker: ctx->alloc capped at memory_bytes from
 * `parent`, timed with `clock` (NULL: de_time_now_ns()), misses noted in the snapshot. */
void de__hook_exec(const de__hook_spec *spec, u32 timeout_ms, u64 memory_bytes,
                   const de_allocator *parent, de_backend_mono_clock_fn clock, void *clock_user,
                   de__hook_outcome *out);

/* Runs job->body in a fresh sandboxed child process (no network, no files, RLIMIT_CPU, no core
 * files, no inherited descriptors) and waits for its outcome. A worker that runs past timeout_ms,
 * grows past memory_bytes (plus DE__HOOK_WORKER_HEADROOM) or past cpu_ms is killed (SIGKILL) and
 * the call answers ERROR with that fault; one that crashes answers ERROR with CRASH. The server
 * never runs the hook itself. Without de__hook_worker_available(), runs the body in-process. */
void de__hook_worker_run(const de__hook_job *job, de__hook_outcome *out);

/* The sandbox checks of the conformance hook part (conformance_sandbox.c, DENG-1066). They run
 * probe hooks in hook workers with the suite's own limits. Windows has no hook worker: every
 * verdict is SKIP there. */
enum { DE__SANDBOX_TIME = 0, DE__SANDBOX_MEMORY, DE__SANDBOX_FILES, DE__SANDBOX_NETWORK,
       DE__SANDBOX_CHECKS };
typedef enum de__sandbox_verdict_kind { DE__SANDBOX_SKIP = 0, DE__SANDBOX_PASS, DE__SANDBOX_FAIL }
    de__sandbox_verdict_kind;
typedef struct de__sandbox_verdict {
    de__sandbox_verdict_kind verdict;
    char detail[160];
} de__sandbox_verdict;
void de__conformance_sandbox_probes(const char *tenant, u32 timeout_ms, u64 memory_bytes,
                                    de__sandbox_verdict out[DE__SANDBOX_CHECKS]);

/* The heap for the body in a worker child: the C library's (fork-safe on POSIX; on Windows the
 * worker is a new process, so any heap would do). */
const de_allocator *de__hook_worker_heap(void);

/* Room for the worker's stack, page tables and runtime over the hook's memory_bytes. */
#define DE__HOOK_WORKER_HEADROOM (16ull * 1024ull * 1024ull)

/* ---------- Hook worker wire (hook_wire.c, DENG-1157) ----------
 * One protocol for every hook worker. The handshake bytes and the outcome frame are the same on
 * POSIX (a socket pair after fork()) and Windows (a named pipe to a new process):
 *   child   writes READY (or FAILED: the call fails closed);
 *   server  takes the baseline memory size, then writes GO;
 *   child   runs the hook and writes one de__hook_frame, then exits;
 *   server  checks the frame with de__hook_frame_take() (the child is untrusted).
 * A Windows worker first reads the call (a CALL request, below), since nothing is copied into
 * it. */
#define DE__HOOK_WIRE_READY  0x52u      /* 'R' */
#define DE__HOOK_WIRE_FAILED 0x46u      /* 'F' */
#define DE__HOOK_WIRE_GO     0x47u      /* 'G' */
#define DE__HOOK_WIRE_MAGIC  0x4B4F4F48u /* "HOOK" */

typedef struct de__hook_frame {
    u32 magic;
    u32 result;
    u32 fault;
    u32 count;
    char text[DE__HOOK_REASONS_MAX][DE__HOOK_REASON_LEN + 1];
    u32 miss_count; /* refs the hook looked up that its snapshot did not answer (DENG-1249) */
    de__hook_lookup_key misses[DE_BACKEND_CONTENT_LOOKUP_MAX];
} de__hook_frame;

/* Fills the frame the child sends for `o` (counts capped, the rest zero). */
void de__hook_frame_put(const de__hook_outcome *o, de__hook_frame *fr);
/* Checks a frame from the child: known values, NUL-terminated text, valid keys; the reasons run
 * through de_backend_hook_reason() again. False (and `out` unchanged) when malformed. */
bool de__hook_frame_take(const de__hook_frame *fr, de__hook_outcome *out);

/* The CALL request (Windows worker): a u32 size, then that many bytes: a de__hook_call_head,
 * the module path (module_len bytes, UTF-16LE on Windows; 0 = the executable), tenant and type
 * (each with its NUL), data, changelog, text, metadata, title, description, then lookup_count
 * keys and lookup_count answers. Both ends are the same build. */
#define DE__HOOK_CALL_MAGIC   0x4C434B48u /* "HKCL" */
#define DE__HOOK_CALL_VERSION 1u
#define DE__HOOK_CALL_MAX     (1024u * 1024u * 1024u) /* a request's bytes at most */
#define DE__HOOK_MODULE_MAX   65536u                  /* a module path's bytes at most */

enum { DE__HOOK_CALL_LOOKUPS = 1u, DE__HOOK_CALL_FINAL = 2u };

typedef struct de__hook_call_head {
    u32 magic;
    u32 version;
    u32 head_size; /* sizeof(de__hook_call_head) */
    u32 flags;     /* DE__HOOK_CALL_* */
    /* Where the hook is: its offset in a module, and that module's size and link time. */
    u64 fn_rva;
    u64 user_rva; /* 0: user is NULL; else in the same module as fn */
    u32 image_size;
    u32 image_stamp;
    /* Limits. */
    u32 timeout_ms;
    u32 cpu_ms;
    u64 memory_bytes;
    /* The ctx's numbers. */
    i64 item_id;
    i64 account_id;
    i64 version_id;
    u32 target;
    u32 lookup_count;
    /* Lengths of what follows the head. */
    u32 module_len;
    u32 tenant_len; /* with the NUL */
    u32 type_len;   /* with the NUL */
    u32 data_len;
    u32 changelog_len;
    u32 text_len;
    u32 metadata_len;
    u32 title_len;
    u32 description_len;
    u32 pad;
} de__hook_call_head;

/* A decoded CALL: `ctx` and `module` point into the request's bytes, and `ctx.lookups` (when the
 * request has them) at `lk`. */
typedef struct de__hook_call_view {
    de__hook_call_head head;
    const u8 *module;
    de_backend_content_ctx ctx;
    struct de_backend_content_lookups lk;
} de__hook_call_view;

/* Encodes the request: `head` gives the locator and the limits (the rest is filled here), `ctx`
 * the inputs. `*out` (size `*out_size`, the u32 size word first) is from `a`.
 * DE_ERR_INVALID_ARGUMENT (too large), DE_ERR_OUT_OF_MEMORY. */
de_result de__hook_call_encode(const de__hook_call_head *head, const u8 *module,
                               const de_backend_content_ctx *ctx, const de_allocator *a,
                               u8 **out, size_t *out_size);
/* Decodes the request body (the bytes after the size word) strictly: magic, version, head size,
 * lengths that add up to `n`, NUL-terminated tenant and type, at most
 * DE_BACKEND_CONTENT_LOOKUP_MAX valid keys. False when malformed. */
bool de__hook_call_decode(const u8 *buf, size_t n, de__hook_call_view *out);

/* ---------- Per-tenant hook lanes (hook_lane.c, DENG-1030, DBE-R12.AC1) ----------
 * Each tenant (job key) gets its own lane: a thread that supervises that tenant's hook calls, one
 * at a time, each in its own worker process (de__hook_worker_run). The poll thread queues a call
 * and parks the request (de__backend_request_defer), so a tenant whose hook hangs, spins, crashes
 * or grows holds only its own lane: other tenants' calls run on their own lanes at once, and the
 * poll thread keeps serving every tenant. A lane holds at most DE__HOOK_LANE_QUEUE_MAX waiting
 * calls; a call that is not started within DE__HOOK_QUEUE_WAIT_MS, or finds the queue full or no
 * free lane, answers DE__HOOK_FAULT_BUSY. A lane idle for DE__HOOK_LANE_IDLE_MS ends its thread.
 * Every allocation and free happens on the poll thread; lane threads only run calls. */
typedef struct de__hook_lanes de__hook_lanes;
typedef struct de__hook_task de__hook_task;

/* Frees a task's job->user (the call's copied inputs); on the poll thread, after the call ended. */
typedef void (*de__hook_free_fn)(void *user, void *free_user);

#define DE__HOOK_LANES_MAX      64u    /* tenants with a live lane at once */
#define DE__HOOK_LANE_QUEUE_MAX 16u    /* calls waiting on one lane */
#define DE__HOOK_QUEUE_WAIT_MS  10000u /* longest wait for a call to start */
#define DE__HOOK_LANE_IDLE_MS   30000u /* an idle lane ends its thread after this */
#define DE__HOOK_KEY_MAX        64u    /* bytes of a key, without the NUL */

de_result de__hook_lanes_create(const de_allocator *alloc, u32 tag, de__hook_lanes **out);
/* Kills every running worker, drops queued calls, joins the lanes and frees every task (the
 * caller must hold none: release them first). */
void de__hook_lanes_destroy(de__hook_lanes *l);
/* Queues `job` (copied; job->user stays the caller's until free_fn) on the lane of job->key.
 * NULL when it cannot (no memory, a key past DE__HOOK_KEY_MAX): free job->user yourself. A full
 * lane, no free lane or no thread still returns a task, already done with BUSY. */
de__hook_task *de__hook_lanes_submit(de__hook_lanes *l, const de__hook_job *job,
                                     de__hook_free_fn free_fn, void *free_user);
/* True when the call has ended (or waited past DE__HOOK_QUEUE_WAIT_MS): fills `out`. */
bool de__hook_task_poll(de__hook_task *t, de__hook_outcome *out);
/* The caller is done with `t`. A call still queued is dropped; a running one is killed. */
void de__hook_task_release(de__hook_task *t);
/* Tests only (DENG-1158): replaces the queue wait (DE__HOOK_QUEUE_WAIT_MS) of this lane set. */
void de__hook_lanes_set_queue_wait_ms(de__hook_lanes *l, u32 ms);
/* Lanes with a live thread (tests). */
u32 de__hook_lanes_live(de__hook_lanes *l);

#if !defined(_WIN32)
/* Shared by the session and hook workers in a fork()ed child: closes every descriptor but
 * `keep_fd` and stdio, makes no core files, caps open files at `max_files`, restores the default
 * crash and CPU-limit signal actions and, on Linux, sets no_new_privs and dies with its parent. */
void de__proc_sandbox_child(int keep_fd, u32 max_files);
#endif

/* ---------- Admin gate and audit hooks (server.c, DENG-957, DBE-R36, DBE-R37) ---------- */

/* Runs for an admin-scope request before the auth hook. Return false to refuse it; the hook has
 * written the response. */
typedef bool (*de__backend_admin_gate_fn)(de_backend_request *req, de_backend_response *resp,
                                          void *user);
/* Runs after the handler of every admin-scope request the gate let in (the response is written
 * or the request was refused by auth, the limiter or the handler). */
typedef void (*de__backend_admin_after_fn)(de_backend_request *req, de_backend_response *resp,
                                           void *user);
/* Sets (or with both NULL clears) the admin gate. DE_ERR_ALREADY_EXISTS when one is set. */
de_result de__backend_server_set_admin_gate(de_backend_server *srv, de__backend_admin_gate_fn before,
                                            de__backend_admin_after_fn after, void *user);
/* The request whose handler or admin gate runs on this thread; NULL outside them. The audit log
 * takes the request id and the admin reason from it. */
de_backend_request *de__backend_current_request(void);
de_backend_scope de__backend_request_scope(const de_backend_request *req);
const char *de__backend_request_route_name(const de_backend_request *req);
/* The status written so far; 500 when the handler wrote nothing. */
u16 de__backend_response_status(const de_backend_response *resp);
/* A response with a body that is not JSON (the admin web view): `content_type` up to 63 bytes. */
void de__backend_respond_text(de_backend_response *resp, u16 status, const char *content_type,
                              de_str body);

/* Audit log listing (auditlog.c): newest first, records with id < `before_id` (0 = from the
 * newest), at most `limit`; writes "records" and "next_cursor" into the open object. */
enum { DE__AUDITLOG_ALL = 0, DE__AUDITLOG_DEPLOYMENT, DE__AUDITLOG_TENANT };
de_result de__auditlog_list(de_backend_db *db, int which, de_str tenant, i64 before_id, u32 limit,
                            de_backend_jw *w);

/* ---------- Rate-limit parsers (ratelimit.c), exposed for unit tests and the fuzz target ------ */

/* The client address of a request: `peer`, or, when `peer` is trusted, the rightmost address of
 * the forwarded header `fwd` (comma-separated) that is not trusted. An entry that does not parse
 * stops the walk (the address to its right is used). `trusted` holds `count` address blocks
 * (single addresses or CIDR ranges, DENG-1021); `trust_loopback` also trusts 127.0.0.0/8 and
 * ::1. */
void de__rl_client_ip(const u8 peer[16], de_str fwd, const de__bs_net *trusted, u32 count,
                      bool trust_loopback, u8 out[16]);
/* de__rl_client_ip without the /64 bucketing of IPv6: the full client address, for the admin
 * network allow-list (DENG-957). */
void de__rl_client_addr(const u8 peer[16], de_str fwd, const de__bs_net *trusted, u32 count,
                        bool trust_loopback, u8 out[16]);

/* Parses a tenant's JSON rate config (see de_backend_ratelimit_set_tenant_json) into `out`.
 * Fields left out are 0 (they keep following the defaults). Returns DE_ERR_PARSE (not JSON, an
 * unknown key, a value that is not an integer) or DE_ERR_INVALID_ARGUMENT (an integer outside
 * 1..DE_BACKEND_RATE_MAX) with a static reason in `*reason`; never sets the error context. The
 * ceiling check is de__rl_check_config. */
de_result de__rl_parse_config(const de_allocator *alloc, de_str json, de_backend_rate_config *out,
                              const char **reason);

/* DE_OK when every set rule of `cfg` is in range and, with `ceiling` not NULL, at most the
 * ceiling rule (a set field compared field by field). Else DE_ERR_INVALID_ARGUMENT and a static
 * reason. */
de_result de__rl_check_config(const de_backend_rate_config *cfg,
                              const de_backend_rate_config *ceiling, const char **reason);

/* ---------- Auth parsers (auth.c), exposed for unit tests and the fuzz target ---------- */

typedef struct de__apple_key {
    char kid[64];
    u8 n[DE__RSA_MAX_BYTES];
    u32 n_len;
    u8 e[8];
    u32 e_len;
} de__apple_key;

#define DE__APPLE_KEYS_MAX 16u

/* Parses a JWKS document; keeps RSA "sig" keys with alg RS256 (or no alg). Returns the number
 * kept in `*count`; DE_ERR_PARSE when the document is not a JWKS. */
de_result de__auth_parse_jwks(de__barena *arena, de_str jwks, de__apple_key *keys, u32 cap,
                              u32 *count);

typedef struct de__apple_check {
    const de__apple_key *keys;
    u32 key_count;
    const char *const *audiences;
    u32 audience_count;
    i64 now;
    de_str nonce; /* {NULL,0}: not checked */
} de__apple_check;

typedef struct de__apple_claims {
    de_str sub;
    i64 exp;
    de_str nonce; /* the nonce claim, {NULL,0} when absent */
    bool unknown_kid; /* the signature's key id is not in `keys` (refetch the JWKS) */
} de__apple_claims;

/* Verifies an Apple identity token. On failure returns a static reason such as "expired",
 * "bad_signature", "wrong_audience"; NULL on success with `out` filled (strings in `arena`). */
const char *de__auth_verify_apple(de__barena *arena, de_str token, const de__apple_check *chk,
                                  de__apple_claims *out);

/* Parses a Steam Web API AuthenticateUserTicket reply. Returns NULL and the steamid (17 digits
 * at most, NUL-terminated) on result OK; else a static reason. `*banned` tells publisher bans. */
const char *de__auth_parse_steam_reply(de__barena *arena, de_str body, char steamid[24],
                                       bool *banned);

/* ---------- Tenancy hooks (DENG-949) ---------- */

/* Answers whether `account_id` holds the deployment operator role. */
typedef de_result (*de__auth_operator_fn)(i64 account_id, bool *is_operator, void *user);
/* With `fn` set, admin-scope requests need a valid access token (any tenant) of an operator;
 * without it they all get 403. */
void de__auth_set_operator_check(de_backend_auth *a, de__auth_operator_fn fn, void *user);
/* A ban in force: `banned` false when there is none or it has expired; `expires_at` is 0 for a
 * ban without an expiry (DBE-R45). */
typedef struct de__ban {
    bool banned;
    i64 expires_at;
} de__ban;
/* Answers whether `account_id` is banned in `tenant` now (DENG-951, DBE-R9.AC4, DBE-R45). */
typedef de_result (*de__auth_ban_fn)(i64 account_id, de_str tenant, de__ban *out, void *user);
/* With `fn` set, tenant-scope requests of a tenant-banned account get 403 account_banned
 * (scope tenant), except on routes with allow_banned. */
void de__auth_set_ban_check(de_backend_auth *a, de__auth_ban_fn fn, void *user);
/* Answers whether `account_id` has a deployment ban in force now (DENG-994, DBE-R45). */
typedef de_result (*de__auth_deployment_ban_fn)(i64 account_id, de__ban *out, void *user);
/* With `fn` set, tenant- and account-scope requests of a deployment-banned account get 403
 * account_banned (scope deployment), except on routes with allow_banned. */
void de__auth_set_deployment_ban_check(de_backend_auth *a, de__auth_deployment_ban_fn fn,
                                       void *user);
/* Whether the account has signed in to `tenant` (an account_tenant row). */
de_result de__auth_account_in_tenant(de_backend_auth *a, i64 account, const char *tenant,
                                     bool *found);
/* The auth module's tenant data: export writes one JSON object; purge deletes the tenant's
 * sessions and account links (the accounts themselves are deployment-wide). */
de_result de__auth_tenant_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                                 void *user);
de_result de__auth_tenant_purge(de_backend_db *db, const char *tenant, void *user);
/* One account's auth data in one tenant (the account_export_fn / account_purge_fn pair of the
 * "auth" data source): its first sign-in and sessions (ids and dates, never token hashes); the
 * purge signs it out there and drops its tenant link (DBE-R43). */
de_result de__auth_account_tenant_export(de_backend_db *db, const char *tenant, i64 account,
                                         de_backend_jw *jw, void *user);
de_result de__auth_account_tenant_purge(de_backend_db *db, const char *tenant, i64 account,
                                        bool whole, void *user);
/* Writes the "account" and "credentials" keys (provider and link date only) into the open
 * object (DBE-R44.AC1). */
de_result de__auth_account_export(de_backend_db *db, i64 account, de_backend_jw *jw);
/* Revokes every token, unlinks every credential and marks the account deleted, inside the
 * caller's transaction (DBE-R44). */
de_result de__auth_account_delete(de_backend_db *db, i64 account, i64 now);
/* Checks a tenant's JSON rate config like de_backend_ratelimit_set_tenant_json, ceiling included,
 * without applying it. */
de_result de__rl_validate_tenant_json(const de_backend_ratelimit *rl, de_str json,
                                      const char **reason);

/* Called inside the sign-in transaction, after the account's account_tenant row is written (the
 * first sign-in to the tenant, or any later one). Profiles use it to create the tenant profile
 * (DENG-950, DBE-R3). A result other than DE_OK fails the sign-in with 500. */
typedef de_result (*de__auth_join_fn)(de_backend_db *db, i64 account_id, de_str tenant, i64 now,
                                      void *user);
void de__auth_set_join_hook(de_backend_auth *a, de__auth_join_fn fn, void *user);

/* Called inside a merge's transaction (DENG-993, DBE-R42) for each tenant where the surviving
 * account `to` has no account_tenant row: moves `from`'s records there to `to`. The auth module
 * then moves the account_tenant row itself. A result other than DE_OK fails the merge. */
typedef de_result (*de__auth_merge_fn)(de_backend_db *db, const char *tenant, i64 from, i64 to,
                                       void *user);
void de__auth_set_merge_hook(de_backend_auth *a, de__auth_merge_fn fn, void *user);
/* The accounts merged into `account` and not deleted, by id (at most `cap`). */
de_result de__auth_merged_accounts(de_backend_db *db, i64 account, i64 *out, u32 cap, u32 *count);
#define DE__AUTH_MERGED_MAX 16u

/* ---------- Reflected field schemas (content.c; content metadata and profiles) ---------- */

#define DE__META_NAME_MAX 47u

typedef enum de__mkind { DE__MK_BOOL = 0, DE__MK_INT, DE__MK_NUMBER, DE__MK_STRING } de__mkind;

typedef struct de__meta_field {
    char name[DE__META_NAME_MAX + 1];
    de__mkind kind;
    u32 flags;   /* de_field_flags */
    bool ranged; /* min/max apply */
    f64 min, max;
    u32 max_len; /* DE__MK_STRING */
} de__meta_field;

struct de_type_registry;
/* The JSON Schema type name of a kind: "boolean", "integer", "number" or "string". */
const char *de__meta_kind_name(de__mkind k);
/* Derives the fields of the reflected struct `type_name` (its DE_FIELD_SERIALIZE fields of kind
 * bool, number or char[N]) into `out`. `who` starts the error messages. */
de_result de__meta_derive(const struct de_type_registry *registry, const char *type_name,
                          const char *who, de__meta_field *out, u32 cap, u32 *count,
                          u32 *version);
/* Checks the JSON object `m` against `fields`. On failure names the field and what was expected
 * ("no such field" for an undeclared one). */
bool de__meta_valid(const de__meta_field *fields, u32 count, const de_backend_json *m,
                    de_str *field, const char **expected);

/* Runs a text filter hook under the tenant's hook limits (DBE-R25) with ctx->text = `text`. True
 * when it allows the text; otherwise answers `resp` (422 `code` with the reasons, or 503) and
 * returns false. NULL `fn` allows everything. */
/* False when the text is refused (answered) or, with *deferred, when `req` is parked on the
 * tenant's hook lane (DENG-1030): return; the handler runs again and gets the outcome. */
bool de__content_filter_text(de_backend_content *c, de_backend_request *req,
                             de_backend_content_hook_fn fn, void *user, const char *tenant,
                             i64 account, de_str text, de_backend_response *resp, const char *code,
                             const char *msg, bool *deferred);
/* Owner, type and listing state of a content item of `tenant`; `*found` false when none. */
de_result de__content_item_brief(de_backend_content *c, de_str tenant, i64 id, bool *found,
                                 i64 *owner, char type[33], de_backend_listing *state);

/* ---------- Pagination (api.c) ---------- */

/* Parses "c1.<k>[.<k>...]" with exactly key_count keys. */
bool de__cursor_parse(de_str s, u32 key_count, i64 *keys);

/* ---------- Database ---------- */

/* Core schema of the server (component "core"). */
extern const de_backend_migration de__backend_core_migrations[];
extern const u32 de__backend_core_migration_count;

/* Backups (backup.c, DENG-992). The encrypted stream is driven by callbacks so the fuzz target
 * can run it from memory. read returns the bytes read (0 = end); write returns false on error. */
typedef size_t (*de__backup_read_fn)(void *user, u8 *buf, size_t cap);
typedef bool (*de__backup_write_fn)(void *user, const u8 *buf, size_t len);
de_result de__backup_encrypt(const u8 key[32], const u8 nonce[24], de__backup_read_fn rd,
                             void *rd_user, de__backup_write_fn wr, void *wr_user);
de_result de__backup_decrypt(const u8 key[32], de__backup_read_fn rd, void *rd_user,
                             de__backup_write_fn wr, void *wr_user, u64 *plain_bytes);
/* Retention: whether a backup taken at `t` survives a prune at `now`. */
bool de__backup_keep(i64 t, i64 now, u32 keep_all_hours, u32 retention_days, bool first_of_day);

/* ---------- Secrets (secrets.c, DENG-1074, DENG-1054, DBE-R31) ---------- */

/* The Windows secret-file rules run on facts gathered from the file handle, so tests can run them
 * on every host with synthetic ACLs. Each SID is classified against the process token user. */
typedef enum de__secret_sid {
    DE__SECRET_SID_OTHER = 0, /* any other account or group (Everyone, Users, CREATOR OWNER...) */
    DE__SECRET_SID_SELF,      /* the service account: the process token user */
    DE__SECRET_SID_SYSTEM,    /* NT AUTHORITY\SYSTEM */
    DE__SECRET_SID_ADMINS,    /* BUILTIN\Administrators */
} de__secret_sid;

typedef enum de__secret_ace_kind {
    DE__SECRET_ACE_ALLOW = 0, /* ACCESS_ALLOWED_ACE_TYPE */
    DE__SECRET_ACE_DENY,      /* ACCESS_DENIED_ACE_TYPE */
    DE__SECRET_ACE_OTHER,     /* object, callback or any other ACE type */
} de__secret_ace_kind;

typedef struct de__secret_ace {
    de__secret_ace_kind kind;
    de__secret_sid sid;
    u32 mask;
    bool inherit_only; /* INHERIT_ONLY_ACE: does not apply to the file itself */
} de__secret_ace;

typedef struct de__secret_acl_facts {
    bool reparse_point; /* FILE_ATTRIBUTE_REPARSE_POINT (symbolic link, junction, ...) */
    bool directory;
    bool owner_known;
    de__secret_sid owner;
    bool has_dacl; /* false for a NULL DACL, which grants everyone full access */
    const de__secret_ace *aces;
    u32 ace_count;
} de__secret_acl_facts;

/* DE_OK when the file passes: not a reparse point or directory, owned by SELF, a DACL present,
 * and every allow ACE that applies names SELF, SYSTEM or ADMINS. Deny ACEs only narrow access, so
 * they pass. Anything else fails with DE_ERR_INVALID_ARGUMENT; the message names the path and the
 * reason, never the content. */
de_result de__secret_acl_check(const char *path, const de__secret_acl_facts *f);

/* Strips trailing CR and LF (an editor or shell artefact, not part of the secret). */
u32 de__secret_trim(const u8 *buf, u32 len);

#if defined(__APPLE__)
/* Keychain read. keychain_path NULL searches the user's default keychain list; a path searches
 * only that keychain file (tests use a temporary one). Never prompts. */
de_result de__secret_keychain_read(const char *keychain_path, const char *name, u8 *out, u32 cap,
                                   u32 *len);
#endif

/* ---------- Session pool worker processes (session_worker.c, DENG-1099) ----------
 *
 * One sandboxed child process running an ONLINE de_session_host for the session pool. Calls are
 * synchronous request/reply; the events a request causes come back through de__sw_events before
 * the call returns (sends and disconnects at once, reports after the reply). A call returns
 * DE_ERR_IO when the child died or did not answer within timeout_ms (it is killed); the caller
 * then reads why with de__sw_signal()/de__sw_exit_code() and frees it. POSIX (fork) and Windows
 * (CreateProcessW of the same executable, which calls de_session_pool_worker_main(); DENG-1101). */
#include <dengine/de_session.h>

/* The entry point a plug-in's table came from (session_plugin.c). A Windows worker finds the same
 * plug-in by it in the child. */
de_session_plugin_entry_fn de__session_plugin_entry(const de_session_plugin *p);

/* Whether de__sw_start() can start worker processes here: always on POSIX; on Windows only once
 * de_session_pool_worker_main() ran in this process (the child needs it in main()). */
bool de__sw_available(void);

typedef struct de__sw de__sw;

/* A log record of the worker process (DENG-1103). `message_len` 0 is a drop report only. */
typedef struct de__sw_log {
    de_log_level level;
    u32 message_len;
    u32 dropped; /* records dropped (by the child, or here) since the last call */
    char category[32];
    char message[513]; /* control bytes replaced by '?', at most 512 bytes */
} de__sw_log;

/* Parses and checks one LOG frame payload; false for a malformed one. Also the entry point of the
 * session_worker fuzz target. */
bool de__sw_log_parse(const void *data, u32 size, de__sw_log *out);

typedef struct de__sw_events {
    de_result (*send)(void *user, u64 conn, const void *data, u32 size);
    void (*disconnect)(void *user, u64 conn);
    void (*report)(void *user, const de_session_report *report);
    /* Optional. A worker log record, or the count of dropped ones (rate limit). Runs at once (with
     * de__sw_desc.pipeline: at the sync, with the reports), in the order of the child's events.
     * Needs de__sw_desc.forward_log. */
    void (*log)(void *user, const de__sw_log *rec);
    void *user;
} de__sw_events;

typedef struct de__sw_desc {
    const de_allocator *alloc;
    /* Host settings: limits, grace, bots. Transport, tickets, report, log and clock are the
     * child's own. */
    de_session_host_desc host;
    /* Template for every session: plug-in, config, content version (and a test seed). Its
     * pointers must stay valid while the worker runs (the child gets a copy at fork; on Windows in
     * the START frame). */
    de_session_desc session;
    const char *log_dir; /* NULL = no input logs */
    const char *log_prefix;
    bool forward_log;    /* the child sends its DE_LOG records as LOG events (de__sw_events.log) */
    bool forward_clock;  /* log timestamps from each call's `now` instead of the system clock */
    u32 timeout_ms;      /* 0 = 10000 */
    u32 max_files;       /* the child's open-file cap (POSIX; ignored on Windows) */
    /* DENG-1102: de__sw_message, de__sw_disconnect and de__sw_update only write the request and
     * return DE_OK; de__sw_sync (or the next create, admit, close or stop) takes the replies, in
     * order. Their events then come back at that sync: sends and disconnects when they are read
     * (also while a write waits for socket space), reports and log records at the sync, in the
     * child's order. */
    bool pipeline;
} de__sw_desc;

de_result de__sw_start(const de__sw_desc *desc, const de__sw_events *ev, de__sw **out);
/* `config` (NULL = the template's) and `content_version` (NULL = the template's) override the
 * session template for this one session (DENG-1095). */
de_result de__sw_create(de__sw *w, u32 seats, const void *config, u32 config_size,
                        const char *content_version, i64 now, u32 *out_id);
/* Issues a host ticket for `seat`, connects `conn` and joins it with that ticket. */
de_result de__sw_admit(de__sw *w, u32 session_id, u32 seat, u64 conn, i64 now);
de_result de__sw_message(de__sw *w, u64 conn, const void *data, u32 size, i64 now);
de_result de__sw_disconnect(de__sw *w, u64 conn, i64 now);
de_result de__sw_close(de__sw *w, u32 session_id, i64 now);
de_result de__sw_update(de__sw *w, u32 dt_ms, i64 now);
/* Waits for the replies to every request written without waiting (pipeline) and runs their
 * events. DE_OK when none are outstanding; DE_ERR_IO when the child died or one reply was later
 * than timeout_ms after its request was written or the previous frame arrived. */
de_result de__sw_sync(de__sw *w);
bool de__sw_alive(const de__sw *w);
int de__sw_signal(const de__sw *w);    /* the signal that ended a dead worker, or 0 (Windows: 0) */
int de__sw_exit_code(const de__sw *w); /* its exit code (Windows: the process exit code), or -1 */
void de__sw_stop(de__sw *w);           /* asks the child to quit, waits, frees */
void de__sw_free(de__sw *w);           /* kills a live child, frees */

/* Session pool test hooks (session_pool.c): a ticket redeemer used instead of de_backend's
 * lobbies, and a fixed session seed. Set them before de_session_pool_add_tenant(). Conformance
 * and tests only. */
struct de_session_pool;
typedef de_result (*de__session_pool_redeem_fn)(void *user, const char *tenant, const char *ticket,
                                                i64 *out_lobby_id, i64 *out_account_id);
void de__session_pool_set_test_hooks(struct de_session_pool *p, de__session_pool_redeem_fn redeem,
                                     void *redeem_user, const u8 *seed);

/* conformance_crash.c: the crash_isolation check (DENG-1093). Returns a DE_BACKEND_CRASH_* value
 * and, for FAIL and SKIP, a reason in `detail`. */
enum { DE_BACKEND_CRASH_PASS = 0, DE_BACKEND_CRASH_FAIL = 1, DE_BACKEND_CRASH_SKIP = 2 };
int de_backend_conformance_crash_isolation(const de_backend_conformance_plugins_desc *d, u32 seats,
                                           char *detail, size_t cap);

/* The HTTP server of a session host service (session_service.c, DENG-1089), for tests. */
struct de_session_service;
de_backend_server *de__session_service_server(struct de_session_service *s);
/* Its session pool (DENG-1106), for tests. */
struct de_session_pool;
struct de_session_pool *de__session_service_pool(struct de_session_service *s);

#endif /* DE_BACKEND_INTERNAL_H */
