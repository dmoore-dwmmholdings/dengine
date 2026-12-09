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
/** Default caps on one value of a request body (DBE-R30, DENG-1025); see de_backend_limits.
 * Strings: 8 MiB of decoded bytes, enough for the largest save (4 MiB) as base64url. */
#define DE_BACKEND_JSON_STRING_DEFAULT  8388608u
#define DE_BACKEND_JSON_ARRAY_DEFAULT   65536u
#define DE_BACKEND_JSON_MEMBERS_DEFAULT 8192u
/** Default cap on the values in one whole request body, the root included (DENG-1149). A value
 * costs about 80 bytes of request arena, so this bounds one body's tree to about 20 MiB even when
 * a tenant raises max_body_bytes to 64 MiB. A 64 KiB body cannot reach it. */
#define DE_BACKEND_JSON_VALUES_DEFAULT 262144u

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
 * This call has no per-value caps and accepts "\u0000": it is for trusted text (stored rows,
 * configuration). Request bodies go through de_backend_request_json, which applies the caps.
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
/** Writes a parsed value as is (DBE-R24 content metadata). NULL writes null. */
DE_API void de_backend_jw_value(de_backend_jw *jw, const de_backend_json *v);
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
    /* Caps on one value of a JSON request body (DBE-R30, DENG-1025), checked before the parser
     * allocates for it. Over a cap, de_backend_request_json answers 400 invalid_json with the
     * reason in details. A body string or key holding "\u0000" is always refused the same way
     * (reason "nul_in_string"). */
    u32 max_json_string_bytes; /**< decoded bytes of one string or key
                                    [DE_BACKEND_JSON_STRING_DEFAULT]; reason "string_too_long" */
    u32 max_json_array_len;    /**< elements of one array [DE_BACKEND_JSON_ARRAY_DEFAULT];
                                    reason "too_many_elements" */
    u32 max_json_members;      /**< members of one object [DE_BACKEND_JSON_MEMBERS_DEFAULT];
                                    reason "too_many_members" */
    u32 max_json_values;       /**< values in the whole body, the root included: every element
                                    and member value, not keys [DE_BACKEND_JSON_VALUES_DEFAULT];
                                    reason "too_many_values" (DENG-1149) */
} de_backend_limits;

/**
 * One tenant's JSON request-body caps (DENG-1149, DBE-R30: "overridable per tenant only
 * downward"). A zero field keeps the server's limit. A non-zero field applies only when it is
 * lower than the server's de_backend_limits value; a higher one is clamped to the server's, so a
 * tenant can never raise a JSON limit.
 */
typedef struct de_backend_json_caps {
    u32 max_depth;        /**< lowers limits.max_json_depth */
    u32 max_string_bytes; /**< lowers limits.max_json_string_bytes */
    u32 max_array_len;    /**< lowers limits.max_json_array_len */
    u32 max_members;      /**< lowers limits.max_json_members */
    u32 max_values;       /**< lowers limits.max_json_values */
} de_backend_json_caps;

/** One structured request log line. Never holds headers, the query string or the body. */
typedef struct de_backend_log_line {
    const char *request_id;
    de_str method;
    de_str path;   /**< without the query string */
    de_str tenant; /**< empty outside the tenant scope */
    const char *route; /**< the route's name, or "" when no route matched */
    const char *error_code; /**< the error body's code, or "" */
    u16 status; /**< 499 (error_code "client_closed"): the client left while its request was
                     parked on a hook call or an auth fetch; nothing was sent (DENG-1154) */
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
    /** Adds GET /v1/_health for the reverse proxy and service checks (DBE-R46): 200
     * {"status":"ok","uptime_s":N} when the database can be read, else 503 `unavailable`. */
    bool enable_health;
    /** Adds GET /v1/_api: the API spec (OpenAPI 3.1 JSON) made from the route table at request
     * time, so the published spec and the routes cannot differ (DBE-R27.AC2). */
    bool enable_api_spec;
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
     * route's first segment starts with `_` (and is not `_admin`). An account-scope route may use
     * "" for `/v1/account` itself. */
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
    /** Let a banned account in (DBE-R45.AC4): only for the account's own export and deletion
     * routes. Every other route answers a banned account 403 account_banned. */
    bool allow_banned;
    /** Tenant scope only: the id of the service whose service token (DENG-1035) this route
     * takes, for example "session-host". The route then accepts that token for its own tenant
     * and nothing else: player and operator tokens are refused. NULL = a normal route, which
     * refuses service tokens. Not with skip_auth. */
    const char *service;
    /** The route's rate-limit class (DBE-R35); 0 = DE_BACKEND_CLASS_API. */
    de_backend_route_class route_class;
    /** A deprecated route: the date it goes away, as an HTTP date (IMF-fixdate, for example
     * "Sun, 06 Jun 2027 00:00:00 GMT"). Every response then carries a `Sunset` header and the API
     * spec marks the route deprecated (DBE-R27; give at least 6 months' notice). NULL = current. */
    const char *sunset;
} de_backend_route_desc;

/** Adds a route. A second route with the same method, scope, tenant and shape is
 * DE_ERR_ALREADY_EXISTS. */
DE_API de_result de_backend_server_add_route(de_backend_server *srv,
                                             const de_backend_route_desc *desc);

typedef struct de_backend_tenant_desc {
    const char *id;     /**< `^[a-z][a-z0-9_-]{1,31}$`, not "account" */
    u32 max_body_bytes; /**< default body limit of this tenant's routes; 0 = the server's */
    void *user;         /**< returned by de_backend_request_tenant_user() */
    de_backend_json_caps json; /**< downward-only JSON caps of this tenant's requests; zero = the
                                    server's limits (DENG-1149) */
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

/** A tenant's lifecycle state (DENG-949, DBE-R11). */
typedef enum de_backend_tenant_state {
    DE_BACKEND_TENANT_ACTIVE = 0,
    DE_BACKEND_TENANT_SUSPENDED /**< its routes answer 503 tenant_suspended */
} de_backend_tenant_state;

/**
 * Changes a tenant's body limit, JSON caps and user pointer while the server runs (no restart).
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT or DE_ERR_NOT_FOUND.
 */
DE_API de_result de_backend_server_update_tenant(de_backend_server *srv,
                                                 const de_backend_tenant_desc *desc);
/** Suspends or resumes a tenant. Requests already past the head get the new state too.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT or DE_ERR_NOT_FOUND. */
DE_API de_result de_backend_server_set_tenant_state(de_backend_server *srv, const char *id,
                                                    de_backend_tenant_state state);
/**
 * Removes a tenant and its de_tenant row: its routes answer 404 tenant_not_found from the next
 * request (a request already reading its body gets 404 too). Its data in other tables belongs to
 * the modules that wrote it; de_backend_tenancy removes it (DBE-R11). The tenant can be added
 * again later. @return DE_OK, DE_ERR_INVALID_ARGUMENT, DE_ERR_NOT_FOUND or a database error.
 */
DE_API de_result de_backend_server_remove_tenant(de_backend_server *srv, const char *id);

/** One registered tenant. `id` belongs to the server and stays valid until destroy. */
typedef struct de_backend_tenant_info {
    const char *id;
    de_backend_tenant_state state;
    u32 max_body_bytes;
    void *user;
    /** 1-based, grows with each tenant added and is never reused: a stable paging key. */
    u32 order;
    de_backend_json_caps json; /**< as given (before clamping to the server's limits) */
} de_backend_tenant_info;

/** The number of tenants (removed ones are not counted). */
DE_API u32 de_backend_server_tenant_count(const de_backend_server *srv);
/** Tenant `index` (0 .. count-1, in the order they were added). */
DE_API de_result de_backend_server_tenant_info(const de_backend_server *srv, u32 index,
                                               de_backend_tenant_info *out);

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
    const char *service; /**< the service id whose token the route takes; NULL = none */
    bool authenticated; /**< the auth hook runs before the handler (now, with the hooks set) */
    bool rate_limited;  /**< rate limits run before the handler (now, with the hooks set) */
    de_backend_route_class route_class;
    const char *sunset; /**< the Sunset date of a deprecated route; NULL = current */
} de_backend_route_info;

/** The number of routes, the built-in health route included. 0 for NULL. */
DE_API u32 de_backend_server_route_count(const de_backend_server *srv);
/** Describes route `index` (in the order added). DE_ERR_INVALID_ARGUMENT when out of range. */
DE_API de_result de_backend_server_route_info(const de_backend_server *srv, u32 index,
                                              de_backend_route_info *out);

/** The lowercase HTTP method name ("get", "post", ...), or "" for a bad value. */
DE_API const char *de_backend_method_name(de_backend_method m);

/**
 * Writes the API spec of every registered route as one OpenAPI 3.1 JSON object (DBE-R27.AC2):
 * paths (`/v1/{tenant}/...`, `/v1/account/...`, `/v1/_admin/...`), parameters, bearer security,
 * the error schema as every operation's default response, and per operation the extensions
 * `x-route-name`, `x-tenants`, `x-rate-class`, `x-max-body-bytes`, and for a deprecated route
 * `deprecated` and `x-sunset`. The spec is made from the route table, so it cannot differ from it.
 * GET /v1/_api serves it when de_backend_server_desc.enable_api_spec is set.
 */
DE_API de_result de_backend_server_api_spec(const de_backend_server *srv, de_backend_jw *w);

/* ---------- Pagination (DBE-R28) ---------- */

/** Most keys a cursor holds. */
#define DE_BACKEND_CURSOR_MAX_KEYS 4

/**
 * A page request: `limit` (1 or more, default when absent, more than max is max) and an opaque
 * keyset `cursor` that holds the sort keys of the last item of the previous page. A keyset
 * cursor gives no duplicates and no skips when items are added between pages (DBE-R28.AC1).
 */
typedef struct de_backend_page {
    u32 limit;
    bool has_cursor;
    u32 key_count;
    i64 keys[DE_BACKEND_CURSOR_MAX_KEYS];
} de_backend_page;

/**
 * Reads `limit` and `cursor` from the query. A bad limit or cursor writes 400 invalid_limit or
 * invalid_cursor to `resp` and returns DE_ERR_INVALID_ARGUMENT; the handler should just return.
 * A cursor must hold exactly `key_count` keys.
 */
DE_API de_result de_backend_page_read(de_backend_request *req, de_backend_response *resp,
                                      u32 default_limit, u32 max_limit, u32 key_count,
                                      de_backend_page *out);
/** Writes `"next_cursor":"<cursor>"` (the keys of the last item sent), or `"next_cursor":null`
 * when `more` is false. Call it inside the response object. */
DE_API void de_backend_page_write_next(de_backend_jw *w, bool more, const i64 *keys,
                                       u32 key_count);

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
/** The `index`th query parameter (0-based), percent-decoded. False past the last one. */
DE_API bool de_backend_request_query_at(const de_backend_request *req, u32 index, de_str *name,
                                        de_str *value);
/** A header value (case-insensitive name); {NULL, 0} when absent. */
DE_API de_str de_backend_request_header(const de_backend_request *req, const char *name);
DE_API de_str de_backend_request_body(const de_backend_request *req);
/** "req_" and 16 hex digits; also sent as X-Request-Id and in error bodies. */
DE_API const char *de_backend_request_id(const de_backend_request *req);
/**
 * Parses the body as JSON under the server's JSON limits, each lowered (never raised) by the
 * request tenant's de_backend_json_caps (DENG-1149). On failure writes 400 invalid_json (or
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
 *   POST /v1/{tenant}/auth/apple/nonce       {}  -> {"nonce","expires_in"}      no token needed
 *   POST /v1/{tenant}/auth/apple             {"identity_token","nonce"}         no token needed
 *   POST /v1/{tenant}/auth/steam             {"ticket"}  (hex)                  no token needed
 *   POST /v1/{tenant}/auth/device/challenge  {}  -> {"challenge","expires_in"}  no token needed
 *   POST /v1/{tenant}/auth/device            {"public_key","challenge","signature"}
 *   POST /v1/{tenant}/auth/refresh           {"refresh_token"}                  no token needed
 *   POST /v1/{tenant}/auth/logout            revokes the caller's token family
 *   GET  /v1/{tenant}/auth/session           {"account_id","tenant","expires_at"}
 *   GET  /v1/account/credentials             the account's linked providers
 *   POST /v1/account/credentials             {"provider", ...that provider's sign-in fields,
 *                                            "merge"?: true}
 *   DELETE /v1/account/credentials/{id}      unlinks one (never the last)
 * A sign-in answers 200 {"account_id","created","access_token","token_type":"Bearer",
 * "expires_in","refresh_token","refresh_expires_in"}. A banned account still signs in, and the
 * answer adds "banned":{"scope":"tenant"|"deployment","expires_at":<unix s>|null}; its tokens reach
 * only its own export and deletion and logout (DBE-R45.AC4).
 *
 * Every other non-public route then needs `Authorization: Bearer <access token>` for the request's
 * tenant (account routes take a token of any tenant); a valid token of another tenant gets 403
 * tenant_mismatch (DBE-R10.AC2). Admin routes get 403 unless de_backend_tenancy gives operator
 * roles, then 403 operator_required for any account that is not an operator. Error codes:
 * invalid_request, provider_disabled (403), invalid_credential (401), provider_unavailable (503),
 * provider_banned (403), unauthenticated, invalid_access_token, token_expired, token_revoked,
 * invalid_refresh_token, refresh_token_reused (all 401), tenant_mismatch (403), credential_in_use,
 * last_credential, operator_account and merge_limit (409), account_banned (403, details
 * {"scope":"tenant"|"deployment","expires_at":<unix s>|null}; DBE-R45).
 *
 * Linked credentials and merges (DENG-993, DBE-R40, DBE-R42): one account store serves every
 * tenant of the deployment, and a credential belongs to one account. Linking a credential that
 * another account owns answers 409 credential_in_use and changes nothing; its details are
 * {"merge_possible":true,"conflicts":[tenant...]}. The same request with "merge": true merges that
 * account into the caller's: the caller's token proves the one account and the freshly verified
 * credential proves the other. Every credential of the other account moves to the caller, its
 * sessions are revoked, and in every tenant only the other account used its data moves over. In a
 * tenant both accounts used ("conflicts"), the caller's data stays in use and the other account's
 * data is kept, still covered by the caller's export and deletion. Refused for an operator
 * account (409 operator_account), an account banned in any tenant (403 account_banned) and past
 * 16 merged accounts (409 merge_limit). The reply is 200 {"id","provider","linked_at","merged":
 * {"account_id","moved":[tenant...],"conflicts":[tenant...]}}. Link, unlink and merge each write
 * an auth audit record and an audit-log record.
 *
 * Sign in with Apple needs a server nonce (DENG-1006): the client asks auth/apple/nonce, passes
 * the lowercase hex SHA-256 of the nonce (or the nonce itself) as the Apple request's nonce, and
 * sends the nonce back with the identity token. A nonce is single use, valid for 120 s and only
 * in the tenant that issued it; otherwise 401 invalid_credential. Linking an Apple credential
 * takes a nonce of the access token's tenant the same way.
 *
 * Device keys are Monocypher EdDSA keys (BLAKE2b, crypto_eddsa_*). The device signs the bytes
 * DE_BACKEND_DEVICE_SIGN_PREFIX followed by the challenge string.
 */

typedef struct de_backend_auth de_backend_auth;

typedef enum de_backend_auth_provider {
    DE_BACKEND_AUTH_APPLE = 1u << 0,
    DE_BACKEND_AUTH_STEAM = 1u << 1,
    DE_BACKEND_AUTH_DEVICE = 1u << 2,
    DE_BACKEND_AUTH_DEV = 1u << 3 /**< dev mode only: sign in by user name (DBE-R26) */
} de_backend_auth_provider;

#define DE_BACKEND_DEVICE_SIGN_PREFIX "de_backend-device-v1:"
/** Largest reply body a fetch function may return. */
#define DE_BACKEND_FETCH_MAX 65536u

/**
 * An HTTPS GET done by the deployment (the service has no TLS client of its own). Writes up to
 * `cap` bytes of the reply body to `body`, its length to `*body_len` and the HTTP status to
 * `*status`. Returns DE_OK when a reply arrived (any status), an error when none did. The Steam URL
 * holds the publisher Web API key in its query: never log the URL.
 *
 * Called on an auth worker thread, never on the poll thread (DENG-1005): up to 4 calls can run at
 * once, so the function and `user` must be thread-safe. A request waiting on a fetch is answered
 * 503 after de_backend_auth_desc.fetch_timeout_ms; de_backend_auth_destroy() waits for calls in
 * progress to return, so a fetch function must itself time out. A request whose client closes the
 * connection while it waits stops waiting (logged 499 client_closed, DENG-1154); a fetch already
 * running still runs to its end, and its result is dropped when no other request waits for it.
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
    u32 fetch_timeout_ms; /**< a request waits this long for a fetch, then gets 503; 0 = 10000 */
    /** Registers POST auth/dev and lets tenants enable DE_BACKEND_AUTH_DEV. Set only by dev mode
     * (de_backend_dev_create); a tenant config must also say environment "dev" (DBE-R26.AC3). */
    bool allow_dev_provider;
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

