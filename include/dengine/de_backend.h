/* de_backend.h — de_backend, the game-agnostic backend service core (DENG-938, Disegno DBE-R1).
 *
 * One C service: an HTTP/1.1 server with UTF-8 JSON requests and responses, routing under
 * `/v1/{tenant}/...`, `/v1/account/...` and `/v1/_admin/...`, request size limits and timeouts,
 * structured request logs without secrets, and SQLite storage with forward migrations. TLS ends at
 * a reverse proxy in front of the service, so the server speaks plain HTTP and, by default, listens
 * on loopback only.
 *
 * The core holds no game code. A game (a "tenant") extends it through its own routes, its tenant
 * entry and its own database migrations; the later DBE modules (auth, tenancy config, content,
 * sessions, rate limits) plug in through the same calls and through the auth hook.
 *
 * Threading: a server and everything it hands out belong to the thread that calls
 * de_backend_server_poll(). Handlers run on that thread, one at a time.
 *
 * This header is not part of dengine.h: only the backend service includes it. */
#ifndef DE_BACKEND_H
#define DE_BACKEND_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/* ---------- JSON values (strict RFC 8259, UTF-8) ---------- */

typedef enum de_backend_json_type {
    DE_BACKEND_JSON_NULL = 0,
    DE_BACKEND_JSON_FALSE,
    DE_BACKEND_JSON_TRUE,
    DE_BACKEND_JSON_NUMBER,
    DE_BACKEND_JSON_STRING,
    DE_BACKEND_JSON_ARRAY,
    DE_BACKEND_JSON_OBJECT
} de_backend_json_type;

/** A parsed JSON value. Owned by its document (or by the request); never freed on its own. */
typedef struct de_backend_json de_backend_json;

/** A parsed JSON document that owns its values. */
typedef struct de_backend_json_doc de_backend_json_doc;

/** Default and hard maximum nesting depth of a parsed document (DBE §8: depth 32). */
#define DE_BACKEND_JSON_DEPTH_DEFAULT 32u
#define DE_BACKEND_JSON_DEPTH_MAX     256u

/** Where and why a parse failed. `reason` is a static string such as "invalid_escape". */
typedef struct de_backend_json_error {
    size_t offset;      /**< byte offset of the failure in the input */
    const char *reason; /**< never NULL after a failed parse */
} de_backend_json_error;

/**
 * Parses `text` as one JSON value. Strict: no comments, no trailing commas, no leading zeros, no
 * NaN or Infinity, no duplicate object keys, no lone surrogates, valid UTF-8 only, and nothing but
 * whitespace after the value. `max_depth` 0 means DE_BACKEND_JSON_DEPTH_DEFAULT; larger than
 * DE_BACKEND_JSON_DEPTH_MAX is DE_ERR_INVALID_ARGUMENT. `allocator` NULL = de_heap_allocator().
 *
 * @return DE_OK, DE_ERR_PARSE (with `err` filled when not NULL), DE_ERR_INVALID_ARGUMENT or
 *         DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_backend_json_parse(const struct de_allocator *allocator, de_str text,
                                       u32 max_depth, de_backend_json_doc **out,
                                       de_backend_json_error *err);
DE_API void de_backend_json_doc_destroy(de_backend_json_doc *doc);
DE_API const de_backend_json *de_backend_json_doc_root(const de_backend_json_doc *doc);

/** The type of `v`. A NULL `v` (for example a missing key) reads as DE_BACKEND_JSON_NULL. */
DE_API de_backend_json_type de_backend_json_type_of(const de_backend_json *v);
/** True for DE_BACKEND_JSON_TRUE; false for anything else. */
DE_API bool de_backend_json_bool(const de_backend_json *v);
/** The number as a double; 0 when `v` is not a number. */
DE_API f64 de_backend_json_number(const de_backend_json *v);
/** True and `*out` set when `v` is an integer number (no fraction or exponent) that fits i64. */
DE_API bool de_backend_json_i64(const de_backend_json *v, i64 *out);
/** The decoded UTF-8 string (may hold U+0000); {NULL, 0} when `v` is not a string. */
DE_API de_str de_backend_json_string(const de_backend_json *v);
/** Elements of an array or members of an object; 0 for anything else. */
DE_API u32 de_backend_json_count(const de_backend_json *v);
/** Element or member value `i` of an array or object, or NULL. */
DE_API const de_backend_json *de_backend_json_at(const de_backend_json *v, u32 i);
/** Member key `i` of an object, or {NULL, 0}. */
DE_API de_str de_backend_json_key_at(const de_backend_json *v, u32 i);
/** The member of object `v` named `key` (exact bytes), or NULL. */
DE_API const de_backend_json *de_backend_json_get(const de_backend_json *v, const char *key);

