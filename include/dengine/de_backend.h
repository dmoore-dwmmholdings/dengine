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

/**
 * What kind of work a route does, for rate limits (DBE-R35). Each class has its own token buckets,
 * so for example a flood of sign-ins does not use up the search budget.
 */
typedef enum de_backend_route_class {
    DE_BACKEND_CLASS_API = 0, /**< every other route */
    DE_BACKEND_CLASS_AUTH,    /**< sign-in, refresh, credential linking */
    DE_BACKEND_CLASS_UPLOAD,
    DE_BACKEND_CLASS_SEARCH,
    DE_BACKEND_CLASS_REPORTS,
    DE_BACKEND_CLASS_LOBBY,
    DE_BACKEND_CLASS_SAVES,
    DE_BACKEND_CLASS_COUNT_
} de_backend_route_class;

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
    /** Run the handler without calling the auth hook (sign-in and refresh routes). Not for the
     * admin scope. */
    bool skip_auth;
    /** The route's rate-limit class (DBE-R35); 0 = DE_BACKEND_CLASS_API. */
    de_backend_route_class route_class;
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

/**
 * Sets (or with `fn` NULL clears) the auth hook after creation; de_backend_auth_create() uses it.
 * DE_ERR_ALREADY_EXISTS when a hook is already set.
 */
DE_API de_result de_backend_server_set_auth(de_backend_server *srv, de_backend_auth_fn fn,
                                            void *user);

/** Registers a tenant (and records it in the de_tenant table). Unknown tenants get 404. */
DE_API de_result de_backend_server_add_tenant(de_backend_server *srv,
                                              const de_backend_tenant_desc *desc);

/** One registered route, for the route audit and for docs (DBE-R34.AC2). The strings belong to
 * the server and live until it is destroyed. */
typedef struct de_backend_route_info {
    de_backend_method method;
    de_backend_scope scope;
    const char *pattern;
    const char *name;
    const char *tenant; /**< tenant scope: the one tenant served; NULL = every tenant */
    u32 max_body_bytes; /**< as declared; 0 = the tenant's limit, else limits.max_body_bytes */
    bool skip_auth;
    bool authenticated; /**< the auth hook runs before the handler (now, with the hooks set) */
    bool rate_limited;  /**< rate limits run before the handler (now, with the hooks set) */
    de_backend_route_class route_class;
} de_backend_route_info;

/** The number of routes, the built-in health route included. 0 for NULL. */
DE_API u32 de_backend_server_route_count(const de_backend_server *srv);
/** Describes route `index` (in the order added). DE_ERR_INVALID_ARGUMENT when out of range. */
DE_API de_result de_backend_server_route_info(const de_backend_server *srv, u32 index,
                                              de_backend_route_info *out);

/** A rule a route breaks (DBE-R34.AC2: every route declares auth, scope and a rate limit). */
typedef enum de_backend_audit_problem {
    /** A tenant, account or admin route with no auth hook: tenant and account routes run
     * unauthenticated, admin routes always answer 403. */
    DE_BACKEND_AUDIT_NO_AUTH = 0,
    /** The server has no rate limits (de_backend_ratelimit_create was not called). */
    DE_BACKEND_AUDIT_NO_RATE_LIMIT,
    /** A route that skips auth is not in the auth class, so it does not use the sign-in buckets
     * and does not count failed sign-ins. */
    DE_BACKEND_AUDIT_SKIP_AUTH_CLASS,
    /** A public (unauthenticated) route that is not GET. */
    DE_BACKEND_AUDIT_PUBLIC_WRITE,
    DE_BACKEND_AUDIT_COUNT_
} de_backend_audit_problem;

/** The stable name of a problem ("no_auth", "no_rate_limit", "skip_auth_class",
 * "public_write"), or "" for a bad value. */
DE_API const char *de_backend_audit_problem_name(de_backend_audit_problem p);

typedef void (*de_backend_audit_fn)(const de_backend_route_info *route,
                                    de_backend_audit_problem problem, void *user);

/**
 * Checks every route against the rules of de_backend_audit_problem and calls `fn` (may be NULL)
 * once per problem found. Run it after every route, the auth module and the rate limits are set
 * up, for example at service start and in a test; a deployment refuses to start on problems.
 * @return the number of problems; 0 means every route is authenticated (or public and read-only,
 *         or a sign-in route in the auth class), scoped and rate limited.
 */
DE_API u32 de_backend_server_audit_routes(const de_backend_server *srv, de_backend_audit_fn fn,
                                          void *user);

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

/* ---------- Authentication (DENG-939, Disegno DBE-R2) ---------- */