/** Drops a tenant's sign-in config (the tenant then accepts no provider). DE_OK when it had
 * none. */
DE_API de_result de_backend_auth_remove_tenant(de_backend_auth *auth, const char *tenant);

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

/** Id of the session host service in service tokens and routes. */
#define DE_BACKEND_SERVICE_SESSION_HOST "session-host"

/**
 * Mints a service token (DENG-1035): a signed credential for a service in another process, such
 * as the session host. It is signed with the first signing key (so key rotation applies), has its
 * own "des1." prefix and a "svc" type, and carries the service id, one tenant and an expiry.
 * Only routes declared with de_backend_route_desc.service accept it. `ttl_s` 0 = 30 days, at
 * most 365 days. `out` receives a NUL-terminated token of at most 512 bytes. Operators get one
 * through POST /v1/_admin/service-tokens {"service","tenant","ttl_s"?}. Never log the token.
 * DE_ERR_INVALID_ARGUMENT for a bad id or ttl, or a buffer under 512 bytes.
 */
DE_API de_result de_backend_auth_mint_service_token(de_backend_auth *auth, const char *service,
                                                    const char *tenant, u32 ttl_s, char *out,
                                                    size_t cap);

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
    /** The reverse proxies whose forwarded header is trusted: numeric addresses ("10.0.0.5",
     * "2001:db8::7") or CIDR ranges ("10.0.0.0/8", "fd00::/8") for a load-balancer pool
     * (DENG-1021). A range must have no bits set past its prefix ("10.0.0.1/8" is refused).
     * NULL (count 0) = loopback addresses only, the usual setup with the proxy on the same
     * server. At most 256. */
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

/* ---------- Secret files and the OS secret store (DENG-956, DBE-R31) ---------- */

/**
 * Reads a secret (a signing key, an admin token) from a file that only the service account can
 * read. Refuses (DE_ERR_INVALID_ARGUMENT) a symbolic link, a file that is not regular, a file
 * not owned by the effective user, or one with any group or other permission bits (use mode
 * 600), so the service will not start on a leaky deployment. Writes at most `cap` bytes to `out`
 * and the length to `*len`, without trailing newlines. Errors name the path, never the content.
 * On Windows (DENG-1074) the file must not be a reparse point (link or junction), its owner must
 * be the process token user (the service account), and its DACL must be present and grant access
 * only to that account, SYSTEM and Administrators (deny entries are allowed); anything else is
 * refused with DE_ERR_INVALID_ARGUMENT. DE_ERR_NOT_FOUND when the file does not exist.
 */
DE_API de_result de_backend_secret_file_read(const char *path, u8 *out, u32 cap, u32 *len);

/**
 * Reads a secret from the OS secret store (DENG-1054, Disegno DBE-R31), the alternative to a
 * secret file. `name` is the item: on macOS the Keychain generic password whose service is
 * `name`; on Windows the Credential Manager generic credential whose target is `name` (UTF-16LE
 * ASCII text, as cmdkey stores it, is narrowed to its ASCII bytes); on Linux the libsecret item
 * with the attribute `service` = `name`. The store is the service account's own. It never shows
 * a prompt: a locked store or an item that needs approval fails with DE_ERR_IO. Returns
 * DE_ERR_NOT_FOUND when there is no such item, DE_ERR_INVALID_ARGUMENT when it is empty or larger
 * than `cap`, and DE_ERR_UNSUPPORTED on a platform without a store (Linux built without
 * libsecret-1). Writes the length to `*len`, without trailing newlines. Errors name the item,
 * never the content.
 */
DE_API de_result de_backend_secret_store_read(const char *name, u8 *out, u32 cap, u32 *len);

/* ---------- Service hosting (DENG-995, Disegno DBE-R46) ---------- */

/*
 * de_backend, the hook workers and the session host pools run as OS services that restart on
 * failure. de_backend_service_run() is the one process loop they share: it starts the process's
 * work, calls `tick` until a stop is asked for (SIGTERM or SIGINT on POSIX; the service control
 * manager's stop or shutdown, or Ctrl+C, on Windows), then stops it. On Windows it connects to
 * the service control manager when the process was started as a service and runs as a console
 * program otherwise. The stop flag is process-wide: run one service loop per process.
 *
 * A start or tick that fails ends the run with that error, and the process should exit with a
 * non-zero code: the service manager then restarts it (see de_backend_service_recovery). Writes
 * that were committed before a crash survive it: the database runs in WAL mode, which keeps every
 * committed transaction when the process dies (DBE-R46.AC1).
 */

/** Delay before the service manager restarts a failed service. With the start time of the
 * process it stays inside DE_BACKEND_SERVICE_RESTORE_BUDGET_MS (DBE-R46). */
#define DE_BACKEND_SERVICE_RESTART_DELAY_MS 5000u
/** A crashed service must serve again within this time (DBE-R46: under 30 seconds). */
#define DE_BACKEND_SERVICE_RESTORE_BUDGET_MS 30000u

/** What the service manager does when the service fails. */
typedef struct de_backend_service_recovery {
    /** Delay before the first, second and later restarts; 0 = no restart for that failure. */
    u32 restart_delay_ms[3];
    /** Seconds without a failure after which the failure count goes back to 0. */
    u32 reset_period_s;
} de_backend_service_recovery;

/** The generic recovery policy: restart after DE_BACKEND_SERVICE_RESTART_DELAY_MS on every
 * failure, failure count reset after one day. */
DE_API void de_backend_service_default_recovery(de_backend_service_recovery *out);

typedef struct de_backend_service_desc {
    /** The service name, `^[A-Za-z0-9_.-]{1,64}$` (the name it was installed under on Windows). */
    const char *name;
    /** Starts the work (open the database, listen). Required. */
    de_result (*start)(void *user);
    /** Does one round of work, waiting up to `timeout_ms` (for example de_backend_server_poll).
     * Required. */
    de_result (*tick)(void *user, u32 timeout_ms);
    /** Stops the work and frees it. Called once after a successful start, also when a tick
     * failed. May be NULL. */
    void (*stop)(void *user);
    void *user;
    /** Longest wait in one tick, so a stop is seen in time [250]; at most 1000. */
    u32 tick_ms;
} de_backend_service_desc;

/**
 * Runs the service until a stop is asked for. Returns DE_OK after a clean stop, the start or tick
 * error otherwise, DE_ERR_INVALID_ARGUMENT for a bad desc and DE_ERR_BUSY when a run is already
 * going on in this process. Installs the stop handlers for the run and restores the previous
 * ones after it.
 */
DE_API de_result de_backend_service_run(const de_backend_service_desc *desc);
/** Asks the running service loop to stop after its current tick. Async-signal-safe. */
DE_API void de_backend_service_request_stop(void);
/** True when a stop was asked for in the current run. */
DE_API bool de_backend_service_stop_requested(void);

typedef struct de_backend_service_install_desc {
    const char *name;         /**< service name, as for de_backend_service_desc */
    const char *display_name; /**< NULL = name */
    const char *description;  /**< NULL = none */
    /** Absolute path of the executable and its arguments (one string, quoted as needed). The
     * service command line is `"<exe_path>" <arguments>`. */
    const char *exe_path;
    const char *arguments;
    /** The account; NULL = the virtual account `NT SERVICE\<name>` (no password, its own ACLs). */
    const char *account;
    const de_backend_service_recovery *recovery; /**< NULL = de_backend_service_default_recovery */
} de_backend_service_install_desc;

/**
 * Windows: installs the service with automatic (delayed) start and sets its recovery actions,
 * which also apply when the process exits with an error without crashing. Needs an
 * administrator. DE_ERR_ALREADY_EXISTS when the name is taken. Other platforms:
 * DE_ERR_UNSUPPORTED (use a systemd unit with Restart=on-failure, see the runbook).
 */
DE_API de_result de_backend_service_install(const de_backend_service_install_desc *desc);
/** Windows: changes an installed service's executable and arguments (upgrade and rollback switch
 * between release folders this way) and re-applies the recovery actions. Other platforms:
 * DE_ERR_UNSUPPORTED. */
DE_API de_result de_backend_service_reconfigure(const de_backend_service_install_desc *desc);
/** Windows: removes a stopped service. DE_ERR_NOT_FOUND when it does not exist. Other
 * platforms: DE_ERR_UNSUPPORTED. */
DE_API de_result de_backend_service_uninstall(const char *name);

/* ---------- Multi-tenancy (DENG-949, Disegno DBE-R10, DBE-R11, DBE-R12, DBE-R41) ---------- */

/*
 * de_backend_tenancy runs the tenants of one deployment from their config files: an operator adds,
 * updates, suspends or removes a tenant through the admin routes (and the `de-backend-admin` CLI)
 * with no rebuild and no restart. A config is checked as a whole first; an invalid one is refused
 * with a list of errors and changes nothing.
 *
 * Config (JSON; unknown keys are errors):
 *   {"id": "cards", "version": 1, "max_body_bytes": 1048576, "environment": "production",
 *    "auth": {"providers": ["apple", "steam", "device"], "apple_audiences": ["com.x.cards"],
 *             "steam_app_id": 480, "steam_identity": "cards"},
 *    "rate_limits": {...as de_backend_ratelimit_set_tenant_json...},
 *    "json_limits": {"max_depth": 16, "max_string_bytes": 65536, "max_array_len": 1024,
 *                    "max_members": 256, "max_values": 16384},
 *    ...one key per section that a module adds with de_backend_tenancy_add_section}
 * "json_limits" (every key optional; max_depth 1..256, the others 1..4294967295) lowers the
 * server's JSON request-body limits for this tenant only: a value above the server's limit is
 * clamped to it, never raising it (DBE-R30, DENG-1149; see de_backend_json_caps).
 * "environment" is "production" (the default) or "dev". The "dev" sign-in provider is refused
 * unless the environment is "dev" and the deployment runs in dev mode (DBE-R26.AC3).
 *
 * Roles (DBE-R12): every account signed in to a tenant is a "player" there; "creator",
 * "moderator" and "admin" are granted per account per tenant, and "admin" holds every tenant role.
 * A role in one tenant gives nothing in another. The deployment operator is a separate role,
 * held per account and never given by a tenant role: only operators reach the admin scope.
 *
 * Admin routes (operator only; 403 operator_required otherwise):
 *   GET    /v1/_admin/tenants                       {"tenants":[{"id","state","managed"}]}
 *   GET    /v1/_admin/tenants/{id}                  {"id","state","config"}
 *   PUT    /v1/_admin/tenants/{id}[?dry_run=true]   body = config; 200 {"id","created","applied"}
 *                                                   or 422 invalid_config, details {"errors":
 *                                                   [{"path","message"}]}
 *   POST   /v1/_admin/tenants/{id}/suspend|resume   200 {"id","state"}
 *   POST   /v1/_admin/tenants/{id}/export           200 {"tenant","exported_at","config","roles",
 *                                                   "data":{...},"removal_code","removal_expires_in"}
 *   DELETE /v1/_admin/tenants/{id}?confirm=<code>   204; the code comes from an export in the last
 *                                                   10 minutes (409 confirmation_required)
 *   PUT|DELETE /v1/_admin/tenants/{id}/roles/{account_id}/{role}    204
 *   PUT|DELETE /v1/_admin/operators/{account_id}                    204 (409 last_operator)
 *   PUT|DELETE /v1/_admin/bans/{account_id}?reason=<text>   deployment ban (DBE-R45); PUT takes
 *       {"expires_at"?: <future unix s>|null} and answers 200 {"account_id","banned","scope":
 *       "deployment","expires_at"}; DELETE answers 204. 400 reason_required or invalid_expiry,
 *       404 account_not_found, 409 operator_account. A banned account gets 403 account_banned
 *       (scope deployment) on every tenant and account route on its next request.
 * Tenant routes:
 *   GET    /v1/{tenant}/roles/me                    {"account_id","roles":[...]}
 *   PUT|DELETE /v1/{tenant}/roles/{account_id}/{role}   tenant admin only; 204
 * A role grant answers 404 account_not_found for an account that has not signed in to this
 * tenant, whatever it holds elsewhere (DBE-R10.AC3).
 *
 * Player data rights (DENG-956, DBE-R43, DBE-R44; any signed-in account, about itself only):
 *   GET    /v1/{tenant}/me/export     {"tenant","account_id","exported_at","roles","data":{...}}:
 *                                     only this account's records in this tenant
 *   DELETE /v1/{tenant}/me            204; deletes this account's records in this tenant and its
 *                                     sessions there. A later sign-in gets a fresh, empty profile.
 *   GET    /v1/account/export         {"exported_at","account","credentials","operator",
 *                                     "tenants":{id:{"roles","data"}}}: every tenant's records,
 *                                     no secrets or token bodies
 *   DELETE /v1/account                204; deletes the account everywhere and revokes every token
 *                                     at once. The same credential then creates a new, empty
 *                                     account. 409 operator_account for an operator.
 * Records an account kept for a tenant both accounts of a merge used (DBE-R42) are part of these
 * too: the exports list them under "merged_accounts" and the deletions remove them.
 * Each request and each completion writes an audit record. Modules give the per-account parts
 * through account_export_fn and account_purge_fn in de_backend_tenant_data_desc.
 *
 * Tenant data stays inside its tenant (DBE-R10, DBE-R41): handlers read and write it only through
 * de_backend_request_prepare(), which binds the request's tenant as ?1, and blobs live under
 * de_backend_tenant_blob_path(). Each module that keeps tenant data adds an export and a purge
 * with de_backend_tenancy_add_data(), so removing a tenant exports, then deletes all of it.
 *
 * Content hooks run in sandboxed worker processes with CPU, memory and time limits (DBE-R25,
 * DENG-1043; see de_backend_content_desc.hook_isolation), each tenant on its own hook lane
 * (DBE-R12.AC1, DENG-1030): a hook that crashes, hangs or grows in one tenant never delays or
 * fails another tenant's requests.
 */

typedef struct de_backend_tenancy de_backend_tenancy;

typedef enum de_backend_role {
    DE_BACKEND_ROLE_PLAYER = 0,
    DE_BACKEND_ROLE_CREATOR,
    DE_BACKEND_ROLE_MODERATOR,
    DE_BACKEND_ROLE_ADMIN,
    DE_BACKEND_ROLE_COUNT_
} de_backend_role;

/** "player", "creator", "moderator", "admin", or "" for a bad value. */
DE_API const char *de_backend_role_name(de_backend_role role);

typedef struct de_backend_tenancy_desc {
    de_backend_auth *auth;           /**< required: roles need the caller's account */
    de_backend_ratelimit *ratelimit; /**< NULL: a config with "rate_limits" is refused */
    de_backend_clock_fn clock;       /**< NULL = time() */
    void *clock_user;
} de_backend_tenancy_desc;

/**
 * Adds tenancy to `srv`: applies the "tenancy" schema, registers the routes above and gives the
 * auth module its operator check. Call de_backend_tenancy_load() after the sections are added.
 * Destroy it before `auth`, the rate limits and the server.
 */
DE_API de_result de_backend_tenancy_create(de_backend_server *srv,
                                           const de_backend_tenancy_desc *desc,
                                           de_backend_tenancy **out);
DE_API void de_backend_tenancy_destroy(de_backend_tenancy *tc);

/** Collects config errors during validation. */
typedef struct de_backend_config_errors de_backend_config_errors;
/** Adds an error; `path` is like "auth.providers[1]". */
DE_API void de_backend_config_error(de_backend_config_errors *errs, const char *path,
                                    const char *message);

/** A config section that a module owns (the key of the same name in a tenant config). */
typedef struct de_backend_tenant_section_desc {
    const char *key; /**< `^[a-z][a-z0-9_]{0,31}$`, not a built-in key */
    /** Checks `value`; adds errors (paths start with the key). Must not change anything. */
    void (*validate)(const char *tenant, const de_backend_json *value,
                     de_backend_config_errors *errs, void *user);
    /** Applies a validated `value`; NULL when the config has no such key. */
    de_result (*apply)(const char *tenant, const de_backend_json *value, void *user);
    /** The tenant was removed. May be NULL. */
    void (*remove)(const char *tenant, void *user);
    void *user;
} de_backend_tenant_section_desc;