/* ---------- JSON writer ---------- */

/**
 * A streaming JSON writer. Calls in the wrong order (a value where a key is due, an unbalanced
 * end, a non-finite number, a string that is not valid UTF-8) put the writer into a failed state;
 * later calls do nothing and de_backend_jw_text() reports the failure.
 */
typedef struct de_backend_jw de_backend_jw;

/** A standalone writer (for example to build a JSON column). `allocator` NULL = the heap. */
DE_API de_result de_backend_jw_create(const struct de_allocator *allocator, de_backend_jw **out);
DE_API void de_backend_jw_destroy(de_backend_jw *jw);
DE_API void de_backend_jw_object_begin(de_backend_jw *jw);
DE_API void de_backend_jw_object_end(de_backend_jw *jw);
DE_API void de_backend_jw_array_begin(de_backend_jw *jw);
DE_API void de_backend_jw_array_end(de_backend_jw *jw);
DE_API void de_backend_jw_key(de_backend_jw *jw, de_str key);
DE_API void de_backend_jw_string(de_backend_jw *jw, de_str s);
DE_API void de_backend_jw_cstr(de_backend_jw *jw, const char *s); /* NULL writes null */
DE_API void de_backend_jw_i64(de_backend_jw *jw, i64 v);
DE_API void de_backend_jw_f64(de_backend_jw *jw, f64 v);
DE_API void de_backend_jw_bool(de_backend_jw *jw, bool v);
DE_API void de_backend_jw_null(de_backend_jw *jw);
/**
 * The finished text: one complete value. DE_ERR_INVALID_ARGUMENT when the writer failed or the
 * value is not complete yet, DE_ERR_OUT_OF_MEMORY when growing failed. The view stays valid until
 * the next write or destroy.
 */
DE_API de_result de_backend_jw_text(const de_backend_jw *jw, de_str *out);

/* ---------- Storage: SQLite ---------- */

typedef struct de_backend_db de_backend_db;
typedef struct de_backend_stmt de_backend_stmt;

typedef struct de_backend_db_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    const char *path;                     /**< UTF-8 file path; NULL or ":memory:" = in memory */
    u32 busy_timeout_ms;                  /**< 0 = 5000 */
} de_backend_db_desc;

/**
 * Opens (or creates) a database. Sets WAL journaling for files, foreign keys on,
 * synchronous=NORMAL, and the busy timeout. Extension loading is not compiled in.
 */
DE_API de_result de_backend_db_open(const de_backend_db_desc *desc, de_backend_db **out);
DE_API void de_backend_db_close(de_backend_db *db);
/** Runs one or more statements without parameters (DDL, PRAGMA). */
DE_API de_result de_backend_db_exec(de_backend_db *db, const char *sql);
DE_API de_result de_backend_db_begin(de_backend_db *db); /* BEGIN IMMEDIATE */
DE_API de_result de_backend_db_commit(de_backend_db *db);
DE_API de_result de_backend_db_rollback(de_backend_db *db);
DE_API i64 de_backend_db_last_insert_id(const de_backend_db *db);
/** Rows changed by the last INSERT, UPDATE or DELETE. */
DE_API i64 de_backend_db_changes(const de_backend_db *db);