/*
 * de_backend_auth adds sign-in to a server: Sign in with Apple identity tokens, Steam session
 * tickets and device keys, each linked to one deployment account (DBE-R40), with the server's
 * own tokens (DBE §8): a 15-minute access token scoped to one tenant and one account, and a
 * 30-day refresh token that rotates on use. Reusing a rotated refresh token revokes its whole
 * family (DBE-R29.AC1).
 *
 * Routes (tenant routes exist for every tenant; a tenant's auth config chooses its providers):
 *   POST /v1/{tenant}/auth/apple             {"identity_token", "nonce"?}       no token needed
 *   POST /v1/{tenant}/auth/steam             {"ticket"}  (hex)                  no token needed
 *   POST /v1/{tenant}/auth/device/challenge  {}  -> {"challenge","expires_in"}  no token needed
 *   POST /v1/{tenant}/auth/device            {"public_key","challenge","signature"}
 *   POST /v1/{tenant}/auth/refresh           {"refresh_token"}                  no token needed
 *   POST /v1/{tenant}/auth/logout            revokes the caller's token family
 *   GET  /v1/{tenant}/auth/session           {"account_id","tenant","expires_at"}
 *   GET  /v1/account/credentials             the account's linked providers
 *   POST /v1/account/credentials             {"provider", ...that provider's sign-in fields}
 *   DELETE /v1/account/credentials/{id}      unlinks one (never the last)
 * A sign-in answers 200 {"account_id","created","access_token","token_type":"Bearer",
 * "expires_in","refresh_token","refresh_expires_in"}.
 *
 * Every other non-public route then needs `Authorization: Bearer <access token>` for the request's
 * tenant (account routes take a token of any tenant). Admin routes get 403 until operator roles
 * exist. Error codes: invalid_request, provider_disabled (403), invalid_credential (401),
 * provider_unavailable (503), provider_banned (403), unauthenticated, invalid_access_token,
 * token_expired, tenant_mismatch, token_revoked, invalid_refresh_token, refresh_token_reused (all
 * 401), credential_in_use and last_credential (409).
 *
 * Device keys are Monocypher EdDSA keys (BLAKE2b, crypto_eddsa_*). The device signs the bytes
 * DE_BACKEND_DEVICE_SIGN_PREFIX followed by the challenge string.
 */

typedef struct de_backend_auth de_backend_auth;

typedef enum de_backend_auth_provider {
    DE_BACKEND_AUTH_APPLE = 1u << 0,
    DE_BACKEND_AUTH_STEAM = 1u << 1,
    DE_BACKEND_AUTH_DEVICE = 1u << 2
} de_backend_auth_provider;

#define DE_BACKEND_DEVICE_SIGN_PREFIX "de_backend-device-v1:"
/** Largest reply body a fetch function may return. */
#define DE_BACKEND_FETCH_MAX 65536u

/**
 * An HTTPS GET done by the deployment (the service has no TLS client of its own). Writes up to
 * `cap` bytes of the reply body to `body`, its length to `*body_len` and the HTTP status to
 * `*status`. Returns DE_OK when a reply arrived (any status), an error when none did. The Steam URL
 * holds the publisher Web API key in its query: never log the URL. Called on the poll thread.
 */
typedef de_result (*de_backend_fetch_fn)(const char *url, char *body, size_t cap,
                                         size_t *body_len, u16 *status, void *user);

/** Wall clock in Unix seconds. */
typedef i64 (*de_backend_clock_fn)(void *user);

/** A token signing key. The first key of the list signs; every key verifies, so a new key goes
 * first and the old one stays until its tokens expire (rotation without downtime, DBE-R29). */
typedef struct de_backend_signing_key {
    const char *kid;   /**< `^[A-Za-z0-9_-]{1,32}$` */
    const u8 *secret;  /**< 32 to 64 random bytes; copied, never logged */
    u32 secret_len;
} de_backend_signing_key;

typedef struct de_backend_auth_desc {
    const de_backend_signing_key *keys; /**< at least one; at most 8 */
    u32 key_count;
    u32 access_ttl_s;  /**< 0 = 900 (15 minutes) */
    u32 refresh_ttl_s; /**< 0 = 2592000 (30 days) */
    de_backend_clock_fn clock; /**< NULL = time() */
    void *clock_user;
    de_backend_fetch_fn fetch; /**< NULL: Apple needs preloaded keys and Steam is unavailable */
    void *fetch_user;
    const char *apple_jwks_url;    /**< NULL = "https://appleid.apple.com/auth/keys" */
    u32 apple_keys_ttl_s;          /**< refetch the JWKS after this; 0 = 86400 */
    const char *steam_web_api_key; /**< the publisher key; NULL = Steam is unavailable */
    const char *steam_api_base;    /**< NULL = "https://partner.steam-api.com" */
} de_backend_auth_desc;