DE_API de_result de_backend_tenancy_add_section(de_backend_tenancy *tc,
                                                const de_backend_tenant_section_desc *desc);

/** Tenant data that a module keeps (DBE-R41): exported, then purged when a tenant is removed.
 * Every source also exports and deletes one account's records in one tenant, for the player's
 * own export and deletion (DBE-R43, DBE-R44); all four functions are required. */
typedef struct de_backend_tenant_data_desc {
    const char *name; /**< the key under "data" in an export */
    /** Writes exactly one JSON value with the tenant's data. */
    de_result (*export_fn)(de_backend_db *db, const char *tenant, de_backend_jw *jw, void *user);
    /** Deletes the tenant's data; runs inside the removal's transaction. */
    de_result (*purge_fn)(de_backend_db *db, const char *tenant, void *user);
    void *user;
    /** Writes exactly one JSON value with every record of `account_id` in `tenant`, and nothing
     * of other accounts or tenants. No token or secret values. */
    de_result (*account_export_fn)(de_backend_db *db, const char *tenant, i64 account_id,
                                   de_backend_jw *jw, void *user);
    /** Deletes the personal data of `account_id` in `tenant`; runs inside the deletion's
     * transaction. `whole_account` is true when the deployment account goes too (DBE-R44), so
     * records kept only to hold the account to tenant rules (bans) may go as well. */
    de_result (*account_purge_fn)(de_backend_db *db, const char *tenant, i64 account_id,
                                  bool whole_account, void *user);
    /** Optional (DBE-R42): gives every record of `from_account` in `tenant` to `to_account`,
     * inside the merge's transaction. Called only for a tenant `to_account` has not used. NULL:
     * the source's records stay with the merged account, still covered by the surviving
     * account's export and deletion. */
    de_result (*account_merge_fn)(de_backend_db *db, const char *tenant, i64 from_account,
                                  i64 to_account, void *user);
} de_backend_tenant_data_desc;

DE_API de_result de_backend_tenancy_add_data(de_backend_tenancy *tc,
                                             const de_backend_tenant_data_desc *desc);

/** Applies every stored tenant config (at service start). DE_ERR_PARSE names the first tenant
 * whose stored config no longer validates; the others are still applied. */
DE_API de_result de_backend_tenancy_load(de_backend_tenancy *tc);

/**
 * Checks `config` and, unless `dry_run`, applies and stores it (adding the tenant when it is new).
 * `errors`, when not NULL, always gets one array of {"path","message"} objects (at most 64),
 * empty when the config is valid. On DE_ERR_PARSE nothing changed.
 */
DE_API de_result de_backend_tenancy_apply(de_backend_tenancy *tc, de_str config, bool dry_run,
                                          de_backend_jw *errors);

/** Whether `account_id` holds `role` in `tenant` (admin holds every role; player = has signed in
 * to the tenant). */
DE_API de_result de_backend_tenancy_has_role(de_backend_tenancy *tc, const char *tenant,
                                             i64 account_id, de_backend_role role, bool *out);
/**
 * For a handler: true when the request's caller holds `role` in the request's tenant; else
 * writes 403 role_required (details {"role"}) or 401 and returns false.
 */
DE_API bool de_backend_tenancy_require_role(de_backend_tenancy *tc, de_backend_request *req,
                                            de_backend_response *resp, de_backend_role role);
DE_API de_result de_backend_tenancy_grant_role(de_backend_tenancy *tc, const char *tenant,
                                               i64 account_id, de_backend_role role);
DE_API de_result de_backend_tenancy_revoke_role(de_backend_tenancy *tc, const char *tenant,
                                                i64 account_id, de_backend_role role);
DE_API de_result de_backend_tenancy_is_operator(de_backend_tenancy *tc, i64 account_id, bool *out);
/** Whether a deployment ban is in force on the account now (DBE-R45): one without an expiry, or
 * whose expiry is ahead. Issue and lift one with PUT|DELETE /v1/_admin/bans/{account_id}. */
DE_API de_result de_backend_tenancy_is_deployment_banned(de_backend_tenancy *tc, i64 account_id,
                                                        bool *out);
/** Grants the deployment operator role straight on a database, before the service runs: the
 * service host makes the first operator with it (later ones use PUT /v1/_admin/operators/{id}).
 * Applies the "tenancy" schema first. */
DE_API de_result de_backend_tenancy_grant_operator_db(de_backend_db *db, i64 account_id);

/**
 * The tenant data-access layer (DBE-R10). Prepares `sql` and binds the tenant to ?1; other
 * parameters start at ?2. `sql` must filter on "tenant = ?1", or be an INSERT whose column list
 * starts with "(tenant" and whose values start with "VALUES(?1". DE_ERR_INVALID_ARGUMENT
 * otherwise, or when the tenant is not a valid tenant id.
 */
DE_API de_result de_backend_tenant_prepare(de_backend_db *db, const char *sql, de_str tenant,
                                           de_backend_stmt **out);
/** de_backend_tenant_prepare() with the request's own tenant (tenant scope only). */
DE_API de_result de_backend_request_prepare(de_backend_request *req, const char *sql,
                                            de_backend_stmt **out);
/**
 * The storage key of a tenant blob: "t/<tenant>/<key>". `key` is 1..400 bytes of
 * [A-Za-z0-9._/-] with no empty segment and no "." or ".." segment.
 * @return DE_OK, or DE_ERR_INVALID_ARGUMENT (bad tenant or key, or `cap` too small).
 */
DE_API de_result de_backend_tenant_blob_path(de_str tenant, de_str key, char *out, size_t cap);

/* ---------- Admin CLI (DENG-949, DBE-R11) ---------- */

/** What the admin CLI needs from its host; tests run it in-process. */
typedef struct de_backend_admin_io {
    /** One HTTP request to the service; writes the reply body (up to `cap` bytes). */
    de_result (*send)(void *user, const char *method, const char *path, const char *token,
                      de_str body, u16 *status, char *reply, size_t cap, size_t *reply_len);
    /** Reads a whole file into `*data` (freed with free_file). */
    de_result (*read_file)(void *user, const char *path, char **data, size_t *len);
    void (*free_file)(void *user, char *data, size_t len);
    de_result (*write_file)(void *user, const char *path, de_str data);
    void (*out)(void *user, const char *text); /**< stdout */
    void (*err)(void *user, const char *text); /**< stderr */
    /** The access token (never printed): $DE_BACKEND_ADMIN_TOKEN or --token-file; NULL = none. */
    const char *token;
    void *user;
} de_backend_admin_io;

/**
 * Runs one `de-backend-admin` command (argv[0] is the program name):
 *   validate <config.json> | apply <config.json> | list | show <id> | suspend <id> | resume <id>
 *   remove <id> --export <file> [--yes] | remove <id> --confirm <code>
 *   grant-role|revoke-role <tenant> <account_id> <role>
 *   grant-operator|revoke-operator <account_id>
 *   audit [--tenant <id>|deployment] [--limit <n>] [--cursor <c>] | audit-verify
 * Every command that changes something needs `--reason <text>` (1..500 bytes, anywhere on the
 * line): it is sent as the `reason` query parameter and stored in the audit log (DBE-R36).
 * audit-verify exits 1 when the chain is broken.
 * @return the exit code: 0 done, 1 refused or failed, 2 usage.
 */
DE_API int de_backend_admin_run(int argc, const char *const *argv, const de_backend_admin_io *io);

/** A send function for de_backend_admin_io: plain HTTP/1.1 to `user`, a "host:port" string (the
 * admin listener is on a private network; TLS is the deployment's proxy). */
DE_API de_result de_backend_admin_http_send(void *user, const char *method, const char *path,
                                            const char *token, de_str body, u16 *status,
                                            char *reply, size_t cap, size_t *reply_len);

/* ---------- Backups (DENG-992, Disegno DBE-R38) ---------- */

#define DE_BACKEND_BACKUP_PATH_MAX 512u        /**< bytes of a config path, with the NUL */
#define DE_BACKEND_BACKUP_DESTINATIONS_MAX 4u  /**< second disk, off-site, and two more */
#define DE_BACKEND_BACKUP_PREFIX_MAX 32u       /**< bytes of a backup name prefix */
#define DE_BACKEND_BACKUP_NAME_MAX 64u         /**< bytes of a backup file name, with the NUL */
#define DE_BACKEND_BACKUP_KEY_BYTES 32u        /**< backup encryption key (64 hex digits) */
/** Recovery point objective (DBE-R47): at most 1 h of database writes may be lost, so every
 * destination must hold a backup no older than this. The blob store and the audit log live in
 * the same database, so they meet it too (the spec asks only 24 h for them). */
#define DE_BACKEND_BACKUP_RPO_SECONDS 3600

/** Operator backup config, the `[backup]` table of backup.toml. Holds no secrets: the key comes
 * from an owner-only key file or the environment. `(desc){0}` is not a valid config; parse one. */
typedef struct de_backend_backup_config {
    char database[DE_BACKEND_BACKUP_PATH_MAX]; /**< the live SQLite file (server db_path) */
    char work_dir[DE_BACKEND_BACKUP_PATH_MAX]; /**< private directory for the plain copy */
    char destinations[DE_BACKEND_BACKUP_DESTINATIONS_MAX][DE_BACKEND_BACKUP_PATH_MAX];
    u32 destination_count;                     /**< 1..4 (a second disk and an off-site copy) */
    char prefix[DE_BACKEND_BACKUP_PREFIX_MAX + 1]; /**< file name prefix, default "de_backend" */
    u32 interval_minutes; /**< a backup is due this long after the last: 5..60, default 55, so
                           * a `tick` every 5 min keeps every copy inside the 1 h RPO (DBE-R47) */
    u32 keep_all_hours;   /**< keep every backup this long (default 48) */
    u32 retention_days;   /**< then one per UTC day, up to this age (default 30) */
} de_backend_backup_config;

/** Parses the `[backup]` table of an operator TOML file. Unknown keys are errors.
 * @return DE_OK; DE_ERR_PARSE (bad TOML, bad or missing value, with `source` in the message);
 *         DE_ERR_NOT_FOUND (no [backup] table); DE_ERR_INVALID_ARGUMENT. `out` is zeroed on
 *         failure. */
DE_API de_result de_backend_backup_config_parse(const char *text, size_t len, const char *source,
                                                de_backend_backup_config *out);

/** Parses a 64-hex-digit key (trailing newline allowed). @return DE_OK or
 * DE_ERR_INVALID_ARGUMENT (the message never holds key text). */
DE_API de_result de_backend_backup_key_parse(de_str text, u8 key[DE_BACKEND_BACKUP_KEY_BYTES]);

/** Result of one backup run. */
typedef struct de_backend_backup_result {
    char name[DE_BACKEND_BACKUP_NAME_MAX]; /**< `<prefix>-YYYYMMDDTHHMMSSZ.debk` */
    u64 bytes;                             /**< plain database size */
    u32 copies;                            /**< destinations written */
    i64 at;                                /**< `now` of the run (Unix seconds, UTC) */
} de_backend_backup_result;

/** Takes one consistent backup of `cfg->database` with the SQLite online backup API while the
 * server keeps writing (DBE-R38.AC2), checks it with PRAGMA integrity_check, and writes it
 * encrypted (XChaCha20-Poly1305 stream) to every destination. The blob store and audit log live
 * in the same database, so each backup holds them. Every destination is tried even when one
 * fails. @return DE_OK; DE_ERR_NOT_FOUND (database or a directory missing); DE_ERR_IO;
 * DE_ERR_ALREADY_EXISTS (a backup with this time stamp exists); DE_ERR_PARSE (the copy failed
 * integrity_check); DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_backend_backup_run(const de_backend_backup_config *cfg,
                                       const u8 key[DE_BACKEND_BACKUP_KEY_BYTES], i64 now,
                                       de_backend_backup_result *out);

/** Backups found in one destination. */
typedef struct de_backend_backup_destination_status {
    bool reachable; /**< the directory could be listed */
    u32 count;      /**< backups with this config's prefix */
    i64 newest_at;  /**< time of the newest backup, 0 for none */
} de_backend_backup_destination_status;

/** Backup status over all destinations (for monitoring and the admin view, DBE-R36). */
typedef struct de_backend_backup_status {
    de_backend_backup_destination_status destinations[DE_BACKEND_BACKUP_DESTINATIONS_MAX];
    u32 destination_count;
    bool due; /**< some destination is unreachable, empty, or older than interval_minutes */
    /** DBE-R47: every destination is reachable and holds a backup no older than
     * DE_BACKEND_BACKUP_RPO_SECONDS. */
    bool rpo_met;
    /** Age in seconds of the oldest of the destinations' newest backups (the data a restore from
     * the worst copy would lose); -1 when a destination is unreachable or empty. */
    i64 rpo_age;
} de_backend_backup_status;

/** Lists the destinations. @return DE_OK (an unreachable destination is reported, not failed)
 * or DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_backend_backup_status_get(const de_backend_backup_config *cfg, i64 now,
                                              de_backend_backup_status *out);

/** Applies retention: keeps every backup younger than keep_all_hours, then the first backup of
 * each UTC day younger than retention_days, and deletes the rest. Only files named
 * `<prefix>-<stamp>.debk` are touched. @return DE_OK or the first listing error. */
DE_API de_result de_backend_backup_prune(const de_backend_backup_config *cfg, i64 now,
                                         u32 *removed);

/** Decrypts `backup` into the new database file `out_db` (which must not exist) and checks it
 * with PRAGMA integrity_check and de_backend_backup_consistency_check (DBE-R47.AC2), so a
 * restored deployment never holds a tenant record whose account is missing. On failure `out_db`
 * is removed. @return DE_OK; DE_ERR_ALREADY_EXISTS; DE_ERR_NOT_FOUND; DE_ERR_PARSE (wrong key,
 * damaged or cut file, integrity_check or the consistency check failed); DE_ERR_IO;
 * DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_backend_backup_restore(const u8 key[DE_BACKEND_BACKUP_KEY_BYTES],
                                           const char *backup, const char *out_db);

/** Restores one tenant from a full backup into the new database `out_db`, for staging
 * (DBE-R38.AC3). The result has the whole schema and only: rows whose `tenant` column is
 * `tenant`, that tenant's de_tenant row, the accounts and credentials those rows name, and the
 * deployment metadata (schema versions, auth_meta). Refresh tokens, challenges, the sign-in
 * audit, operators and audit anchors stay empty. A table with no `tenant` column and no rule
 * fails the restore (DE_ERR_UNSUPPORTED) so new tables cannot leak other tenants' data. The
 * result passes de_backend_backup_consistency_check. @return DE_OK; DE_ERR_NOT_FOUND (no such tenant in the backup); DE_ERR_UNSUPPORTED; the errors
 * of de_backend_backup_restore. */
DE_API de_result de_backend_backup_restore_tenant(const u8 key[DE_BACKEND_BACKUP_KEY_BYTES],
                                                  const char *backup, const char *tenant,
                                                  const char *out_db);

/** Runs PRAGMA integrity_check on a database file. @return DE_OK, DE_ERR_PARSE or DE_ERR_IO. */
DE_API de_result de_backend_backup_integrity_check(const char *db_path);

/** Result of de_backend_backup_consistency_check. */
typedef struct de_backend_backup_consistency {
    u32 tables;      /**< tables with account references that were checked */
    u64 references;  /**< non-NULL account references checked */
    u64 orphans;     /**< references with no row in the account store */
    char first_orphan_table[DE_BACKEND_BACKUP_NAME_MAX]; /**< "" when there are none */
} de_backend_backup_consistency;

/** Checks that the account store and the tenants agree (DBE-R47.AC2): every non-NULL account
 * reference (each table's `account_id` column, and content_item.owner) names a row of `account`.
 * A database with account references and no `account` table fails. Read-only. `out` may be
 * NULL. @return DE_OK; DE_ERR_PARSE (orphan references; the message names the first table);
 * DE_ERR_IO; DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_backend_backup_consistency_check(const char *db_path,
                                                     de_backend_backup_consistency *out);

/** `de-backend-admin backup ...`: run | tick | status | prune --config <f>; restore --from <b>
 * --to <db>; restore-tenant --from <b> --tenant <id> --to <db>; verify --from <b>. The key is
 * read from `--key-file` (owner-only file, POSIX) or `key_hex` (the caller passes
 * $DE_BACKEND_BACKUP_KEY); it is never printed. `argv[0]` is "backup". `now` is Unix seconds.
 * `tick` runs a backup only when one is due, for a cron job every 5 minutes. `status` prints
 * the RPO state and returns 3 when the RPO is missed (DBE-R47), for monitoring. `verify` also
 * runs the consistency check. @return 0, 1 (failed), 2 (usage) or 3 (status: RPO missed). */