/** Compiles one statement. Parameters are numbered from 1; columns from 0. */
DE_API de_result de_backend_db_prepare(de_backend_db *db, const char *sql, de_backend_stmt **out);
DE_API void de_backend_stmt_finalize(de_backend_stmt *st);
/** Clears the bindings and rewinds the statement so it can run again. */
DE_API void de_backend_stmt_reset(de_backend_stmt *st);
DE_API de_result de_backend_stmt_bind_i64(de_backend_stmt *st, u32 index, i64 v);
DE_API de_result de_backend_stmt_bind_f64(de_backend_stmt *st, u32 index, f64 v);
DE_API de_result de_backend_stmt_bind_text(de_backend_stmt *st, u32 index, de_str v); /* copied */
DE_API de_result de_backend_stmt_bind_blob(de_backend_stmt *st, u32 index, const void *data,
                                           size_t size); /* copied */
DE_API de_result de_backend_stmt_bind_null(de_backend_stmt *st, u32 index);
/** Runs to the next row. `*has_row` is true while a row is available, false when done. A
 * constraint violation is DE_ERR_ALREADY_EXISTS; DE_ERR_BUSY when the database stayed locked. */
DE_API de_result de_backend_stmt_step(de_backend_stmt *st, bool *has_row);
DE_API bool de_backend_stmt_column_is_null(de_backend_stmt *st, u32 col);
DE_API i64 de_backend_stmt_column_i64(de_backend_stmt *st, u32 col);
DE_API f64 de_backend_stmt_column_f64(de_backend_stmt *st, u32 col);
/** Valid until the next step, reset or finalize. */
DE_API de_str de_backend_stmt_column_text(de_backend_stmt *st, u32 col);
DE_API de_str de_backend_stmt_column_blob(de_backend_stmt *st, u32 col);

/** One forward schema step of a component. Versions start at 1 and rise by 1. */
typedef struct de_backend_migration {
    u32 version;
    const char *sql; /**< one or more statements */
} de_backend_migration;

/**
 * Brings `component`'s schema to the last step of `steps` (DBE-R1.AC2). The current version is
 * kept in the table `de_schema(component, version)`; every step above it runs in its own
 * transaction together with the version update, so a failed step leaves the schema at the step
 * before it. A database whose version for `component` is newer than the last step is refused
 * with DE_ERR_VERSION_MISMATCH (an older binary never runs against a newer schema). Steps must be
 * numbered 1..count in order (DE_ERR_INVALID_ARGUMENT otherwise). `component` is a short name
 * such as "core", "auth" or a tenant's id.
 */
DE_API de_result de_backend_db_migrate(de_backend_db *db, const char *component,
                                       const de_backend_migration *steps, u32 count);
/** The schema version of `component`; 0 when it has never been migrated. */
DE_API de_result de_backend_db_schema_version(de_backend_db *db, const char *component,
                                              u32 *out);

/* ---------- HTTP server ---------- */

typedef struct de_backend_server de_backend_server;
typedef struct de_backend_request de_backend_request;
typedef struct de_backend_response de_backend_response;

typedef enum de_backend_method {
    DE_BACKEND_GET = 0,
    DE_BACKEND_POST,
    DE_BACKEND_PUT,
    DE_BACKEND_PATCH,
    DE_BACKEND_DELETE,
    DE_BACKEND_METHOD_COUNT_
} de_backend_method;

/** Where a route lives (DBE §8 path conventions). */
typedef enum de_backend_scope {
    DE_BACKEND_SCOPE_TENANT = 0, /**< /v1/{tenant}/<pattern>: one game's API */
    DE_BACKEND_SCOPE_ACCOUNT,    /**< /v1/account/<pattern>: deployment-wide account calls */
    DE_BACKEND_SCOPE_ADMIN,      /**< /v1/_admin/<pattern>: operator calls (need the auth hook) */
    DE_BACKEND_SCOPE_PUBLIC      /**< /v1/<pattern>, the first segment starting with `_` */
} de_backend_scope;