/**
 * Adds authentication to `srv`: applies the "auth" schema, registers the routes above and sets the
 * server's auth hook (DE_ERR_ALREADY_EXISTS when one is set). Destroy it before the server.
 */
DE_API de_result de_backend_auth_create(de_backend_server *srv, const de_backend_auth_desc *desc,
                                        de_backend_auth **out);
DE_API void de_backend_auth_destroy(de_backend_auth *auth);

/** One tenant's sign-in config (DBE-R2.AC5). A tenant with no config accepts no provider. */
typedef struct de_backend_auth_tenant_desc {
    const char *tenant;                  /**< a tenant added with de_backend_server_add_tenant */
    u32 providers;                       /**< de_backend_auth_provider bits */
    const char *const *apple_audiences;  /**< accepted `aud` values (bundle or services ids) */
    u32 apple_audience_count;
    u32 steam_app_id;
    const char *steam_identity; /**< the ticket's identity string, or NULL when none was set */
} de_backend_auth_tenant_desc;

/** Sets (or replaces) a tenant's config. */
DE_API de_result de_backend_auth_set_tenant(de_backend_auth *auth,
                                            const de_backend_auth_tenant_desc *desc);

/** Loads Apple's public keys from a JWKS document (instead of, or before, fetching them). */
DE_API de_result de_backend_auth_set_apple_keys(de_backend_auth *auth, de_str jwks_json);

/** The deployment id that every token carries (32 hex digits, made on first start). */
DE_API const char *de_backend_auth_deployment_id(const de_backend_auth *auth);

/** Who made an authenticated request. */
typedef struct de_backend_principal {
    i64 account_id;
    de_str tenant;   /**< the token's tenant */
    i64 family_id;   /**< the refresh-token family the access token belongs to */
    i64 expires_at;  /**< Unix seconds */
} de_backend_principal;

/** True and `*out` filled when the request carried a valid access token. */
DE_API bool de_backend_auth_principal(const de_backend_request *req, de_backend_principal *out);

/* ---------- Rate limits and abuse controls (DENG-940, Disegno DBE-R35) ---------- */

/*
 * de_backend_ratelimit adds token-bucket rate limits to a server. Every request is counted in
 * three buckets of its route's class: one per client IP, one per account (once the auth hook has
 * found the caller) and one per tenant. Each bucket belongs to one tenant, so one tenant's traffic
 * never uses up another tenant's buckets, and a tenant at its limit is refused before the auth
 * hook, the body parser or the handler run. Routes outside the tenant scope (account, admin and
 * public routes) share one deployment-wide set of buckets.
 *
 * A refused request gets 429 rate_limited with a Retry-After header (whole seconds) and the
 * details {"limit":"ip"|"account"|"tenant","class":"auth",...,"retry_after":<seconds>}.
 *
 * The IP and tenant buckets are checked as soon as the request head is parsed, before the body is
 * read. A route that needs auth is also refused while the client IP is out of auth-class tokens,
 * and every request the auth hook turns down costs one auth-class token, so guessing tokens on any
 * route is held to the auth limit and an IP over it never reaches token verification
 * (DBE-R35.AC1). The account bucket is checked after the auth hook accepts the request.
 *
 * Client IP: the TCP peer address. When the peer is a trusted proxy, the rightmost address of the
 * forwarded header that is not itself a trusted proxy is used. IPv6 clients are counted per /64.
 *
 * Threading: like the server, on the poll thread only.
 */

typedef struct de_backend_ratelimit de_backend_ratelimit;

/** Which bucket of a class. */
typedef enum de_backend_rate_scope {
    DE_BACKEND_RATE_IP = 0,
    DE_BACKEND_RATE_ACCOUNT,
    DE_BACKEND_RATE_TENANT,
    DE_BACKEND_RATE_SCOPE_COUNT_
} de_backend_rate_scope;

/** Largest per_minute and burst of a rule. */
#define DE_BACKEND_RATE_MAX 1000000u

/** One token bucket: it holds at most `burst` tokens and refills `per_minute` tokens a minute.
 * A request takes one token. A 0 field is "not set": it takes the value from the level above. */
typedef struct de_backend_rate_rule {
    u32 per_minute; /**< 1..DE_BACKEND_RATE_MAX */
    u32 burst;      /**< 1..DE_BACKEND_RATE_MAX */
} de_backend_rate_rule;