DE_API int de_backend_backup_cli(int argc, const char *const *argv, const de_backend_admin_io *io,
                                 const char *key_hex, i64 now);

/* ---------- Audit log (DENG-957, Disegno DBE-R37) ---------- */

/*
 * One append-only, hash-chained log for the deployment (table audit_log, component "auditlog",
 * applied by de_backend_server_create). Each record holds the SHA-256 of its fields and of the
 * record before it; triggers refuse UPDATE and DELETE, and only de_backend_auditlog_prune removes
 * records (older than the retention), after storing an anchor the chain then starts from.
 * Tenancy, moderation and every admin write append to it. Never put secrets in a record.
 */

/** Records are kept this long (2 years); call de_backend_auditlog_prune daily. */
#define DE_BACKEND_AUDITLOG_RETENTION_S ((i64)2 * 366 * 86400)

/** One record. String fields of length 0 are stored as NULL. */
typedef struct de_backend_auditlog_entry {
    i64 actor;     /**< the account that acted; 0 = the system */
    de_str tenant; /**< the tenant; empty = deployment-wide */
    de_str target; /**< what was acted on, e.g. "tenant:acme" or "account:42" */
    de_str action; /**< required, e.g. "role_granted" */
    /** Why. Empty in an admin request = the request's `reason` query parameter. */
    de_str reason;
    de_str detail; /**< short extra facts (no secrets) */
    i64 at;        /**< Unix seconds; 0 = now */
} de_backend_auditlog_entry;

/** Applies the "auditlog" schema (de_backend_server_create already does). */
DE_API de_result de_backend_auditlog_migrate(de_backend_db *db);
/**
 * Appends a record at the head of the chain, inside the caller's transaction when there is one
 * (a rolled-back change leaves no record). During a request it also stores the request id.
 * DE_ERR_INVALID_ARGUMENT for a missing action or a field that is not UTF-8 or over 2048 bytes.
 */
DE_API de_result de_backend_auditlog_append(de_backend_db *db, const de_backend_auditlog_entry *e);

/** The result of a chain check (DBE-R37.AC1). */
typedef struct de_backend_auditlog_check {
    bool ok;
    u64 checked;          /**< records that verified */
    i64 first_bad_id;     /**< the first record that failed (or is missing); 0 when ok */
    const char *problem;  /**< "missing record", "chain broken", "record altered"; "" when ok */
    i64 pruned_through;   /**< the last id retention removed; 0 = none */
} de_backend_auditlog_check;

/** Recomputes the whole chain from the newest anchor. DE_OK even when the chain is broken. */
DE_API de_result de_backend_auditlog_verify(de_backend_db *db, de_backend_auditlog_check *out);
/** Removes the records older than `before` (Unix seconds): stores an anchor, deletes them and
 * appends an "audit_pruned" record. `now` 0 = the clock. */
DE_API de_result de_backend_auditlog_prune(de_backend_db *db, i64 before, i64 now, u64 *removed);

/* ---------- Admin tools (DENG-957, Disegno DBE-R36) ---------- */

/*
 * de_backend_admin guards the admin scope (/v1/_admin) and adds the audit routes and the admin
 * web view:
 * - Network: an admin request (and the web view) from a client address outside
 *   `allowed_networks` gets 403 admin_network_denied before the auth hook runs (DBE-R36.AC1).
 *   The client address is the peer, or the forwarded-header address behind trusted proxies.
 * - Reason: an admin request other than GET needs `?reason=` (1..500 bytes of UTF-8, no control
 *   characters), else 400 reason_required. A `dry_run=true` request changes nothing and needs
 *   none.
 * - Audit: every admin write the gate lets in appends a record (action "admin:<METHOD> <route>",
 *   target the path, detail the status, actor the operator), refused or not (DBE-R36.AC2).
 * Routes:
 *   GET /v1/_admin/audit[?tenant=<id>|deployment&limit=&cursor=]  operator: the log, newest first
 *   GET /v1/_admin/audit/verify                                   operator: the chain check
 *   GET /v1/{tenant}/audit[?limit=&cursor=]  a tenant admin: that tenant's records only
 *                                            (DBE-R37.AC2)
 *   GET /v1/_admin-ui, /v1/_admin-ui/app.js  the web view (enable_web_view): a page that takes a
 *                                            pasted operator token and calls the routes above
 */
typedef struct de_backend_admin de_backend_admin;

typedef struct de_backend_admin_desc {
    de_backend_tenancy *tenancy; /**< required: tenant admins read their tenant's audit */
    /** CIDR blocks ("127.0.0.0/8", "10.8.0.0/16", "fd00::/8") or single addresses. 0 = loopback
     * only (127.0.0.0/8 and ::1). */
    const char *const *allowed_networks;
    u32 allowed_network_count;
    /** Proxies whose forwarded header is believed: numeric addresses or CIDR ranges, as for
     * de_backend_ratelimit_desc.trusted_proxies (DENG-1021). 0 = loopback proxies. */
    const char *const *trusted_proxies;
    u32 trusted_proxy_count;
    const char *forwarded_header; /**< NULL = "X-Forwarded-For" */
    bool enable_web_view;
    de_backend_clock_fn clock; /**< Unix seconds for pruning; NULL = the system clock */
    void *clock_user;
} de_backend_admin_desc;

/** Installs the admin gate and adds the routes. DE_ERR_INVALID_ARGUMENT for a bad network or
 * proxy address, DE_ERR_ALREADY_EXISTS when the server has an admin gate. Also prunes the audit
 * log past its retention, then at most once a day on an admin write. */
DE_API de_result de_backend_admin_create(de_backend_server *srv, const de_backend_admin_desc *desc,
                                         de_backend_admin **out);
/** Removes the gate. Call it right before de_backend_server_destroy: the routes stay with the
 * server and must not run after this. */
DE_API void de_backend_admin_destroy(de_backend_admin *admin);

/* ---------- Content, publishing and moderation (DENG-951, DBE-R5, R6, R8, R9) ---------- */

/*
 * de_backend_content stores user-generated items of the content types a game registers, with
 * immutable versions, generic listing states, ratings, reports, a per-tenant moderation queue,
 * takedowns and tenant bans. It never parses game data: a content type's hooks decide whether a
 * version is valid (validator), whether a listing may go out (publish: allow, deny or review),
 * whether review text is acceptable (text filter) and who may rate (eligibility).
 *
 * Hook sandbox (DBE-R25.AC2, DENG-1043): on macOS and Linux each hook call runs in a new worker
 * process forked from the server, so the hook sees the call's inputs and its `user` data as they
 * were at the call. The worker has no network (no sockets), opens no files, cannot start
 * processes or signal others, and is killed (SIGKILL) at its limits. Its changes to memory (globals,
 * counters, caches behind `user`) stay in the worker and are gone after the call: a hook must be a
 * pure function of its ctx. A hook that crashes ends only its worker: the request gets 503
 * hook_failed and the server goes on. On Windows (DENG-1157) the worker is this executable started
 * again (call de_backend_hook_worker_main() first in main()), at low integrity with a restricted
 * token, in a Job Object that caps its memory and CPU time and ends it with the call. The call
 * crosses as data there: the hook is found by its module and offset, so its `user` must be NULL
 * or constant data in the hook's module. A Windows worker can still read files and use the
 * network (a DENG-922 follow-up). Without de_backend_hook_worker_main(), Windows hooks run
 * in-process on the poll thread. de_backend_content_desc.hook_isolation =
 * DE_BACKEND_HOOK_ISOLATION_IN_PROCESS runs them in-process everywhere (for debugging a hook).
 * A hook that returns
 * DE_BACKEND_HOOK_ERROR refuses the request with 503 hook_failed and stores nothing as accepted.
 *
 * Tenant isolation (DBE-R12.AC1, DENG-1030): with worker processes, each tenant has its own hook
 * lane, a thread that runs that tenant's hook calls one at a time, each in its own worker. The
 * request waits for its call without holding the server: other tenants' requests, and requests
 * without hooks, go on at once. So a tenant takes at most one worker (one CPU, one memory_bytes)
 * at a time. A tenant with 16 calls waiting, or a call not started within 10 s, or more than 64
 * tenants with hook calls at once, gets 503 hook_busy with Retry-After: 1.
 *
 * Client disconnects (DENG-1154): the server watches the connection of a request that waits for
 * its hook call. When the client closes it, the call is cancelled at once: a queued call leaves
 * its lane's queue, a running call's worker is killed and the lane takes its next call. Nothing
 * is stored, the request is logged with status 499 client_closed, and a retry runs the hook again.
 * The server sees the close from a reset, or, for an HTTP/1.1 client that sent FIN, from the
 * reset that answers an interim "100 Continue" it sends to tell a closed client from a
 * half-closed one. A client that half-closed (shutdown of its send side) and still reads keeps
 * its request: it gets that 100 Continue, then its answer. A client that pipelined its next
 * request keeps it too; while those bytes wait unread, only a reset is seen, and an HTTP/1.0
 * client's FIN alone does not cancel. In those cases the call runs to its end or its timeout.
 * Stopping the content service kills running workers. The server may run a request's handler
 * again when its hook call ends; it calls the hook only once for the same inputs.
 *
 * Hook limits (DBE-R25): each call gets the limits of the tenant's "hooks" config section:
 * timeout_ms (wall time, default 1000), cpu_ms (CPU time, default timeout_ms; rounded up to whole
 * seconds) and memory_bytes (default 64 MiB). ctx->alloc refuses allocations past memory_bytes; a
 * hook that hits it is refused with 503 hook_memory_limit. A worker whose memory grows past
 * memory_bytes plus 16 MiB of headroom (the C library, sanitizers) is killed: 503
 * hook_memory_limit. A call that runs past timeout_ms (the worker is killed) or past cpu_ms is
 * refused with 503 hook_timeout and its result is ignored. With no publish hook, the tenant's
 * "publish_default" (allow, review or deny) applies.
 *
 * Metadata (DBE-R24): a type registered with a reflection registry and `schema_type` has a
 * metadata schema derived from the reflected struct: every DE_FIELD_SERIALIZE field of kind bool,
 * integer, enum, flags (integer), f32/f64 (number) or char[N] (string, at most N - 1 bytes), with
 * the field's attrs min/max as the range. Items carry "metadata" (an object of those fields, each
 * optional). The server checks it before the validator hook runs and answers 422
 * invalid_metadata {"field","expected"} for an unknown field or a wrong type. Fields flagged
 * DE_FIELD_SEARCHABLE (substring match on text) or DE_FIELD_FILTER (exact match) are browse
 * filters: `GET items?type=<t>&meta.<field>=<value>` (at most 4), with no route code per field.
 * Schemas are versioned by the reflected type's version: adding a field is compatible; removing
 * or retyping one needs `migrate_metadata`, which rewrites every stored item's metadata, else
 * register_type fails with DE_ERR_VERSION_MISMATCH.
 *
 * Versions (DBE-R5): every POST of a version adds version N+1 with its SHA-256, size and
 * changelog; a stored version's bytes never change. A small version can travel as base64url in
 * JSON (POST items/{id}/versions); any version can come as a resumable upload in raw chunks.
 *
 * Uploads and storage (DBE-R4): an upload starts with the size and SHA-256 of the whole version,
 * then takes its chunks in order (PUT .../chunks/{n}, n from 0, application/octet-stream). An
 * interrupted upload resumes from GET .../uploads/{upload}, whose "received" is the next chunk
 * to send; a chunk sent again is accepted once. Complete checks the size and the hash, then runs
 * the type's validator hook; only when the hook answers allow is the version stored. A deny
 * deletes the upload (422 invalid_content); a hook error or timeout refuses it (503) and keeps
 * the chunks, so complete can be sent again. An upload expires 24 hours after it starts (410
 * upload_expired), and an account has at most 8 open uploads. Bytes are stored content-addressed
 * by SHA-256 under the tenant's prefix ("t/<tenant>/content/sha256/<hex>"); equal versions in
 * one tenant share one blob, and no blob is shared between tenants.
 * Limits, per content type and tenant: "max_version_bytes" (one blob), "max_item_bytes" (the kept
 * versions of one item plus its open uploads) and "max_account_bytes" (the kept versions and open
 * uploads of one account's items of that type). Each is checked when an upload starts, before any
 * chunk is stored, again at complete, and on every inline version: 413 version_too_large,
 * item_limit_exceeded or account_limit_exceeded {"limit","used","size"}.
 *
 * A version is kept while it is the latest
 * or the listed version, while a queue entry refers to it, while the item is taken down, and
 * while a holder pins it (de_backend_content_pin: a session, a save, a dependent item).
 * de_backend_content_collect() drops the bytes of every other version (410 version_collected).
 *
 * Listing states (DBE-R6): draft (no listing yet), private, link_shared (only with the item's
 * share code, never in browse lists), pending_review, public and taken_down. Publishing to
 * link_shared or public runs the validator hook, then the publish hook; "review", or a state the
 * tenant config marks for review, puts the item in pending_review and in the moderation queue.
 * Other players see only the listed version (the one that was published or approved).
 *
 * Pending versions (DENG-1261): a publish to public of an item that is already public with a
 * listed version, when the result is review, does not leave public. The new version becomes the
 * item's "pending_version" and gets a "version_review" queue entry; browse, GET, version reads
 * and lookups keep serving the listed version to other players until a moderator approves it.
 * Approve makes it the listed version (notice "version_approved"); reject drops it and keeps the
 * listed version public (notice "version_rejected"). A takedown or unlist drops it too. While a
 * version is pending every publish answers 409 version_pending: withdraw it or wait. A first
 * publish, or one from another state, keeps the pending_review behaviour.
 *
 * Routes (tenant scope, all need a token; ids are per deployment but every query is scoped to the
 * request's tenant, so another tenant's id is 404):
 *   POST  items                         {"type","title","description"?,"tags"?:[...],
 *                                       "metadata"?:{...}}  201 item
 *   GET   items[?type=&sort=new|top&limit=&before=&meta.<field>=&title=&q=]  public items only
 *                                       (browse). title: case-folded substring of the item's own
 *                                       title. q: up to 4 words, each must occur (case folded) in
 *                                       the title, description or tags (DENG-1255). Both are
 *                                       optional, need no type, and are bound parameters; over 256
 *                                       bytes or over 4 words is 400 invalid_filter.
 *   GET   content-types/{type}          {"type","version","schema":<JSON Schema>,"filters":[...],
 *                                       "limits":{...}}
 *   GET   items/mine                    the caller's items in every state
 *   GET   items/{id}[?share=<code>]     the item (owner: also "share_code", "latest" and
 *                                       "pending_version", 0 when none)
 *   PATCH items/{id}                    owner: {"title"?,"description"?,"tags"?,"metadata"?}
 *   POST  items/{id}/versions           owner: {"changelog","data":<base64url>,"metadata"?}
 *                                       201 {"version",
 *                                       "hash","size"}; 422 invalid_content {"reasons"}
 *   POST  items/{id}/uploads            owner: {"size","sha256":<hex>,"chunk_size"?:1..1048576,
 *                                       "changelog"?,"metadata"?}  201 {"upload","size",
 *                                       "chunk_size","chunks","received","expires_at"} (class
 *                                       upload); 413 as for versions; 409 too_many_uploads
 *   GET   items/{id}/uploads/{upload}   owner: the upload as above (the resume point)
 *   PUT   items/{id}/uploads/{upload}/chunks/{n}   owner: the raw chunk; 200 the upload;
 *                                       409 chunk_out_of_order {"received"}, 400 invalid_chunk
 *   POST  items/{id}/uploads/{upload}/complete     owner: 201 {"version","hash","size"};
 *                                       409 upload_incomplete, 422 hash_mismatch,
 *                                       422 invalid_content {"reasons"}, 503 hook_*
 *   DELETE items/{id}/uploads/{upload}  owner: 204, the chunks are deleted
 *   GET   items/{id}/versions           [{"version","hash","size","changelog","created_at"}]
 *   GET   items/{id}/versions/{n|latest}[?share=]  the version with "data"; 451 taken_down,
 *                                       410 version_collected
 *   POST  items/{id}/publish            owner: {"state":"private"|"link_shared"|"public",
 *                                       "version"?}  200 {"state","version"} or 202 pending_review;
 *                                       a pending version: 202 {"state":"public","version",
 *                                       "queue_entry","listed_version","pending_version"};
 *                                       422 publish_denied / invalid_content {"reasons":[...]},
 *                                       422 state_not_allowed, 409 taken_down,
 *                                       409 version_pending (DENG-1261)
 *   POST  items/{id}/withdraw           owner or tenant admin (not a moderator alone): no body;
 *                                       pending_review -> private, the open listing review entry
 *                                       resolved "withdrawn" (player reports stay open), audited
 *                                       "withdraw"; an admin's withdraw sends the owner a
 *                                       "withdrawn" notice. 200 the item; 403 not_owner,
 *                                       409 not_pending_review in any other state (DENG-1253).
 *                                       A public item's pending version: only that version is
 *                                       dropped, the item stays public (DENG-1261)
 *   POST  items/{id}/share-code/rotate  owner only: no body; a new random share code, the old one
 *                                       stops resolving at once, the state is unchanged, audited
 *                                       "rotate_share_code". 200 the item with the new
 *                                       "share_code"; 403 not_owner (DENG-1254); 409
 *                                       not_link_shared in any other state (DENG-1259)
 *   PUT   items/{id}/rating             {"stars":1..5,"review"?}  one per account per item
 *   DELETE items/{id}/rating            204
 *   GET   items/{id}/ratings            {"average","count","ratings":[...]}
 *   POST  items/{id}/reports            {"reason":<code>,"note"?}  201 {"id"} (class reports)
 *   GET   notices                       the caller's moderation notices (takedowns, rejections).
 *                                       Item notices carry "item" (id), "item_state" and
 *                                       "item_version" (the state and shown version, listed else
 *                                       latest, when the notice was written) plus "current_state",
 *                                       "current_version" and "stale" computed at read time:
 *                                       stale is true once the item's state or version differs
 *                                       or it is gone, so a client hides a stale notice (the
 *                                       backend never resolves notices). Account warnings and
 *                                       notices from before DENG-1260 have null item_state and
 *                                       item_version and are stale only when the item is gone
 *                                       (DENG-1260)
 * Moderator routes (moderator or admin role in the tenant; 403 role_required otherwise):
 *   GET   moderation/queue[?status=open|resolved]   entries carry "owner": the reported item's
 *                                       owner account id, null for a deleted owner (DENG-1246);
 *                                       "version" is the version in review and "listed_version"
 *                                       the one players see now, 0 for none (DENG-1261)
 *   GET   moderation/items/{id}         the item in any state (held, private, taken down) as
 *                                       GET items/{id} answers it; 404 item_not_found in another
 *                                       tenant or for a bad id (DENG-1247)
 *   POST  moderation/queue/{entry}/approve|reject|dismiss|takedown   {"reason"}
 *   POST  moderation/items/{id}/takedown|restore                     {"reason"}
 *   POST  moderation/items/{id}/unlist  {"reason"}  public -> private, versions kept, open entries
 *                                       resolved "unlisted", owner notified; 200 the item;
 *                                       409 not_public, 409 taken_down (DENG-1245)
 *   POST  moderation/accounts/{account_id}/ban|unban                 {"reason","scope"?:"tenant",
 *                                                                     "expires_at"?: unix s|null}
 *                                       ban: 200 {"account_id","banned","scope","expires_at",
 *                                       "already_banned"}. A ban on an account banned now is a
 *                                       no-op: "already_banned": true, the ban in force, no audit
 *                                       row (DENG-1256). An expired ban counts as not banned.
 *   GET   moderation/accounts/{account_id}   200 {"account_id","banned","banned_since",
 *                                       "ban_expires_at","ban_reason","warnings",
 *                                       "last_warning_at"}: the account's state in this tenant;
 *                                       ban fields null when not banned now, last_warning_at null
 *                                       with no warnings; 404 account_not_found (DENG-1257)
 *   POST  moderation/accounts/{account_id}/warn  {"reason"}  200 {"account_id","warning","reason",
 *                                       "at","warnings"}; the player gets a "warning" notice
 *                                       (item null); 409 own_account (DENG-1244)
 *   GET   moderation/audit[?item=<id>][&account=<id>][&before=|cursor=&limit=]
 *                                       actor, action, target, reason and time of every action;
 *                                       "owner" names an item target's owner, else null;
 *                                       "version" the version a listing action concerned, else
 *                                       null (DENG-1261). "item":
 *                                       rows targeting that item. "account": rows where it is the
 *                                       actor, the account target, or the item target's owner;
 *                                       both together must match. 400 invalid_filter (DENG-1248)
 * A tenant ban answers 403 account_banned (scope tenant) on that tenant's routes only; the account
 * still works in every other tenant (DBE-R9.AC4, DBE-R45.AC1). It stops at "expires_at" (AC5).
 * "scope":"deployment" answers 403 operator_required: only operators issue deployment bans (AC3).
 *
 * Tenant config section "content" (de_backend_tenancy):
 *   "content": {"types": {"<type>": {"states": ["private","link_shared","public"],
 *                                    "review": ["public"], "max_version_bytes": 1048576,
 *                                    "max_item_bytes": 67108864,
 *                                    "max_account_bytes": 268435456,
 *                                    "rating": "any"|"hook"|"off"}},
 *               "deleted_user_content": "remove"|"keep"}
 * A type left out keeps the defaults of its registration. "deleted_user_content" (DBE-R43,
 * DBE-R44) says what happens to a deleted account's link-shared and public items: "remove" (the
 * default) deletes them; "keep" leaves them with no owner. Private items, ratings, pins and
 * notices are always deleted, and the account's reports lose their reporter.
 *
 * Tenant config section "hooks" (DBE-R25, DBE-R23):
 *   "hooks": {"timeout_ms": 1..60000, "cpu_ms": 1..60000, "memory_bytes": 65536..1073741824,
 *             "publish_default": "allow"|"review"|"deny", "module": "<name>",
 *             "session_plugin": "<name>"}
 */