/** Request limits and timeouts. A zero field takes the default in brackets. */
typedef struct de_backend_limits {
    u32 max_header_bytes;  /**< request line and headers [16384]; over it: 431 */
    u32 max_headers;       /**< header fields [64]; over it: 431 */
    u32 max_body_bytes;    /**< route default body limit [65536]; over it: 413 */
    u32 max_json_depth;    /**< [DE_BACKEND_JSON_DEPTH_DEFAULT] */
    u32 header_timeout_ms; /**< first byte to end of headers [10000]; over it: 408 */
    u32 body_timeout_ms;   /**< end of headers to end of body [30000]; over it: 408 */
    u32 idle_timeout_ms;   /**< keep-alive wait and stalled writes [60000]; then closed */
    u32 max_connections;   /**< open connections [256]; more get 503 */
} de_backend_limits;

/** One structured request log line. Never holds headers, the query string or the body. */
typedef struct de_backend_log_line {
    const char *request_id;
    de_str method;
    de_str path;   /**< without the query string */
    de_str tenant; /**< empty outside the tenant scope */
    const char *route; /**< the route's name, or "" when no route matched */
    const char *error_code; /**< the error body's code, or "" */
    u16 status;
    u64 duration_us;
    u64 bytes_in;
    u64 bytes_out;
} de_backend_log_line;

typedef void (*de_backend_log_fn)(const de_backend_log_line *line, void *user);

/**
 * Handler of a route. Write the response with one of the de_backend_respond_* calls. A handler
 * that writes nothing (or leaves its JSON writer unbalanced) gives 500 internal_error.
 */
typedef void (*de_backend_handler_fn)(de_backend_request *req, de_backend_response *resp,
                                      void *user);

/**
 * Called before the handler of every non-public route (the extension point of DBE auth). Return
 * true to run the handler. Return false to stop: the hook should have written a response; when it
 * did not, the server sends 401 unauthenticated. With no hook, admin routes get 403 forbidden and
 * the other scopes run.
 */
typedef bool (*de_backend_auth_fn)(de_backend_request *req, de_backend_response *resp,
                                   de_backend_scope scope, void *user);

typedef struct de_backend_server_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    const char *db_path;                  /**< NULL = in-memory database */
    const char *bind_address;             /**< numeric IPv4 or IPv6; NULL = "127.0.0.1" */
    u16 port;                             /**< 0 = an ephemeral port (de_backend_server_port) */
    /** A non-loopback bind_address is refused unless this is set (the proxy is the front door). */
    bool allow_non_loopback;
    bool enable_health;                   /**< adds GET /v1/_health -> {"status":"ok"} */
    de_backend_limits limits;
    de_backend_log_fn log; /**< also logged at Info in category "backend"; NULL = log only */
    void *log_user;
    de_backend_auth_fn auth;
    void *auth_user;
} de_backend_server_desc;

/** Creates the server, opens the database and applies the core schema (component "core"). */
DE_API de_result de_backend_server_create(const de_backend_server_desc *desc,
                                          de_backend_server **out);
DE_API void de_backend_server_destroy(de_backend_server *srv);
/** The server's database, for handlers and for a game's own migrations. */
DE_API de_backend_db *de_backend_server_db(de_backend_server *srv);

typedef struct de_backend_route_desc {
    de_backend_method method;
    de_backend_scope scope;
    /** Segments after the scope prefix, `{name}` for a parameter: "profiles/{id}". A public
     * route's first segment starts with `_` (and is not `_admin`). */
    const char *pattern;
    u32 max_body_bytes; /**< 0 = the tenant's limit, else limits.max_body_bytes */
    de_backend_handler_fn handler;
    void *user;
    const char *name; /**< for logs; NULL = the pattern */
    /** Tenant scope only: the one tenant this route serves; NULL = every tenant. A tenant's own
     * route wins over a shared route of the same shape. */
    const char *tenant;
} de_backend_route_desc;

/** Adds a route. A second route with the same method, scope, tenant and shape is
 * DE_ERR_ALREADY_EXISTS. */
DE_API de_result de_backend_server_add_route(de_backend_server *srv,
                                             const de_backend_route_desc *desc);