/** A rule for every class and bucket. Levels: built-in defaults, deployment defaults, tenant. */
typedef struct de_backend_rate_config {
    de_backend_rate_rule rules[DE_BACKEND_CLASS_COUNT_][DE_BACKEND_RATE_SCOPE_COUNT_];
} de_backend_rate_config;

/** A monotonic clock in nanoseconds (any epoch; tests drive their own). */
typedef u64 (*de_backend_mono_clock_fn)(void *user);

typedef struct de_backend_ratelimit_desc {
    /** The deployment's defaults. A 0 field takes the built-in generic default (see
     * de_backend_ratelimit_builtin_defaults). */
    de_backend_rate_config defaults;
    /** The highest value a tenant's config may set for each field; a 0 field = the deployment
     * default. So by default a tenant may only lower its limits (DBE-R30). */
    de_backend_rate_config ceiling;
    /** IP and account buckets kept in memory [65536]. When the table is full, buckets that have
     * refilled are dropped first, then the least recently used. 64 to 4194304. */
    u32 max_entries;
    /** Numeric addresses of the reverse proxies whose forwarded header is trusted. NULL (count 0)
     * = loopback addresses only, the usual setup with the proxy on the same server. */
    const char *const *trusted_proxies;
    u32 trusted_proxy_count;
    /** The forwarded header; NULL = "X-Forwarded-For". */
    const char *forwarded_header;
    de_backend_mono_clock_fn clock; /**< NULL = de_time_now_ns() */
    void *clock_user;
} de_backend_ratelimit_desc;

/** The built-in generic defaults (any game; no game-specific values). */
DE_API void de_backend_ratelimit_builtin_defaults(de_backend_rate_config *out);

/** The stable name of a class ("api", "auth", "upload", "search", "reports", "lobby", "saves"),
 * or "" for a bad value. */
DE_API const char *de_backend_route_class_name(de_backend_route_class c);

/**
 * Adds rate limits to `srv` (DE_ERR_ALREADY_EXISTS when the server has them). Can be added before
 * or after de_backend_auth_create(). Destroy it before the server.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (a bad rule, ceiling below a default, bad proxy
 *         address or entry count), DE_ERR_ALREADY_EXISTS or DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_backend_ratelimit_create(de_backend_server *srv,
                                             const de_backend_ratelimit_desc *desc,
                                             de_backend_ratelimit **out);
DE_API void de_backend_ratelimit_destroy(de_backend_ratelimit *rl);

/**
 * Sets a tenant's own rules (DBE-R35.AC2), or with `cfg` NULL returns it to the deployment
 * defaults. A 0 field keeps the default. Takes effect on the next request: the tenant's
 * buckets keep their tokens, capped at the new burst. DE_ERR_INVALID_ARGUMENT when a rule is out
 * of range or above the ceiling (nothing changes then).
 */
DE_API de_result de_backend_ratelimit_set_tenant(de_backend_ratelimit *rl, const char *tenant,
                                                 const de_backend_rate_config *cfg);

/**
 * Sets a tenant's rules from its config text (JSON), so limits change without a rebuild:
 *     {"auth": {"ip": {"per_minute": 20, "burst": 5}, "tenant": {"per_minute": 600}},
 *      "search": {"account": {"burst": 10}}}
 * Keys are class names, then "ip", "account" or "tenant", then "per_minute" and "burst". A field
 * left out keeps the default. Unknown keys are refused. `{}` returns the tenant to the defaults.
 * @return DE_OK, DE_ERR_PARSE (not JSON, unknown key, not an integer) or DE_ERR_INVALID_ARGUMENT
 *         (out of range or above the ceiling). Nothing changes on failure.
 */
DE_API de_result de_backend_ratelimit_set_tenant_json(de_backend_ratelimit *rl, const char *tenant,
                                                      de_str json);

/** The rules that apply to `tenant` (NULL = outside the tenant scope): its own, else the
 * defaults. */
DE_API de_result de_backend_ratelimit_effective(const de_backend_ratelimit *rl, const char *tenant,
                                                de_backend_rate_config *out);

/** Counters since create. */
typedef struct de_backend_ratelimit_stats {
    u64 allowed;
    u64 limited[DE_BACKEND_RATE_SCOPE_COUNT_]; /**< refusals by the bucket that refused */
    u64 auth_failures_charged;
    u64 evictions;
    u32 entries; /**< IP and account buckets in memory now */
} de_backend_ratelimit_stats;

DE_API void de_backend_ratelimit_get_stats(const de_backend_ratelimit *rl,
                                           de_backend_ratelimit_stats *out);

DE_EXTERN_C_END
#endif /* DE_BACKEND_H */