typedef struct de_backend_content de_backend_content;

typedef enum de_backend_listing {
    DE_BACKEND_LISTING_DRAFT = 0,
    DE_BACKEND_LISTING_PRIVATE,
    DE_BACKEND_LISTING_LINK_SHARED,
    DE_BACKEND_LISTING_PENDING_REVIEW,
    DE_BACKEND_LISTING_PUBLIC,
    DE_BACKEND_LISTING_TAKEN_DOWN,
    DE_BACKEND_LISTING_COUNT_
} de_backend_listing;

/** "draft", "private", "link_shared", "pending_review", "public", "taken_down", or "". */
DE_API const char *de_backend_listing_name(de_backend_listing state);

typedef enum de_backend_hook_result {
    DE_BACKEND_HOOK_ALLOW = 0,
    DE_BACKEND_HOOK_DENY,   /**< refused; the reasons go back to the client */
    DE_BACKEND_HOOK_REVIEW, /**< publish hook only: a moderator decides */
    DE_BACKEND_HOOK_ERROR   /**< the hook failed: the request is refused (503 hook_failed) */
} de_backend_hook_result;

/** What a hook sees. Strings are valid during the call only. */
typedef struct de_backend_content_ctx {
    const char *tenant;
    const char *type;
    i64 item_id;
    i64 account_id;            /**< the caller */
    i64 version;               /**< 0 when the call is not about a version */
    de_str data;               /**< validator and publish hooks: the version's bytes */
    de_str changelog;
    de_backend_listing target; /**< publish hook: the state asked for */
    de_str text;               /**< text filter hook: the review text */
    /** Validator and publish hooks: the item's metadata as JSON (checked against the schema). */
    de_str metadata;
    /** Allocations for the hook's own use, refused past memory_bytes (DBE-R25). */
    const struct de_allocator *alloc;
    u32 timeout_ms;   /**< the time limit of this call */
    u64 memory_bytes; /**< the memory limit of this call */
    /** Validator and publish hooks: the item's stored title and description (DENG-1250). Empty
     *  for the text filter and the rating hooks. Read-only, valid during the call only. */
    de_str title;
    de_str description;
    /** The answers de_backend_content_lookup() reads (DENG-1249). Opaque; NULL in a ctx that the
     *  server did not make (a lookup then answers DE_BACKEND_ITEM_UNAVAILABLE). */
    const struct de_backend_content_lookups *lookups;
} de_backend_content_ctx;

/*
 * Item lookups for hooks (DENG-1249). A validator or publish hook often has to check the items a
 * version refers to (a game's decks, art, layouts): each must exist, belong to the caller or be
 * public, and be in a listing state the game allows. The hook runs in a worker with no database,
 * so it reads a snapshot that the server answered before the call:
 *
 * 1. The hook calls de_backend_content_lookup() for each ref. A ref that is not in the snapshot
 *    answers DE_BACKEND_ITEM_PENDING, and the server notes it.
 * 2. When the call ends with refs noted, the server ignores its result, answers those refs from
 *    the database (in the call's tenant only), and runs the hook again, in a new worker, with
 *    the answers in the snapshot. A hook is a pure function of its ctx, so the second run sees the
 *    same inputs plus the answers.
 * 3. This repeats while a run notes new refs, at most DE_BACKEND_CONTENT_LOOKUP_ROUNDS runs in all.
 *    In the last run, and past DE_BACKEND_CONTENT_LOOKUP_MAX distinct refs in one call, a ref
 *    that is not in the snapshot answers DE_BACKEND_ITEM_UNAVAILABLE.
 *
 * So a hook that looks items up runs about twice per request (once with no lookups). Treat
 * PENDING and UNAVAILABLE as "not allowed": a PENDING run's result is never used, and an
 * UNAVAILABLE answer should give a deny reason ("too many references") rather than an allow.
 *
 * What the answer shows (tenant boundary, privacy): only items of the ctx's tenant and of the
 * asked type are found; an item of another tenant or another type answers NOT_FOUND, the same as
 * an id that does not exist. For an item that is the caller's own (ctx->account_id) or public,
 * the answer gives the owner, the listed version and whether the asked version can be used. For
 * a link_shared item of someone else, it also gives version_exists (DENG-1258), no more. For
 * any other item (someone else's draft, private, pending_review or taken_down item), the answer
 * gives only that it exists and its listing state: no owner, no versions.
 */

/** Distinct refs one hook call can look up. */
#define DE_BACKEND_CONTENT_LOOKUP_MAX 64u
/** Hook runs per call at most, the first one included. */
#define DE_BACKEND_CONTENT_LOOKUP_ROUNDS 4u

typedef enum de_backend_item_found {
    DE_BACKEND_ITEM_NOT_FOUND = 0, /**< no such item of that type in this tenant */
    DE_BACKEND_ITEM_FOUND,         /**< the other fields of the answer are set */
    DE_BACKEND_ITEM_PENDING,       /**< not answered yet: this run's result is ignored */
    DE_BACKEND_ITEM_UNAVAILABLE    /**< over the lookup limits, or a ctx with no lookups */
} de_backend_item_found;

/** One lookup's answer. Every field is zero unless `found` is DE_BACKEND_ITEM_FOUND. */
typedef struct de_backend_item_info {
    de_backend_item_found found;
    de_backend_listing state; /**< the item's listing state */
    bool owned;               /**< the item belongs to ctx->account_id */
    /** Owned or public items only, else 0 (also 0 for a deleted owner's kept item). */
    i64 owner;
    /** Owned or public items only, else 0: the version other players see (0: none yet). */
    i64 listed_version;
    /** The asked version can be used by the caller. Version 0 asks for any: the item has a
     *  version the caller can use. Owned item: the version is stored and its bytes are kept.
     *  Public item of someone else: it is the listed version. Any other item: false. */
    bool version_ok;
    /** The asked version exists (DENG-1258): stored with its bytes kept, so a hook can check a
     *  ref to a link-shared item it cannot use. Version 0 asks for any. Set for the caller's own
     *  items and for someone else's link_shared item (this flag only: no owner, no listed
     *  version, no content). Public item of someone else: same as version_ok. Private, draft,
     *  pending_review and taken_down items of others: false, as for a missing item. */
    bool version_exists;
} de_backend_item_info;

/**
 * Looks up an item for a hook (DENG-1249): (`type`, `item_id`, `version`) in ctx->tenant, as
 * described above. Returns `out->found`. Cheap: it reads the ctx's snapshot only. Callable from a
 * hook only, with the ctx the hook was given.
 */
DE_API de_backend_item_found de_backend_content_lookup(const de_backend_content_ctx *ctx,
                                                       const char *type, i64 item_id, i64 version,
                                                       de_backend_item_info *out);

/** Collects a hook's reasons (at most 16, each cut to 200 bytes). */
typedef struct de_backend_hook_reasons de_backend_hook_reasons;
DE_API void de_backend_hook_reason(de_backend_hook_reasons *reasons, const char *reason);

typedef de_backend_hook_result (*de_backend_content_hook_fn)(const de_backend_content_ctx *ctx,
                                                             de_backend_hook_reasons *reasons,
                                                             void *user);

#define DE_BACKEND_CONTENT_VERSION_MAX 4194304u /**< ceiling of max_version_bytes (4 MiB) */
#define DE_BACKEND_CONTENT_ITEM_MAX    1073741824ull   /**< ceiling of max_item_bytes (1 GiB) */
#define DE_BACKEND_CONTENT_ACCOUNT_MAX 17179869184ull  /**< ceiling of max_account_bytes (16 GiB) */
#define DE_BACKEND_CONTENT_META_FIELDS_MAX 32u    /**< metadata fields of one type */

struct de_type_registry;

/**
 * Rewrites one item's metadata from schema version `from_version` to the registered one
 * (DBE-R24). Write one JSON object to `out`. A result other than DE_OK fails the registration.
 */
typedef de_result (*de_backend_content_migrate_fn)(u32 from_version, de_str old_metadata,
                                                   de_backend_jw *out, void *user);

typedef struct de_backend_content_type_desc {
    const char *id;     /**< `^[a-z][a-z0-9_.-]{0,31}$`, for example "pf.game" */
    const char *tenant; /**< the one tenant that has the type; NULL = every tenant */
    de_backend_content_hook_fn validate;      /**< NULL: every version is valid */
    de_backend_content_hook_fn publish;       /**< NULL: allow */
    de_backend_content_hook_fn text_filter;   /**< NULL: every review text passes */
    de_backend_content_hook_fn rate_eligible; /**< used when "rating" is "hook" */
    void *user;
    /** Defaults that the tenant config can change. 0 = 1 MiB. */
    u32 max_version_bytes;
    /** Bit mask of (1u << state) among private, link_shared and public; 0 = all three. */
    u32 allowed_states;
    /** States that always go through review; 0 = none. */
    u32 review_states;
    /** True: rating eligibility comes from the rate_eligible hook by default. */
    bool rating_hook;
    /** Metadata schema (DBE-R24): the registry that holds `schema_type`, the reflected struct
     * whose fields the metadata has. Both NULL: the type has no metadata. */
    const struct de_type_registry *registry;
    const char *schema_type;
    /** Needed when the schema changes other than by added fields. */
    de_backend_content_migrate_fn migrate_metadata;
    /** Defaults that the tenant config can change (DBE-R4). The kept versions and open uploads
     * of one item; 0 = 64 MiB. */
    u64 max_item_bytes;
    /** The kept versions and open uploads of one account's items of this type; 0 = 256 MiB. */
    u64 max_account_bytes;
} de_backend_content_type_desc;

/** Where content hooks run (DENG-1043); mirrors de_session_pool_isolation. */
typedef enum de_backend_hook_isolation {
    /** PROCESS where the process has hook workers (macOS, Linux; Windows once
     *  de_backend_hook_worker_main() ran), else IN_PROCESS. */
    DE_BACKEND_HOOK_ISOLATION_DEFAULT = 0,
    /** One sandboxed worker process per call; de_backend_content_create() fails with
     *  DE_ERR_UNSUPPORTED where there are no hook workers (Windows without
     *  de_backend_hook_worker_main()). */
    DE_BACKEND_HOOK_ISOLATION_PROCESS = 1,
    /** On the poll thread, as before DENG-1043: no sandbox, a crash stops the server. For
     *  debugging a hook and for tests that count calls. */
    DE_BACKEND_HOOK_ISOLATION_IN_PROCESS = 2
} de_backend_hook_isolation;

/**
 * Hook worker process entry (DENG-1157). Call it first in main(), before anything else runs:
 *
 *     int code;
 *     if (de_backend_hook_worker_main(&code))
 *         return code;
 *
 * On Windows a hook worker is the server's own executable started again with a worker argument;
 * in that process this runs one hook call and does not return, except with true and
 * `*out_exit_code` when the worker cannot start. In any other process it returns false and marks
 * the process as able to start hook workers (without the call, Windows hooks run in-process). On
 * POSIX (fork) it always returns false.
 */
DE_API bool de_backend_hook_worker_main(int *out_exit_code);