typedef struct de_backend_tenant_desc {
    const char *id;     /**< `^[a-z][a-z0-9_-]{1,31}$`, not "account" */
    u32 max_body_bytes; /**< default body limit of this tenant's routes; 0 = the server's */
    void *user;         /**< returned by de_backend_request_tenant_user() */
} de_backend_tenant_desc;

/** Registers a tenant (and records it in the de_tenant table). Unknown tenants get 404. */
DE_API de_result de_backend_server_add_tenant(de_backend_server *srv,
                                              const de_backend_tenant_desc *desc);

/** Binds and listens. DE_ERR_NETWORK when the address is taken or invalid. */
DE_API de_result de_backend_server_listen(de_backend_server *srv);
/** The bound port (after listen), or 0. */
DE_API u16 de_backend_server_port(const de_backend_server *srv);
/** Waits up to `timeout_ms` for socket activity, then serves what is ready and enforces the
 * timeouts. 0 does not wait. */
DE_API de_result de_backend_server_poll(de_backend_server *srv, u32 timeout_ms);
/** Open client connections. */
DE_API u32 de_backend_server_connection_count(const de_backend_server *srv);

/* ---------- Requests ---------- */

DE_API de_backend_server *de_backend_request_server(de_backend_request *req);
DE_API de_backend_method de_backend_request_method(const de_backend_request *req);
DE_API de_str de_backend_request_path(const de_backend_request *req); /* no query string */
DE_API de_str de_backend_request_tenant(const de_backend_request *req);
DE_API void *de_backend_request_tenant_user(const de_backend_request *req);
/** A `{name}` segment, percent-decoded; {NULL, 0} when the route has no such parameter. */
DE_API de_str de_backend_request_param(const de_backend_request *req, const char *name);
/** The first query parameter `name`, percent-decoded (`+` is a space); {NULL, 0} when absent. */
DE_API de_str de_backend_request_query(const de_backend_request *req, const char *name);
/** A header value (case-insensitive name); {NULL, 0} when absent. */
DE_API de_str de_backend_request_header(const de_backend_request *req, const char *name);
DE_API de_str de_backend_request_body(const de_backend_request *req);
/** "req_" and 16 hex digits; also sent as X-Request-Id and in error bodies. */
DE_API const char *de_backend_request_id(const de_backend_request *req);
/**
 * Parses the body as JSON (the server's depth limit). On failure writes 400 invalid_json (or
 * 415 unsupported_media_type when the Content-Type is not application/json) to `resp` and
 * returns DE_ERR_PARSE; the handler should just return.
 */
DE_API de_result de_backend_request_json(de_backend_request *req, de_backend_response *resp,
                                         const de_backend_json **out);
/** Request-lifetime memory; freed after the response is sent. NULL when out of memory. */
DE_API void *de_backend_request_alloc(de_backend_request *req, size_t size);

/* ---------- Responses ---------- */

/** A JSON body written by hand. `json` is sent as is (the handler vouches it is valid). */
DE_API void de_backend_respond_json(de_backend_response *resp, u16 status, de_str json);
/**
 * The JSON body is written with the returned writer (owned by the response). Write exactly one
 * value. Starts the response over if one was already written.
 */
DE_API de_backend_jw *de_backend_respond_writer(de_backend_response *resp, u16 status);
/** 204 or another status without a body. */
DE_API void de_backend_respond_empty(de_backend_response *resp, u16 status);
/**
 * The DBE error body: `{"error":{"code","message","request_id","details"}}`. `code` is a stable
 * snake_case string; `details_json` is an object written as is, or {NULL, 0} for `{}`.
 */
DE_API void de_backend_respond_error(de_backend_response *resp, u16 status, const char *code,
                                     const char *message, de_str details_json);
/**
 * Adds a response header. Refuses (DE_ERR_INVALID_ARGUMENT) names that are not tokens, values
 * with CR, LF or NUL, and the headers the server owns (Content-Length, Content-Type, Connection,
 * Transfer-Encoding, X-Request-Id).
 */
DE_API de_result de_backend_response_header(de_backend_response *resp, const char *name,
                                            const char *value);

DE_EXTERN_C_END
#endif /* DE_BACKEND_H */