typedef struct de_backend_content_desc {
    de_backend_auth *auth;       /**< required: the caller's account and tenant bans */
    de_backend_tenancy *tenancy; /**< required: moderator roles, config, export and purge */
    de_backend_clock_fn clock;   /**< NULL = time() */
    void *clock_user;
    /** Times hook calls (DBE-R25), in nanoseconds. NULL = de_time_now_ns(). */
    de_backend_mono_clock_fn hook_clock;
    void *hook_clock_user;
    /** Where hooks run (DBE-R25.AC2); DEFAULT = sandboxed workers where available. */
    de_backend_hook_isolation hook_isolation;
} de_backend_content_desc;

/**
 * Adds content to `srv`: applies the "content" schema, registers the routes above, the "content"
 * config section and the tenant data, and the tenant-ban check in the auth hook. Create it before
 * de_backend_tenancy_load(); destroy it before the tenancy, the auth module and the server.
 */
DE_API de_result de_backend_content_create(de_backend_server *srv,
                                           const de_backend_content_desc *desc,
                                           de_backend_content **out);
DE_API void de_backend_content_destroy(de_backend_content *c);

/**
 * Registers a content type. DE_ERR_ALREADY_EXISTS for the same id and tenant twice;
 * DE_ERR_NOT_FOUND when `schema_type` is not in `registry`; DE_ERR_UNSUPPORTED for a serialized
 * field of a kind metadata cannot hold; DE_ERR_VERSION_MISMATCH for an incompatible schema change
 * without `migrate_metadata` (or without a higher type version).
 */
DE_API de_result de_backend_content_register_type(de_backend_content *c,
                                                  const de_backend_content_type_desc *desc);

/**
 * Writes the metadata schema of `type` as seen by `tenant` (DBE-R24): {"type","version",
 * "schema":<JSON Schema 2020-12 object>,"filters":[{"field","match":"search"|"exact"}]}.
 * DE_ERR_NOT_FOUND when the tenant has no such type.
 */
DE_API de_result de_backend_content_write_schema(const de_backend_content *c, const char *tenant,
                                                 const char *type, de_backend_jw *jw);

/**
 * Pins a version for `holder` (1..64 bytes, for example "session:42"), so it is not collected
 * while the holder runs (DBE-R5.AC2). DE_ERR_NOT_FOUND when the version does not exist or was
 * collected. Pinning twice is fine.
 */
DE_API de_result de_backend_content_pin(de_backend_content *c, const char *tenant, i64 item_id,
                                        i64 version, const char *holder);
DE_API de_result de_backend_content_unpin(de_backend_content *c, const char *tenant, i64 item_id,
                                          i64 version, const char *holder);
/** Drops the bytes of every version that nothing keeps (see above). `removed` may be NULL. */
DE_API de_result de_backend_content_collect(de_backend_content *c, u32 *removed);
/** Whether `account_id` is banned in `tenant`. */
DE_API de_result de_backend_content_is_banned(de_backend_content *c, const char *tenant,
                                              i64 account_id, bool *out);

/* ---------- Lobbies, matchmaking, leaderboards and cloud saves (DENG-952) ---------- */

/*
 * Lobbies (DBE-R13). A lobby has a host, a seat range inside the tenant's min_seats..max_seats, an
 * optional content item and version, and opaque settings (a JSON object of at most 4096 bytes that
 * de_backend stores and returns but never reads). Players join by invite, by a 6-character join
 * code, or through the matchmaking queue. A lobby never holds more players than its max_seats,
 * and its max_seats is never above the tenant's (DBE-R13.AC1). A join code expires when the lobby
 * starts or join_code_ttl_s (at most 30 minutes) after it was made (DBE-R13.AC3).
 *
 * Matchmaking: the tenant declares the queue key fields. Entries with the same key (every field
 * equal, integers and [A-Za-z0-9_.-] strings) form one lobby when there are enough of them: the
 * value of size_field when declared, else min_seats. The oldest entry becomes the host. Entries
 * with a different key never meet (DBE-R13.AC2).
 *
 * Start: the host starts the lobby; de_backend picks the session host (the assign_host hook, or
 * the lobby host), pins the content version (holder "lobby:<id>") and closes the join code. Each
 * seated player then asks for a join ticket: 32 random bytes, valid for 60 seconds and once only
 * (DBE §8, DBE-R29.AC2). The session host checks it with de_backend_lobbies_redeem_ticket().
 *
 * Connect tokens (DENG-1097): with a connect_key, the ticket response also carries a de_net connect
 * token (de_net_connect_token_generate in de_net.h) and the session host's public address, so the
 * client can join an online session over encrypted UDP (de_session_net.h, require_connect_token).
 * The token is sealed with the connect key (XChaCha20-Poly1305: only a key holder can make or
 * read one), names the caller's account as its client id and de_backend_tenant_token_user(tenant)
 * as its user, and expires connect_token_ttl_s after it is issued. It also carries a new random
 * connection key that only this client gets, so a captured token is useless. de_backend never
 * stores or logs a token. A token admits one connection per account at a time; the join ticket
 * sent over that connection still decides the lobby and the seat, and the session pool refuses a
 * ticket of another account (de_session_pool_route in de_session_pool.h). The connect key is the
 * server_key of every session host's de_session_udp_desc in the deployment; keep it with the
 * deployment's other secrets.
 *
 * Routes (tenant scope, class lobby, all need a token):
 *   POST   lobbies                {"min_seats"?,"max_seats"?,"content"?:{"item","version"},
 *                                 "settings"?:{...}}  201 lobby; 422 too_many_seats
 *   GET    lobbies/mine           the open and started lobbies the caller sits in
 *   GET    lobbies/{id}           seated players and invitees; 404 for anyone else
 *   PATCH  lobbies/{id}           host, open lobby: {"max_seats"?,"settings"?,"content"?}
 *   POST   lobbies/{id}/invites   seated player: {"account_id"}  201
 *   POST   lobbies/{id}/join      invitee  200 lobby; 409 lobby_full, 409 lobby_not_open
 *   POST   lobbies/join           {"code"}  200 lobby; 404 join_code_unknown,
 *                                 410 join_code_expired, 409 lobby_full
 *   POST   lobbies/{id}/leave     204; the host passes to the next seat, an empty lobby closes
 *   POST   lobbies/{id}/start     host  200 lobby; 409 not_enough_players
 *   POST   lobbies/{id}/ticket    seated player, started lobby  201 {"ticket","expires_in",
 *                                 "lobby_id","session_host","seat"}; with a connect_key also
 *                                 "connect_token" (128 bytes, base64url), "connect_expires_in"
 *                                 and "session_address" (the public address of the lobby's
 *                                 session host: session_address_fn, else session_address)
 *   POST   matchmaking/queue      {"key":{...}}  202 {"status":"queued"} or
 *                                 200 {"status":"matched","lobby_id"}
 *   GET    matchmaking/queue      {"status":"queued"|"matched"|"none","lobby_id"?}
 *   DELETE matchmaking/queue      204
 *
 * Tenant config section "lobbies" (defaults shown; max_seats at most 64):
 *   "lobbies": {"min_seats": 2, "max_seats": 8, "queue_fields": ["mode"], "size_field": "size",
 *               "join_code_ttl_s": 1800}
 */

typedef struct de_backend_lobbies de_backend_lobbies;

#define DE_BACKEND_LOBBY_SEATS_MAX  64u
#define DE_BACKEND_JOIN_TICKET_TTL  60
#define DE_BACKEND_JOIN_CODE_TTL    1800
/** Size of the connect key (DE_NET_SERVER_KEY_BYTES). */
#define DE_BACKEND_CONNECT_KEY_BYTES 32u
/** Default lifetime of a connect token, in seconds. */
#define DE_BACKEND_CONNECT_TOKEN_TTL 60
/** Longest connect token lifetime, in seconds. */
#define DE_BACKEND_CONNECT_TOKEN_TTL_MAX 3600u
/** Longest session_address, in characters. */
#define DE_BACKEND_SESSION_ADDRESS_MAX 71u

/** Picks the session host from the seated `accounts` (seat order). A value that is not one of
 * them means the lobby host. */
typedef i64 (*de_backend_assign_host_fn)(const char *tenant, i64 lobby_id, const i64 *accounts,
                                         u32 count, void *user);

/** A lobby's content (DENG-1095): the item and version the host chose at create or patch. `item`
 * is 0 for a lobby without content (`version` is then 0 too). */
typedef struct de_backend_lobby_content {
    i64 item;
    i64 version;
} de_backend_lobby_content;

/** Like de_backend_assign_host_fn, with the lobby's content. `content` is never NULL. */
typedef i64 (*de_backend_assign_host_ex_fn)(const char *tenant, i64 lobby_id, const i64 *accounts,
                                            u32 count, const de_backend_lobby_content *content,
                                            void *user);

/** Maps a started lobby's session host (the value assign_host chose) to the public address clients
 * connect to. Writes a NUL-terminated address (the session_address characters, at most
 * DE_BACKEND_SESSION_ADDRESS_MAX) to `out` (`cap` bytes) and returns its length; 0 = no address
 * for this host, use the desc's session_address. An address that does not fit or has invalid
 * characters fails the ticket route with 500 internal_error. Called while the request runs: it
 * must be quick and must not call back into the backend. */
typedef size_t (*de_backend_session_address_fn)(const char *tenant, i64 lobby_id, i64 session_host,
                                                char *out, size_t cap, void *user);

typedef struct de_backend_lobbies_desc {
    de_backend_auth *auth;       /**< required */
    de_backend_tenancy *tenancy; /**< required: config, export and purge */
    de_backend_content *content; /**< NULL = content versions are not pinned at start */
    de_backend_assign_host_fn assign_host; /**< NULL = the lobby host */
    void *assign_host_user;
    /** Optional, additive (DENG-1095): when set it is called instead of assign_host and also gets
     * the lobby's content item and version (item 0 = no content). NULL = assign_host. */
    de_backend_assign_host_ex_fn assign_host_ex;
    void *assign_host_ex_user;
    de_backend_clock_fn clock; /**< NULL = time() */
    void *clock_user;
    /** DE_BACKEND_CONNECT_KEY_BYTES bytes, copied: the session hosts' server key. NULL = the
     * ticket route issues no connect tokens. Needs the net module. */
    const u8 *connect_key;
    /** The session host's public address for clients (`203.0.113.7:7777`, `[2001:db8::7]:7777`
     * or `play.example.com:7777`): letters, digits and `.:[]%-` only. Required with connect_key
     * unless session_address_fn is set; with both it is the fallback for a host the callback has
     * no address for. */
    const char *session_address;
    /** NULL = every ticket carries session_address. Else picks the address per lobby (several
     * session hosts). Optional, additive: needs connect_key. */
    de_backend_session_address_fn session_address_fn;
    void *session_address_user;
    /** Connect token lifetime in seconds. 0 = DE_BACKEND_CONNECT_TOKEN_TTL; at most
     * DE_BACKEND_CONNECT_TOKEN_TTL_MAX. */
    u32 connect_token_ttl_s;
} de_backend_lobbies_desc;

/** A redeemed join ticket. */
typedef struct de_backend_join_ticket {
    i64 lobby_id;
    i64 account_id;
    i64 seat;
} de_backend_join_ticket;

/** Adds lobbies and matchmaking to `srv`. Create it before de_backend_tenancy_load().
 * DE_ERR_INVALID_ARGUMENT for a missing auth or tenancy, an all-zero connect_key, a connect_key
 * without a valid session_address (and no session_address_fn), a session_address that is set
 * but invalid or a connect_token_ttl_s over the maximum;
 * DE_ERR_UNSUPPORTED for a connect_key without the net module. */
DE_API de_result de_backend_lobbies_create(de_backend_server *srv,
                                           const de_backend_lobbies_desc *desc,
                                           de_backend_lobbies **out);
DE_API void de_backend_lobbies_destroy(de_backend_lobbies *l);

/**
 * For the session host: checks a join ticket and uses it up. DE_ERR_NOT_FOUND when the ticket is
 * unknown, was used before or is older than 60 seconds.
 */
DE_API de_result de_backend_lobbies_redeem_ticket(de_backend_lobbies *l, const char *tenant,
                                                  const char *ticket,
                                                  de_backend_join_ticket *out);
/** A started lobby's session inputs (DENG-1106), for a session host in another process that
 * creates the session when the first player joins. */
typedef struct de_backend_lobby_session {
    i64 accounts[DE_BACKEND_LOBBY_SEATS_MAX]; /**< seated accounts in seat order */
    u32 count;
    de_backend_lobby_content content; /**< item 0 = no content */
    i64 session_host;                 /**< the value assign_host chose (else the lobby host) */
} de_backend_lobby_session;

/**
 * For the session host (DENG-1106): the seats and content of a started lobby, in the same order
 * the assign_host hook got them. Additive. DE_ERR_NOT_FOUND when the lobby does not exist or is
 * not started (open or closed).
 */
DE_API de_result de_backend_lobbies_session(de_backend_lobbies *l, const char *tenant,
                                            i64 lobby_id, de_backend_lobby_session *out);
/** Closes a lobby (the session ended) and unpins its content version. */
DE_API de_result de_backend_lobbies_close(de_backend_lobbies *l, const char *tenant,
                                          i64 lobby_id);
/** The connect token `user` value that names `tenant` (DENG-1097): the first 8 bytes of a
 * domain-separated SHA-256 of the tenant id, never 0. Stable across processes and versions.
 * 0 for NULL. */
DE_API u64 de_backend_tenant_token_user(const char *tenant);

/*
 * Leaderboards (DBE-R14). A tenant declares its boards: sort order, reset period (none, daily,
 * weekly or monthly, at reset_weekday 1..7 (ISO, Monday = 1) and reset_hour, UTC), whether the
 * board is per content item, and whether a player keeps the best or the latest score. Each period
 * is stored apart, so a past period stays readable after a reset (DBE-R14.AC2).
 *
 * Scores come only from trusted code: de_backend_leaderboards_submit() is for the session host
 * process and server hooks. A client POST of a score is refused with 403 (DBE-R14.AC1).
 *
 * Routes (tenant scope, all need a token):
 *   GET  leaderboards/{id}[?range=top|around|friends&limit=&cursor=&period=current|previous|<start>
 *        &content=<item>&accounts=<id>,<id>,...]
 *        {"board","period_start","period_end","entries":[{"rank","account_id","score","at"}],
 *         "next_cursor"}; "around" centres on the caller; "friends" lists the caller and
 *         `accounts` (up to 100) with their board ranks
 *   POST leaderboards/{id}/scores   always 403 score_forbidden
 *
 * Tenant config section "leaderboards":
 *   "leaderboards": {"boards": {"<id>": {"order": "desc"|"asc", "reset": "none"|"daily"|"weekly"|
 *                    "monthly", "reset_weekday": 1, "reset_hour": 0, "per_content": false,
 *                    "keep": "best"|"latest"}}}
 */

typedef struct de_backend_leaderboards de_backend_leaderboards;

typedef struct de_backend_leaderboards_desc {
    de_backend_tenancy *tenancy; /**< required: config, export and purge */
    de_backend_clock_fn clock;   /**< NULL = time() */
    void *clock_user;
} de_backend_leaderboards_desc;

DE_API de_result de_backend_leaderboards_create(de_backend_server *srv,
                                                const de_backend_leaderboards_desc *desc,
                                                de_backend_leaderboards **out);
DE_API void de_backend_leaderboards_destroy(de_backend_leaderboards *lb);

/**
 * Records `score` for `account_id` on `board` in the current period (trusted callers only).
 * `content_item` is 0 for a board that is not per content item. DE_ERR_NOT_FOUND when the tenant
 * has no such board.
 */
DE_API de_result de_backend_leaderboards_submit(de_backend_leaderboards *lb, const char *tenant,
                                                const char *board, i64 content_item,
                                                i64 account_id, i64 score);
/** Whether `board` is per content item (DENG-1095): a score for it needs a content item, and a
 * score for any other board must not have one. DE_ERR_NOT_FOUND when the tenant has no such
 * board. */
DE_API de_result de_backend_leaderboards_per_content(de_backend_leaderboards *lb,
                                                     const char *tenant, const char *board,
                                                     bool *per_content);
/** The start of the period that holds `at` (0 for a board that never resets). */
DE_API de_result de_backend_leaderboards_period(de_backend_leaderboards *lb, const char *tenant,
                                                const char *board, i64 at, i64 *start,
                                                i64 *end);

/*
 * Cloud saves (DBE-R15). Each account has named slots per tenant (^[a-z0-9][a-z0-9_.-]{0,63}$).
 * A save is an opaque blob with a schema id, a version counter and a SHA-256. A write names the
 * version it replaces (0 for a new slot); a mismatch is 409 version_conflict with both versions
 * and the current save, and the stored save stays (DBE-R15.AC1). A save over the tenant's
 * max_bytes is 413 save_too_large (DBE-R15.AC2).
 *
 * Limits (DENG-1356): the tenant's "saves" section sets max_bytes and max_slots; the server's
 * de_backend_saves_limits set the ceiling a tenant may reach. A tenant without the section gets
 * 1 MiB and 16 slots (clamped to the ceiling). Over a limit the error body's "details" holds
 * {"limit":n}: save_too_large carries the byte limit, too_many_slots the slot limit.
 *
 * Routes (tenant scope, class saves, all need a token; the caller's own slots only):
 *   GET    saves                 {"slots":[{"slot","schema","version","size","hash","updated_at"}]}
 *   GET    saves/{slot}          the slot with "data" (base64url); 404 save_not_found
 *   PUT    saves/{slot}          {"schema","base_version","data"}  200 slot; 409 version_conflict
 *                                details {"base_version","current_version","current":{...}};
 *                                413 save_too_large {"limit":max_bytes}
 *                                422 too_many_slots {"limit":max_slots}
 *   DELETE saves/{slot}?version=n  204; 409 version_conflict
 *
 * Tenant config section "saves": {"max_bytes": 1048576 (at most the ceiling), "max_slots": 16
 * (at most the ceiling)}. A single-body PUT is one request body, so its memory is bounded by the
 * byte ceiling (base64 text plus the decoded copy), not by a tenant's choice.
 *
 * Chunked saves (DENG-1359): a large save is uploaded as an upload session of parts and read back
 * part by part, so the memory of one request is bounded by the chunk size (chunk_bytes, 256 KiB
 * by default), not by the save. Every part is chunk_bytes long except the last.
 *   POST   saves/{slot}/uploads  {"schema","base_version","size"}  201 {"upload_id","slot","size",
 *                                "chunk_bytes","chunks","expires_at"}. A size over max_bytes is
 *                                413 save_too_large {"limit"}; a stale base_version is 409
 *                                version_conflict; 422 too_many_slots, 409 too_many_uploads
 *                                {"limit":4}. A new session for a slot replaces the older one.
 *   PUT    saves/{slot}/uploads/{id}/parts/{idx}  {"data": base64url}  200 {"index","received",
 *                                "chunks"}. Send a part again to replace it (resume). Over the
 *                                limit by the bytes received so far, or after the tenant lowered
 *                                max_bytes: 413 save_too_large and the session is dropped. 422
 *                                invalid_chunk_size {"expected"} for a wrong length.
 *   GET    saves/{slot}/uploads/{id}  {"received","next_missing","chunks","expires_at",...}
 *   POST   saves/{slot}/uploads/{id}/commit  the compare-and-set of the whole save against the
 *                                base_version, atomic: 200 slot ({"chunk_bytes","chunks"} added);
 *                                409 version_conflict (the session is dropped); 409
 *                                upload_incomplete {"missing":idx} (the session stays); 400 invalid_chunk.
 *   DELETE saves/{slot}/uploads/{id}  204, drops the session and its parts.
 *   GET    saves/{slot}/chunks/{idx}[?version=n]  {"version","size","hash","chunk_bytes",
 *                                "chunks","index","data"}; with ?version, a save that changed
 *                                is 409 version_conflict. Works for every save (a single-body
 *                                one is cut into parts of the server's chunk size).
 * A session lives upload_ttl_s (default 1 h) after its last part, then it and its parts are
 * deleted (when the tenant next opens an upload, or when the session is used). Parts waiting in
 * a session are not a slot: only a committed save counts against max_slots. GET saves/{slot} of a
 * chunked save returns the metadata with "chunk_bytes", "chunks" and "data": null.
 */

typedef struct de_backend_saves de_backend_saves;

/** The default ceiling of a tenant's max_bytes (4 MiB), and the most a ceiling may be (64 MiB).
 * A ceiling above 6 MiB also needs de_backend_limits.max_json_string_bytes (default 8 MiB) to
 * cover the base64url text of a full save. */
#define DE_BACKEND_SAVE_BYTES_MAX      4194304u
#define DE_BACKEND_SAVE_BYTES_HARD_MAX 67108864u
/** The default ceiling of a tenant's max_slots, and the most a ceiling may be. */
#define DE_BACKEND_SAVE_SLOTS_MAX      256u
#define DE_BACKEND_SAVE_SLOTS_HARD_MAX 4096u
/** Chunked saves (DENG-1359): the raw bytes of one part (default 256 KiB, range 4 KiB..1 MiB) and
 * how long an unfinished upload lives after its last part (default one hour). */
#define DE_BACKEND_SAVE_CHUNK_DEFAULT  262144u
#define DE_BACKEND_SAVE_CHUNK_MIN      4096u
#define DE_BACKEND_SAVE_CHUNK_MAX      1048576u
#define DE_BACKEND_SAVE_UPLOAD_TTL_S   3600u

/** Server-wide ceilings for the per-tenant save limits (DENG-1356). Zero fields are the defaults
 * above, so a zeroed struct keeps today's behaviour. A tenant config over a ceiling is refused. */
typedef struct de_backend_saves_limits {
    u32 max_bytes_ceiling; /**< 0 = DE_BACKEND_SAVE_BYTES_MAX; at most ..._HARD_MAX */
    u32 max_slots_ceiling; /**< 0 = DE_BACKEND_SAVE_SLOTS_MAX; at most ..._HARD_MAX */
    u32 chunk_bytes;       /**< 0 = DE_BACKEND_SAVE_CHUNK_DEFAULT; ..._CHUNK_MIN..._CHUNK_MAX */
    u32 upload_ttl_s;      /**< 0 = DE_BACKEND_SAVE_UPLOAD_TTL_S */
} de_backend_saves_limits;

typedef struct de_backend_saves_desc {
    de_backend_tenancy *tenancy; /**< required: config, export and purge */
    de_backend_saves_limits limits; /**< ceilings; zeroed = the defaults */
    de_backend_clock_fn clock;   /**< NULL = time() */
    void *clock_user;
} de_backend_saves_desc;

DE_API de_result de_backend_saves_create(de_backend_server *srv, const de_backend_saves_desc *desc,
                                         de_backend_saves **out);
DE_API void de_backend_saves_destroy(de_backend_saves *s);

/* ---------- Session-host routes (DENG-1035, Disegno DBE-R14, DBE §8) ---------- */

/*
 * HTTP routes for a session host that runs in another process. They do the same work as the C
 * calls de_backend_leaderboards_submit() and de_backend_lobbies_redeem_ticket(), which the
 * in-process host (de_session_pool) keeps using. The credential is a service token
 * (de_backend_auth_mint_service_token) with service "session-host" for the route's tenant; player
 * and operator tokens are refused, and so is a token of another tenant or service, an expired
 * or a forged one. Class api. Both are POST, so they take an Idempotency-Key.
 *
 *   POST session-host/scores           {"board","content_item"?,"account_id","score"}  204
 *                                       404 board_not_found; 422 invalid_body, unknown_account
 *   POST session-host/tickets/redeem   {"ticket"}  200 {"lobby_id","account_id","seat"}
 *                                       404 ticket_not_found (unknown, used or older than 60 s)
 *
 * Denied: 401 unauthenticated (no Bearer), invalid_service_token, token_expired;
 * 403 tenant_mismatch, service_mismatch.
 */
typedef struct de_backend_session_host_api de_backend_session_host_api;

typedef struct de_backend_session_host_api_desc {
    de_backend_auth *auth;                   /**< required: checks that a scored account exists */
    de_backend_lobbies *lobbies;             /**< required */
    de_backend_leaderboards *leaderboards;   /**< required */
} de_backend_session_host_api_desc;

/** Adds the routes to `srv`. Create it after auth, lobbies and leaderboards, before
 * de_backend_tenancy_load(); destroy it before them. */
DE_API de_result de_backend_session_host_api_create(de_backend_server *srv,
                                                    const de_backend_session_host_api_desc *desc,
                                                    de_backend_session_host_api **out);
DE_API void de_backend_session_host_api_destroy(de_backend_session_host_api *api);

/* ---------- Match history (DENG-1094, Disegno DBE-R48) ---------- */

/*
 * Match history. The session host records each finished match (de_backend_matches_record(), from
 * de_session_pool's on_result in the default wiring): lobby, end time and reason, every seat with
 * its account and score, the action count, seed, commitment, final state hash, and the lobby's
 * content item and version (DENG-1095). Seats without an account (bots) are kept out; a match
 * with no account seat is not stored.
 *
 * Retention (DBE-R48.AC4): each record removes the tenant's matches older than keep_days, and
 * keeps at most max_per_account matches per seated account (the oldest seat rows go first; a
 * match left with no seat goes too).
 *
 * Route (tenant scope, class api, needs a token; only matches the caller has a seat in):
 *   GET me/matches[?limit=&cursor=]
 *       {"matches":[{"match_id","lobby_id","ended_at","reason":"finished"|"abandoned"|"aborted",
 *         "content_item"|null,"content_version"|null,"seat","score"|null,"actions",
 *         "seed"|null,"commitment"|null,"final_state_hash"|null (64 hex),"worker_crashed",
 *         "seats":[{"seat","account_id","score"|null}]}],"next_cursor"}   newest first
 *
 * Tenant config section "match_history": {"keep_days": 365 (1..3650),
 * "max_per_account": 1000 (1..10000)}
 *
 * Tenant data "matches": the tenant export has every match and seat; a player's export has their
 * matches with their own seat; account purge removes the account's seats; a merge moves them.
 */

typedef struct de_backend_matches de_backend_matches;

typedef struct de_backend_matches_desc {
    de_backend_tenancy *tenancy; /**< required: config, export and purge */
    de_backend_clock_fn clock;   /**< NULL = time() */
    void *clock_user;
} de_backend_matches_desc;

/** One finished match. `accounts` and `scores` have `seats` entries; an account <= 0 is a seat
 * without a player. `scores`, `seed`, `commitment` and `final_state_hash` (32 bytes each) may be
 * NULL. `content_item` 0 = no content (`content_version` is then ignored). */
typedef struct de_backend_match_record {
    i64 lobby_id;
    u32 reason; /**< de_session_end_reason: 1 finished, 2 abandoned, 3 aborted */
    u32 seats;
    const i64 *accounts;
    const i32 *scores;
    u32 actions;
    const u8 *seed;
    const u8 *commitment;
    const u8 *final_state_hash;
    i64 content_item;
    i64 content_version;
    bool worker_crashed;
} de_backend_match_record;

DE_API de_result de_backend_matches_create(de_backend_server *srv,
                                           const de_backend_matches_desc *desc,
                                           de_backend_matches **out);
DE_API void de_backend_matches_destroy(de_backend_matches *m);

/**
 * Stores one finished match of `tenant` and applies the tenant's retention. `out_id` (may be NULL)
 * gets the new match_id, or 0 when the match had no account seat. Runs in a SAVEPOINT, so it may
 * be called inside or outside a transaction (trusted callers only).
 */
DE_API de_result de_backend_matches_record(de_backend_matches *m, const char *tenant,
                                           const de_backend_match_record *rec, i64 *out_id);

/* ---------- Profiles (DENG-950, Disegno DBE-R3) ---------- */

/*
 * Player profiles. A deployment account has one profile per tenant it has used, created at its
 * first sign-in to that tenant; each tenant's profile is independent (DBE-R3.AC3) and is never
 * readable from another tenant (DBE-R3.AC2). A profile has a display name, an avatar (a content
 * item of the tenant's "avatar_type" that the player owns, link_shared or public, so it has the
 * content upload limits and moderation) and extra fields that the game declares with a reflected
 * struct. A field the schema does not declare, or a value of the wrong type, is 422
 * invalid_profile with details {"field","expected"} (DBE-R3.AC1). Display names pass the
 * schema's text filter hook with the content module's hook limits (DBE-R25). Other players see
 * the display name, the avatar and the public fields only.
 *
 * Routes (tenant scope, class api, all need a token):
 *   GET   me/profile      {"account_id","display_name","avatar_item"|null,"fields":{...},
 *                          "created_at","updated_at"}
 *   PATCH me/profile      any of {"display_name","avatar_item"|null,"fields":{...}}; "fields"
 *                         replaces all extra fields. 200 the profile; 422 invalid_display_name,
 *                         display_name_rejected (details {"reasons":[...]}), invalid_avatar,
 *                         invalid_profile
 *   GET   profiles/{id}   {"account_id","display_name","avatar_item"|null,"fields":{public}};
 *                         404 profile_not_found
 * An avatar that is later taken down or made private reads as null.
 *
 * Tenant config section "profiles": {"avatar_type": "<content type id>" (none = no avatars),
 * "display_name_max": 32 (1..64 code points)}
 */

typedef struct de_backend_profiles de_backend_profiles;

typedef struct de_backend_profiles_desc {
    de_backend_auth *auth;       /**< required: profiles are created at the first sign-in */
    de_backend_tenancy *tenancy; /**< required: config, export and purge */
    /** Avatars and the display name text filter; NULL = no avatars and no filter. */
    de_backend_content *content;
    de_backend_clock_fn clock; /**< NULL = time() */
    void *clock_user;
} de_backend_profiles_desc;

typedef struct de_backend_profile_schema_desc {
    const char *tenant; /**< the one tenant this schema is for; NULL = every other tenant */
    /** The reflected struct whose DE_FIELD_SERIALIZE fields are the extra fields (bool, numbers,
     * char[N]). Both NULL: the tenant has no extra fields. */
    const struct de_type_registry *registry;
    const char *schema_type;
    const char *public_fields; /**< comma-separated field names other players see; NULL = none */
    /** Display name filter (ctx->text is the name); NULL = every name passes. */
    de_backend_content_hook_fn text_filter;
    void *user;
} de_backend_profile_schema_desc;

/** Adds the "profiles" schema, config section, tenant data and routes, and the sign-in hook. */
DE_API de_result de_backend_profiles_create(de_backend_server *srv,
                                            const de_backend_profiles_desc *desc,
                                            de_backend_profiles **out);
/** Registers the extra-field schema and display name filter of one tenant (or of all). At most
 * 16; DE_ERR_ALREADY_EXISTS for a second schema of the same tenant. */
DE_API de_result de_backend_profiles_register(de_backend_profiles *p,
                                              const de_backend_profile_schema_desc *desc);
DE_API void de_backend_profiles_destroy(de_backend_profiles *p);

/* ---------- game.toml [backend] (DENG-954, Disegno DBE-R23) ---------- */

/*
 * A game declares its backend in game.toml:
 *   [backend]
 *   tenant = "cards"                 # required; ^[a-z][a-z0-9_-]{1,31}$
 *   environment = "production"       # or "dev"
 *   providers = ["apple", "device"]  # required; "apple", "steam", "device", "dev"
 *   apple_audiences = ["com.x.cards"]
 *   steam_app_id = 480
 *   max_body_bytes = 1048576
 *   [backend.hooks]                  # timeout_ms 1..60000, cpu_ms 1..60000 (default timeout_ms;
 *                                    # CPU time of one call in its worker, DENG-1152),
 *                                    # memory_bytes 65536..1073741824,
 *   publish_default = "review"       # publish_default allow|review|deny, module, session_plugin
 *   [backend.dev]
 *   port = 8787                      # dev mode port, 1024..65535
 *   [backend.json_limits]            # this tenant's JSON body caps (DENG-1150, DBE-R30), each
 *   max_depth = 16                   # optional; only lower the server's: max_depth 1..256, the
 *   max_string_bytes = 65536         # others 1..4294967295 (a higher value is clamped per request)
 *   max_array_len = 1024
 *   max_members = 256
 *   max_values = 100000
 * The server's own JSON caps (the de_backend_limits fields, used by dev mode) are flat keys of
 * [backend]: max_json_depth (1..256), max_json_string_bytes, max_json_array_len,
 * max_json_members and max_json_values (each 1..4294967295). They are not part of the tenant
 * config. Omitted keys keep the defaults.
 * An unknown key or an out-of-range value fails with DE_ERR_PARSE and the message
 * "<file>:<line>: backend.<key>: <why>" (DBE-R23.AC1).
 */
#define DE_BACKEND_GAME_AUDIENCES_MAX 16u

typedef struct de_backend_game_config {
    char tenant[33];
    bool dev; /**< environment = "dev" */
    u32 providers; /**< de_backend_auth_provider bits */
    char apple_audiences[DE_BACKEND_GAME_AUDIENCES_MAX][256];
    u32 apple_audience_count;
    u32 steam_app_id;   /**< 0 = none */
    u32 max_body_bytes; /**< 0 = the deployment default */
    bool has_hooks;     /**< a [backend.hooks] table was given */
    u32 hook_timeout_ms;   /**< 0 = the default (1000) */
    u32 hook_cpu_ms;       /**< 0 = the default (hook_timeout_ms; DENG-1152) */
    u32 hook_memory_bytes; /**< 0 = the default (64 MiB) */
    char publish_default[8]; /**< "" = the default ("allow") */
    char hook_module[65];
    char session_plugin[65];
    u16 dev_port; /**< 0 = an ephemeral port */
    /** [backend.json_limits]: the tenant's JSON caps; 0 = the server's limit. */
    de_backend_json_caps json_limits;
    /** max_json_* keys of [backend]: the dev server's de_backend_limits JSON caps (0 = the
     * default). Not part of the tenant config. */
    de_backend_json_caps server_json;
} de_backend_game_config;

/** Parses the [backend] table of a game.toml text. `source` names the file in errors (NULL =
 * "game.toml"). DE_ERR_NOT_FOUND when there is no [backend] table. */
DE_API de_result de_backend_game_config_parse(const char *text, size_t len, const char *source,
                                              de_backend_game_config *out);
/** Writes the tenant config (de_backend_tenancy_apply input) for `cfg` to `jw`. */
DE_API de_result de_backend_game_config_write_tenant(const de_backend_game_config *cfg,
                                                     de_backend_jw *jw);
/** Reads back a tenant config that de_backend_game_config_write_tenant wrote (DBE-R23.AC2). */
DE_API de_result de_backend_game_config_from_tenant(de_str json, de_backend_game_config *out);

/* ---------- Dev mode (DENG-954, Disegno DBE-R26) ---------- */

/*
 * One process runs the whole backend for local development: server, rate limits, auth with the
 * "dev" sign-in provider (POST /v1/{tenant}/auth/dev {"user":"alice"}), tenancy and content.
 * It binds loopback only; any other address is DE_ERR_INVALID_ARGUMENT (DBE-R26.AC2). The tenant
 * config comes from the game's [backend] block with environment forced to "dev".
 */
typedef struct de_backend_dev de_backend_dev;

typedef struct de_backend_dev_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    const de_backend_game_config *game;   /**< required: the game's [backend] block */
    const char *bind_address; /**< NULL = "127.0.0.1"; only 127.0.0.1, ::1 or "localhost" */
    u16 port;                 /**< 0 = game->dev_port, then an ephemeral port */
    const char *db_path;      /**< NULL = in-memory (fresh each run) */
    /** Content types to register (their `tenant` may be NULL). */
    const de_backend_content_type_desc *types;
    u32 type_count;
    /** Rate limits (DENG-1349): the default rules and the ceiling a tenant's config may reach.
     * NULL = the built-in defaults with the ceiling equal to them. Tests set it because every
     * client shares one loopback IP and would get 429 rate_limited. Only the dev server uses
     * it; production rate limits are unchanged. Copied during create. */
    const de_backend_ratelimit_desc *ratelimit;
    /** Cloud-save ceilings (DENG-1356): raise them so a test tenant can set a large "saves"
     * max_bytes or max_slots. NULL = the defaults (4 MiB, 256 slots). Dev mode only. Copied
     * during create. The dev backend serves the saves routes. */
    const de_backend_saves_limits *saves;
} de_backend_dev_desc;

/** Creates and starts listening (de_backend_server_port gives the port). The caller runs
 * de_backend_server_poll on the dev server in its loop. */
DE_API de_result de_backend_dev_create(const de_backend_dev_desc *desc, de_backend_dev **out);
DE_API void de_backend_dev_destroy(de_backend_dev *dev);
DE_API de_backend_server *de_backend_dev_server(de_backend_dev *dev);
DE_API de_backend_content *de_backend_dev_content(de_backend_dev *dev);
DE_API de_backend_tenancy *de_backend_dev_tenancy(de_backend_dev *dev);
/** The dev backend's auth handle (DENG-1262): for game code that starts a table or session host
 * against it. Owned by `dev`; valid until de_backend_dev_destroy. NULL for NULL. */
DE_API de_backend_auth *de_backend_dev_auth(de_backend_dev *dev);
/** The dev backend's lobbies module (DENG-1262): redeem join tickets, read a started lobby's
 * session and close it, as a session host would. Owned by `dev`. No connect key is set, so the
 * ticket route issues no connect tokens. NULL for NULL. */
DE_API de_backend_lobbies *de_backend_dev_lobbies(de_backend_dev *dev);
/** The dev backend's rate limiter (DENG-1349), for de_backend_ratelimit_set_tenant and
 * de_backend_ratelimit_effective. Owned by `dev`. NULL for NULL. */
DE_API de_backend_ratelimit *de_backend_dev_ratelimit(de_backend_dev *dev);

/* ---------- Conformance suite (DENG-958, Disegno DBE-R39) ---------- */

/*
 * Checks a deployment (or dev mode) against the backend's rules, so a new game, a module change
 * or a new deployment can be checked in one run. Three parts:
 *
 *   api     every route of the API spec: auth (401 without a token, 403 tenant_mismatch with a
 *           token of the other tenant), the error model, method and size limits, pagination
 *           (limit, cursor, no duplicate items), Idempotency-Key replay and mismatch, rate limits,
 *           and cross-tenant isolation for one account signed in to two tenants.
 *   hooks   a game's content hooks with valid, invalid, malformed and limit-sized inputs: the
 *           results, the reasons, the time and memory limits, and repeatability.
 *   plugin  session host plug-ins: reported as skipped until the plug-in ABI exists (DENG-953).
 *
 * Each check is reported to a callback. The suite never prints tokens.
 */

typedef enum de_backend_conformance_status {
    DE_BACKEND_CONFORMANCE_PASS = 0,
    DE_BACKEND_CONFORMANCE_FAIL,
    DE_BACKEND_CONFORMANCE_SKIP
} de_backend_conformance_status;

/** One check result. Strings are valid during the callback only. */
typedef struct de_backend_conformance_check {
    const char *part;   /**< "api", "hooks" or "plugin" */
    const char *name;   /**< for example "auth.unauthenticated" */
    const char *target; /**< "GET /v1/{tenant}/items", "sample.level validate", or "" */
    de_backend_conformance_status status;
    const char *detail; /**< why it failed or was skipped; "" for a pass */
} de_backend_conformance_check;

typedef void (*de_backend_conformance_report_fn)(const de_backend_conformance_check *check,
                                                 void *user);

typedef struct de_backend_conformance_totals {
    u32 passed;
    u32 failed;
    u32 skipped;
} de_backend_conformance_totals;

/** "pass", "fail", "skip", or "" for a bad value. */
DE_API const char *de_backend_conformance_status_name(de_backend_conformance_status s);

/**
 * Sends one complete HTTP/1.1 request (the suite always sends `Connection: close`) and reads the
 * whole response into `out`. DE_OK when a response was read; DE_ERR_IO when the target could not
 * be reached or did not answer in time; DE_ERR_OUT_OF_MEMORY when the response is larger than `cap`.
 */
typedef de_result (*de_backend_conformance_exchange_fn)(void *user, de_str request, char *out,
                                                        size_t cap, size_t *out_len);

/** A deployment over TCP: pass de_backend_conformance_tcp_exchange and a pointer to this. */
typedef struct de_backend_conformance_tcp {
    const char *host; /**< a numeric IPv4 or IPv6 address */
    u16 port;
    u32 timeout_ms; /**< per exchange; 0 = 30000 */
} de_backend_conformance_tcp;
DE_API de_result de_backend_conformance_tcp_exchange(void *user, de_str request, char *out,
                                                     size_t cap, size_t *out_len);

/**
 * A server in this process, with no socket: pass de_backend_conformance_server_exchange and a
 * pointer to this. Each request comes from its own loopback-range peer address, so per-IP rate
 * limits do not slow the suite (per-account and per-tenant limits still apply).
 */
typedef struct de_backend_conformance_server {
    de_backend_server *server;
    u32 next_peer; /**< start at 0 */
} de_backend_conformance_server;
DE_API de_result de_backend_conformance_server_exchange(void *user, de_str request, char *out,
                                                        size_t cap, size_t *out_len);

/**
 * Signs `user_name` in to `tenant` with the dev provider (POST /v1/{tenant}/auth/dev) and copies
 * the access token to `token` (NUL-terminated). The same name in two tenants is the same account.
 * DE_ERR_IO, DE_ERR_OUT_OF_MEMORY, DE_ERR_PARSE when the answer is not a token.
 */
DE_API de_result de_backend_conformance_dev_sign_in(de_backend_conformance_exchange_fn exchange,
                                                    void *exchange_user, const char *tenant,
                                                    const char *user_name, char *token,
                                                    size_t cap);

/** A request the suite makes in tenant A to create data (the isolation and idempotency checks). */
typedef struct de_backend_conformance_probe {
    de_backend_method method;
    /** After /v1/{tenant}/, for example "items". `{id}` is the id the last earlier probe that
     * answered with an "id" created. */
    const char *path;
    /** JSON body; every `{marker}` is replaced by the run's unique marker text. NULL = none. */
    const char *body;
    u16 status; /**< the expected status, for example 201 */
} de_backend_conformance_probe;

typedef struct de_backend_conformance_api_desc {
    de_backend_conformance_exchange_fn exchange; /**< required */
    void *exchange_user;
    /** The OpenAPI spec (de_backend_server_api_spec). {NULL, 0}: fetched from GET /v1/_api;
     * when that fails, the per-route checks are reported as skipped. */
    de_str api_spec;
    const char *tenant_a; /**< required: two different tenants of the deployment */
    const char *tenant_b;
    /** Required: access tokens of ONE account, signed in to tenant A and to tenant B. */
    const char *token_a;
    const char *token_b;
    const de_backend_conformance_probe *probes;
    u32 probe_count;
    /** Also burst one route until 429 rate_limited (run last; it uses up the account's budget). */
    bool check_rate_limits;
    /** The longest total time spent waiting on Retry-After; 0 = 300 seconds. */
    u32 max_wait_s;
    de_backend_conformance_report_fn report; /**< NULL = no per-check reports */
    void *report_user;
} de_backend_conformance_api_desc;

/**
 * Runs the API part (DBE-R39). Adds to `totals` (which the caller zeroes). DE_OK when the suite
 * ran, whatever the checks found; DE_ERR_INVALID_ARGUMENT or DE_ERR_OUT_OF_MEMORY otherwise.
 */
DE_API de_result de_backend_conformance_api(const de_backend_conformance_api_desc *desc,
                                            de_backend_conformance_totals *totals);

/** One hook input: a version's data and the item's metadata (JSON; {NULL, 0} = "{}"). */
typedef struct de_backend_conformance_sample {
    de_str data;
    de_str metadata;
} de_backend_conformance_sample;

typedef struct de_backend_conformance_hooks_desc {
    const de_backend_content_type_desc *type; /**< required: the game's content type */
    const char *tenant;                       /**< ctx.tenant; NULL = "conformance" */
    /** Data the validator must ALLOW (at least one; the malformed inputs are made from them). */
    const de_backend_conformance_sample *valid;
    u32 valid_count;
    /** Data the validator must DENY with at least one reason. */
    const de_backend_conformance_sample *invalid;
    u32 invalid_count;
    /** Review texts the text filter must pass, and ones it must DENY with a reason. */
    const de_str *good_texts;
    u32 good_text_count;
    const de_str *bad_texts;
    u32 bad_text_count;
    u32 timeout_ms;    /**< the time limit of each call; 0 = 1000 (the service default) */
    u64 memory_bytes;  /**< the memory limit of each call; 0 = 64 MiB (the service default) */
    u32 mutations;     /**< malformed inputs made from each valid sample; 0 = 64 */
    u64 seed;          /**< for the malformed inputs; the same seed gives the same inputs */
    /** Where the hooks run. DEFAULT: in a sandboxed worker where the platform has one (macOS,
     *  Linux), else in-process (Windows: the suite's Windows worker is a DENG-1157 follow-up).
     *  IN_PROCESS: here, for debugging, or for a
     *  hook that keeps state between calls (the sandbox gives each call a fresh process).
     *  PROCESS: a worker, or DE_ERR_UNSUPPORTED where there is none. */
    de_backend_hook_isolation isolation;
    de_backend_conformance_report_fn report;
    void *report_user;
} de_backend_conformance_hooks_desc;

/**
 * Runs the hook part (DBE-R39): every hook of the type with valid, invalid, malformed (empty,
 * cut, bit-flipped, random) and limit-sized inputs. A hook fails when it returns ERROR or a value
 * out of range, DENYs without a reason, takes longer than the time limit, asks its allocator for
 * more than the memory limit, keeps memory after it returns, or answers the same input twice
 * differently. The hooks run in the hook sandbox (hook workers, DENG-1043): a hook that crashes
 * or hangs is stopped and reported as a failure, and each call is a fresh process, so a hook
 * cannot keep state between calls. The suite also checks the sandbox itself (sandbox.time_limit,
 * sandbox.memory_limit, sandbox.files, sandbox.network) with probe hooks of its own: a slow probe
 * must be stopped at the time limit, a greedy one at the memory limit, and one that opens a file
 * or connects to a local socket must be refused. Where the suite's hooks still run in-process
 * (Windows, a DENG-1157 follow-up, or isolation IN_PROCESS) it reports `sandbox` as skipped, with
 * that reason.
 */
DE_API de_result de_backend_conformance_hooks(const de_backend_conformance_hooks_desc *desc,
                                              de_backend_conformance_totals *totals);

struct de_session_plugin; /* de_session.h */

/** Two snapshots of one game state that differ only in the hidden data of `seat`. */
typedef struct de_backend_conformance_hidden_pair {
    const void *a;
    u32 a_size;
    const void *b;
    u32 b_size;
    u32 seat;
} de_backend_conformance_hidden_pair;

/** One action of a crash script: `seat` plays `action`. */
typedef struct de_backend_conformance_crash_step {
    u32 seat;
    const void *action;
    u32 size;
} de_backend_conformance_crash_step;

typedef struct de_backend_conformance_plugins_desc {
    const struct de_session_plugin *plugin; /**< required: loaded or linked (de_session.h) */
    u32 seats;                              /**< 0 = the plug-in's min_seats */
    const void *config;                     /**< passed to create(); NULL = none */
    u32 config_size;
    /** States that must look the same to every seat but `seat` (the game knows its hidden data;
     * the suite cannot). Without pairs, hidden_data_leak is reported as skipped. */
    const de_backend_conformance_hidden_pair *hidden;
    u32 hidden_count;
    u32 games;     /**< games played from different seeds; 0 = 4 */
    u32 max_steps; /**< actions per game at most; 0 = 200 */
    u64 seed;      /**< the games' seeds come from this; the same seed gives the same games */
    de_backend_conformance_report_fn report;
    void *report_user;
    /** crash_isolation (DENG-1093, DBE-R17.AC3): a test plug-in that crashes on purpose, and the
     * script that makes it crash. Every step but the last must be accepted; the last must crash
     * the plug-in. Without a crasher (or on a platform without worker processes) the check is
     * reported as skipped. */
    const struct de_session_plugin *crasher;
    const de_backend_conformance_crash_step *crash_steps;
    u32 crash_step_count; /**< at least 2 */
} de_backend_conformance_plugins_desc;

/**
 * Runs the plug-in part (DBE-R39.AC2, DENG-953) on a session host game plug-in. It plays `games`
 * games, each seat playing its bot action (level 0) or its default action, and reports, with the
 * plug-in name as target:
 *   determinism        two states from one seed, given the same actions, stay identical
 *   snapshot_restore   restore(snapshot()) gives the same snapshot and the same views
 *   view_isolation     a game's views do not change when another session runs beside it, and
 *                      view() answers the same question the same way
 *   hidden_data_leak   for each hidden pair, the views of every other seat are equal (DBE-R18.AC2)
 *   timeouts           the default action of a seat given a turn timer is accepted (DBE-R21)
 *   rejected_unchanged a rejected action (random bytes) leaves the snapshot unchanged
 *   seed_in_view       no view contains the session seed (DBE-R19)
 *   crash_isolation    a crash ends only its own session (DBE-R17.AC3): the crasher runs in a
 *                      de_session_pool with worker processes (DENG-1099), one session on each of
 *                      two workers, and crashes one. The pool reports that session as aborted
 *                      (worker_crashed), the other session and this process are unaffected, the
 *                      pool restarts the worker, and the crashed session's input log keeps every
 *                      action accepted before the crash and replays (no END: aborted)
 * The plug-in under test runs in this process: one that crashes stops the suite. Only the
 * crasher runs in child processes.
 */
DE_API de_result de_backend_conformance_plugins(const de_backend_conformance_plugins_desc *desc,
                                                de_backend_conformance_totals *totals);

DE_EXTERN_C_END
#endif /* DE_BACKEND_H */
