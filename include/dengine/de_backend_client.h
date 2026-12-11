/* de_backend_client.h — the game-side client of a de_backend service (DENG-954, Disegno DBE-R22).
 *
 * The client signs in, keeps the tokens, and sends API calls without blocking the game: each call
 * runs as a DEngine background task and the game polls its handle (DBE-R22.AC1: no call blocks
 * the caller for more than 1 ms). Behind the handle the client
 *   - adds `Authorization: Bearer <access token>`;
 *   - on 401 token_expired refreshes the token pair once and retries the call once (AC2);
 *   - retries connection failures, timeouts, 429 and 5xx with exponential backoff, and gives every
 *     POST one Idempotency-Key that all its attempts share, so a retried POST creates one
 *     resource (AC3; the server replays the first answer);
 *   - tracks whether the service is reachable (de_backend_client_online);
 *   - reports typed errors: client-side ones, then one value per API error code (1:1, the
 *     DE_BACKEND_API_ERRORS list; a check test keeps it in step with src/backend).
 *
 * Transport: the built-in transport speaks plain HTTP/1.1 to a loopback base URL (dev mode). An
 * https:// URL needs a transport from the platform layer (follow-up: NSURLSession, WinHTTP);
 * without one, create fails with DE_ERR_UNSUPPORTED. The refresh token lives in a token store; the
 * default keeps it in memory only (follow-up: Keychain and Credential Manager stores).
 *
 * Threading: the client functions may be called from any thread. A call handle belongs to the
 * caller until de_backend_call_release().
 *
 * This header is not part of dengine.h. */
#ifndef DE_BACKEND_CLIENT_H
#define DE_BACKEND_CLIENT_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator;   /* de_memory.h */
struct de_task_system; /* de_task.h */

/* Every API error code the service sends, as X(NAME, "code"). */
#define DE_BACKEND_API_ERRORS(X) \
    X(ACCOUNT_BANNED, "account_banned") \
    X(ACCOUNT_LIMIT_EXCEEDED, "account_limit_exceeded") \
    X(ACCOUNT_NOT_FOUND, "account_not_found") \
    X(ADMIN_NETWORK_DENIED, "admin_network_denied") \
    X(ALREADY_RESOLVED, "already_resolved") \
    X(ALREADY_SEATED, "already_seated") \
    X(BOARD_NOT_FOUND, "board_not_found") \
    X(CHUNK_OUT_OF_ORDER, "chunk_out_of_order") \
    X(CONFIRMATION_REQUIRED, "confirmation_required") \
    X(CONTENT_UNAVAILABLE, "content_unavailable") \
    X(CREDENTIAL_IN_USE, "credential_in_use") \
    X(DISPLAY_NAME_REJECTED, "display_name_rejected") \
    X(ENTRY_NOT_FOUND, "entry_not_found") \
    X(EXPECTATION_FAILED, "expectation_failed") \
    X(FORBIDDEN, "forbidden") \
    X(HASH_MISMATCH, "hash_mismatch") \
    X(HEADERS_TOO_LARGE, "headers_too_large") \
    X(HOOK_BUSY, "hook_busy") \
    X(HOOK_FAILED, "hook_failed") \
    X(HOOK_MEMORY_LIMIT, "hook_memory_limit") \
    X(HOOK_TIMEOUT, "hook_timeout") \
    X(HTTP_VERSION_NOT_SUPPORTED, "http_version_not_supported") \
    X(IDEMPOTENCY_KEY_REUSED, "idempotency_key_reused") \
    X(IDEMPOTENCY_KEY_MISMATCH, "idempotency_key_mismatch") \
    X(INTERNAL_ERROR, "internal_error") \
    X(INVALID_ACCESS_TOKEN, "invalid_access_token") \
    X(INVALID_ACCOUNT_ID, "invalid_account_id") \
    X(INVALID_ACCOUNTS, "invalid_accounts") \
    X(INVALID_AVATAR, "invalid_avatar") \
    X(INVALID_BASE_VERSION, "invalid_base_version") \
    X(INVALID_BODY, "invalid_body") \
    X(INVALID_CHANGELOG, "invalid_changelog") \
    X(INVALID_CHUNK, "invalid_chunk") \
    X(INVALID_CHUNK_SIZE, "invalid_chunk_size") \
    X(INVALID_CONFIG, "invalid_config") \
    X(INVALID_CONTENT, "invalid_content") \
    X(INVALID_CREDENTIAL, "invalid_credential") \
    X(INVALID_CURSOR, "invalid_cursor") \
    X(INVALID_DATA, "invalid_data") \
    X(INVALID_DESCRIPTION, "invalid_description") \
    X(INVALID_DISPLAY_NAME, "invalid_display_name") \
    X(INVALID_EXPIRY, "invalid_expiry") \
    X(INVALID_FILTER, "invalid_filter") \
    X(INVALID_IDEMPOTENCY_KEY, "invalid_idempotency_key") \
    X(INVALID_JSON, "invalid_json") \
    X(INVALID_KEY, "invalid_key") \
    X(INVALID_LIMIT, "invalid_limit") \
    X(INVALID_METADATA, "invalid_metadata") \
    X(INVALID_NOTE, "invalid_note") \
    X(INVALID_PERIOD, "invalid_period") \
    X(INVALID_PROFILE, "invalid_profile") \
    X(INVALID_RANGE, "invalid_range") \
    X(INVALID_REASON, "invalid_reason") \
    X(INVALID_REFRESH_TOKEN, "invalid_refresh_token") \
    X(INVALID_REQUEST, "invalid_request") \
    X(INVALID_REVIEW, "invalid_review") \
    X(INVALID_SIZE, "invalid_size") \
    X(INVALID_ROLE, "invalid_role") \
    X(INVALID_SCHEMA, "invalid_schema") \
    X(INVALID_SCOPE, "invalid_scope") \
    X(INVALID_SEATS, "invalid_seats") \
    X(INVALID_SETTINGS, "invalid_settings") \
    X(INVALID_SLOT, "invalid_slot") \
    X(INVALID_SORT, "invalid_sort") \
    X(INVALID_STARS, "invalid_stars") \
    X(INVALID_STATE, "invalid_state") \
    X(INVALID_STATUS, "invalid_status") \
    X(INVALID_TAGS, "invalid_tags") \
    X(INVALID_TENANT, "invalid_tenant") \
    X(INVALID_TENANT_ID, "invalid_tenant_id") \
    X(INVALID_TITLE, "invalid_title") \
    X(INVALID_TYPE, "invalid_type") \
    X(INVALID_UPLOAD, "invalid_upload") \
    X(INVALID_VERSION, "invalid_version") \
    X(ITEM_LIMIT_EXCEEDED, "item_limit_exceeded") \
    X(ITEM_NOT_FOUND, "item_not_found") \
    X(JOIN_CODE_EXPIRED, "join_code_expired") \
    X(JOIN_CODE_UNKNOWN, "join_code_unknown") \
    X(LAST_CREDENTIAL, "last_credential") \
    X(LAST_OPERATOR, "last_operator") \
    X(LOBBY_FULL, "lobby_full") \
    X(LOBBY_NOT_FOUND, "lobby_not_found") \
    X(LOBBY_NOT_OPEN, "lobby_not_open") \
    X(LOBBY_NOT_STARTED, "lobby_not_started") \
    X(MALFORMED_REQUEST, "malformed_request") \
    X(MERGE_LIMIT, "merge_limit") \
    X(METHOD_NOT_ALLOWED, "method_not_allowed") \
    X(METHOD_NOT_IMPLEMENTED, "method_not_implemented") \
    X(NO_VERSION, "no_version") \
    X(NOT_ELIGIBLE, "not_eligible") \
    X(NOT_ENOUGH_PLAYERS, "not_enough_players") \
    X(NOT_FOUND, "not_found") \
    X(NOT_HOST, "not_host") \
    X(NOT_LINK_SHARED, "not_link_shared") \
    X(NOT_OWNER, "not_owner") \
    X(NOT_PENDING_REVIEW, "not_pending_review") \
    X(NOT_PUBLIC, "not_public") \
    X(NOT_SEATED, "not_seated") \
    X(OPERATOR_ACCOUNT, "operator_account") \
    X(OPERATOR_REQUIRED, "operator_required") \
    X(OUT_OF_MEMORY, "out_of_memory") \
    X(OWN_ACCOUNT, "own_account") \
    X(OWN_ITEM, "own_item") \
    X(PAYLOAD_TOO_LARGE, "payload_too_large") \
    X(PENDING_REVIEW, "pending_review") \
    X(PROFILE_NOT_FOUND, "profile_not_found") \
    X(PROVIDER_BANNED, "provider_banned") \
    X(PROVIDER_DISABLED, "provider_disabled") \
    X(PROVIDER_UNAVAILABLE, "provider_unavailable") \
    X(PUBLISH_DENIED, "publish_denied") \
    X(RATE_LIMITED, "rate_limited") \
    X(RATING_DISABLED, "rating_disabled") \
    X(RATING_NOT_FOUND, "rating_not_found") \
    X(REASON_REQUIRED, "reason_required") \
    X(REFRESH_TOKEN_REUSED, "refresh_token_reused") \
    X(REQUEST_TIMEOUT, "request_timeout") \
    X(REVIEW_REJECTED, "review_rejected") \
    X(ROLE_REQUIRED, "role_required") \
    X(SAVE_NOT_FOUND, "save_not_found") \
    X(SAVE_TOO_LARGE, "save_too_large") \
    X(SCORE_FORBIDDEN, "score_forbidden") \
    X(SETTINGS_TOO_LARGE, "settings_too_large") \
    X(STATE_NOT_ALLOWED, "state_not_allowed") \
    X(TAKEN_DOWN, "taken_down") \
    X(TENANT_MISMATCH, "tenant_mismatch") \
    X(TENANT_NOT_FOUND, "tenant_not_found") \
    X(TENANT_SUSPENDED, "tenant_suspended") \
    X(TICKET_NOT_FOUND, "ticket_not_found") \
    X(TOKEN_EXPIRED, "token_expired") \
    X(TOKEN_REVOKED, "token_revoked") \
    X(TOO_MANY_INVITES, "too_many_invites") \
    X(TOO_MANY_SEATS, "too_many_seats") \
    X(TOO_MANY_SLOTS, "too_many_slots") \
    X(TOO_MANY_UPLOADS, "too_many_uploads") \
    X(TRANSFER_ENCODING_NOT_SUPPORTED, "transfer_encoding_not_supported") \
    X(UNAUTHENTICATED, "unauthenticated") \
    X(UNAVAILABLE, "unavailable") \
    X(UNKNOWN_ACCOUNT, "unknown_account") \
    X(UNKNOWN_ACTION, "unknown_action") \
    X(UNKNOWN_FIELD, "unknown_field") \
    X(UNKNOWN_TYPE, "unknown_type") \
    X(UNSUPPORTED_MEDIA_TYPE, "unsupported_media_type") \
    X(UPLOAD_EXPIRED, "upload_expired") \
    X(UPLOAD_INCOMPLETE, "upload_incomplete") \
    X(UPLOAD_NOT_FOUND, "upload_not_found") \
    X(VERSION_COLLECTED, "version_collected") \
    X(VERSION_CONFLICT, "version_conflict") \
    X(VERSION_NOT_FOUND, "version_not_found") \
    X(VERSION_PENDING, "version_pending") \
    X(VERSION_TOO_LARGE, "version_too_large") \
    X(WRONG_KIND, "wrong_kind")

typedef enum de_backend_client_error {
    DE_BACKEND_CLIENT_OK = 0,
    DE_BACKEND_CLIENT_OFFLINE,     /**< no connection to the service */
    DE_BACKEND_CLIENT_TIMEOUT,     /**< connected, but no reply in time */
    DE_BACKEND_CLIENT_PROTOCOL,    /**< the reply was not an API reply */
    DE_BACKEND_CLIENT_SIGNED_OUT,  /**< the call needs a token and there is none */
    DE_BACKEND_CLIENT_TOO_LARGE,   /**< the reply is larger than max_reply_bytes */
    DE_BACKEND_CLIENT_UNKNOWN_API_ERROR, /**< an error code this client does not know */
#define DE__BACKEND_CLIENT_X(name, code) DE_BACKEND_E_##name,
    DE_BACKEND_API_ERRORS(DE__BACKEND_CLIENT_X)
#undef DE__BACKEND_CLIENT_X
    DE_BACKEND_CLIENT_ERROR_COUNT_
} de_backend_client_error;

/** The API code ("token_expired") of an API error, the enum name of a client error
 * ("offline"), "" for an out-of-range value. Never NULL. */
DE_API const char *de_backend_client_error_name(de_backend_client_error e);
/** The value for an API error code; DE_BACKEND_CLIENT_UNKNOWN_API_ERROR when none matches. */
DE_API de_backend_client_error de_backend_client_error_from_code(de_str code);

/** One HTTP exchange, handed to a transport. Header values hold no CR or LF. */
typedef struct de_backend_http_request {
    const char *method;          /**< "GET", "POST", "PUT", "PATCH", "DELETE" */
    const char *url;             /**< absolute: base URL + "/v1/..." */
    const char *authorization;   /**< full header value, or NULL */
    const char *idempotency_key; /**< or NULL */
    de_str body;                 /**< JSON; {NULL, 0} for none */
    u32 timeout_ms;
} de_backend_http_request;

typedef enum de_backend_transport_status {
    DE_BACKEND_TRANSPORT_OK = 0, /**< a reply arrived (any HTTP status) */
    DE_BACKEND_TRANSPORT_OFFLINE, /**< could not connect */
    DE_BACKEND_TRANSPORT_TIMEOUT, /**< connected, no complete reply in time */
    DE_BACKEND_TRANSPORT_TOO_LARGE /**< the reply body is larger than `cap` */
} de_backend_transport_status;

/** Sends `req` and waits for the reply (it runs on a background task, so it may block). Writes
 * the status and up to `cap` bytes of body. */
typedef de_backend_transport_status (*de_backend_transport_fn)(const de_backend_http_request *req,
                                                               u16 *status, char *body,
                                                               size_t cap, size_t *body_len,
                                                               void *user);

/** Where the refresh token is kept between runs. Called on background tasks, one at a time. */
typedef struct de_backend_token_store {
    /** Writes the stored token; DE_ERR_NOT_FOUND when there is none. */
    de_result (*load)(void *user, const char *tenant, char *token, size_t cap, size_t *len);
    de_result (*save)(void *user, const char *tenant, de_str token);
    de_result (*clear)(void *user, const char *tenant);
    void *user;
} de_backend_token_store;

typedef struct de_backend_client_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    struct de_task_system *tasks;         /**< required: calls run as background tasks */
    /** "http://127.0.0.1:8787" (loopback only for the built-in transport) or "https://..." with
     * a transport. No trailing slash. */
    const char *base_url;
    const char *tenant; /**< the tenant id */
    de_backend_transport_fn transport; /**< NULL = the built-in loopback HTTP transport */
    void *transport_user;
    const de_backend_token_store *token_store; /**< NULL = memory only */
    u32 max_attempts;    /**< per call, for connection errors, 429 and 5xx; 0 = 4 */
    u32 backoff_ms;      /**< first backoff, doubled per attempt, at most 8 s; 0 = 250 */
    u32 timeout_ms;      /**< per attempt; 0 = 10000 */
    u32 max_reply_bytes; /**< 0 = 1 MiB */
    /** Waits between attempts (tests); NULL = de_sleep_ns. */
    void (*sleep_ms)(u32 ms, void *user);
    void *sleep_user;
} de_backend_client_desc;

typedef struct de_backend_client de_backend_client;
typedef struct de_backend_call de_backend_call;

/** Creates the client and loads the stored refresh token. DE_ERR_UNSUPPORTED for an https URL
 * without a transport or a plain-HTTP URL that is not loopback. */
DE_API de_result de_backend_client_create(const de_backend_client_desc *desc,
                                          de_backend_client **out);
/** Waits for the calls still running, then frees the client. Release the handles first or
 * after; a handle outlives its client. */
DE_API void de_backend_client_destroy(de_backend_client *c);

/** True until a call fails to connect; true again after any reply (DBE-R22 offline detection). */
DE_API bool de_backend_client_online(const de_backend_client *c);
/** True when the client holds a refresh token. */
DE_API bool de_backend_client_signed_in(const de_backend_client *c);

/**
 * Starts a sign-in: POST /v1/{tenant}/auth/{provider} with `body` (a JSON object, for example
 * {"user":"alice"} for the "dev" provider). On success the client keeps the tokens and saves the
 * refresh token to the store. Never blocks.
 */
DE_API de_result de_backend_client_sign_in(de_backend_client *c, const char *provider,
                                           de_str body, de_backend_call **out);
/**
 * Fetches a single-use device sign-in challenge: POST /v1/{tenant}/auth/device/challenge, with
 * no Authorization header, so it works signed out (DENG-1264). The reply is {"challenge",
 * "expires_in"}; sign the challenge and pass it to de_backend_client_sign_in(c, "device", ...).
 * DE_BACKEND_E_PROVIDER_DISABLED when the tenant does not enable "device". Does not change the
 * client's tokens. Never blocks.
 */
DE_API de_result de_backend_auth_challenge_get(de_backend_client *c, de_backend_call **out);
/**
 * Fetches a single-use Sign in with Apple nonce: POST /v1/{tenant}/auth/apple/nonce, with no
 * Authorization header, so it works signed out (DENG-1264). The reply is {"nonce",
 * "expires_in"}; give the nonce to the Apple request and then to de_backend_client_sign_in(c,
 * "apple", ...). DE_BACKEND_E_PROVIDER_DISABLED when the tenant does not enable "apple". Does not
 * change the client's tokens. Never blocks.
 */
DE_API de_result de_backend_auth_apple_nonce_get(de_backend_client *c, de_backend_call **out);
/**
 * Starts an API call on `path` under the tenant ("items", "items/42/versions"; may hold a
 * query). `body` is JSON or {NULL, 0}. Always needs a token: signed out, it fails with
 * DE_BACKEND_CLIENT_SIGNED_OUT and sends nothing, whatever the path. The only calls that run
 * without a token are de_backend_client_sign_in, de_backend_auth_challenge_get and
 * de_backend_auth_apple_nonce_get. Never blocks (DBE-R22.AC1).
 */
DE_API de_result de_backend_client_call(de_backend_client *c, const char *method,
                                        const char *path, de_str body, de_backend_call **out);
/** Forgets the tokens and clears the store (no network). */
DE_API void de_backend_client_sign_out(de_backend_client *c);

/** Which data a player's export or deletion covers (DBE-R43, DBE-R44). */
typedef enum de_backend_data_scope {
    DE_BACKEND_DATA_TENANT,  /**< this game only: /v1/{tenant}/me */
    DE_BACKEND_DATA_ACCOUNT, /**< the whole account, every game: /v1/account */
} de_backend_data_scope;

/**
 * Starts an export of the signed-in player's data: GET /v1/{tenant}/me/export or
 * GET /v1/account/export. The reply is one JSON archive; give the client a `max_reply_bytes`
 * that fits it. Never blocks.
 */
DE_API de_result de_backend_account_export(de_backend_client *c, de_backend_data_scope scope,
                                           de_backend_call **out);
/**
 * Starts a deletion of the signed-in player's data: DELETE /v1/{tenant}/me (this game only; the
 * account and other games stay) or DELETE /v1/account (the account, its credentials and every
 * game's data). A 204 reply signs the client out. Never blocks.
 */
DE_API de_result de_backend_account_delete(de_backend_client *c, de_backend_data_scope scope,
                                           de_backend_call **out);
/**
 * Links another credential to the signed-in account: POST /v1/account/credentials with `body`,
 * a JSON object {"provider", ...that provider's sign-in fields} (DBE-R42). A credential that
 * another account owns fails with DE_BACKEND_E_CREDENTIAL_IN_USE and changes nothing; the same
 * body with "merge": true merges that account into this one once the player has confirmed it.
 * Never blocks.
 */
DE_API de_result de_backend_auth_link(de_backend_client *c, de_str body, de_backend_call **out);
/** Unlinks credential `id`: DELETE /v1/account/credentials/{id}. The last one is refused
 * (DE_BACKEND_E_LAST_CREDENTIAL). Never blocks. */
DE_API de_result de_backend_auth_unlink(de_backend_client *c, i64 id, de_backend_call **out);
/**
 * Reads an account's moderation state in this tenant: GET /v1/{tenant}/moderation/accounts/{id}
 * (DENG-1257). Needs the moderator or admin role (DE_BACKEND_E_ROLE_REQUIRED otherwise); an
 * account not in the tenant is DE_BACKEND_E_ACCOUNT_NOT_FOUND. The reply is {"account_id",
 * "banned", "banned_since", "ban_expires_at", "ban_reason", "warnings", "last_warning_at"}.
 * Never blocks.
 */
DE_API de_result de_backend_moderation_account_get(de_backend_client *c, i64 account_id,
                                                   de_backend_call **out);

typedef struct de_backend_call_result {
    de_backend_client_error error; /**< DE_BACKEND_CLIENT_OK for a 2xx reply */
    u16 status;                    /**< the last HTTP status, 0 when none arrived */
    de_str body;                   /**< the reply body; valid until release */
    de_str code;                   /**< the API error code, {NULL, 0} when none */
    u32 attempts;                  /**< requests sent, retries and the refresh retry included */
} de_backend_call_result;

/** True when the call has finished. Never blocks. */
DE_API bool de_backend_call_done(const de_backend_call *call);
/** The result of a finished call; DE_ERR_BUSY while it runs. */
DE_API de_result de_backend_call_result_get(const de_backend_call *call,
                                            de_backend_call_result *out);
/** Waits for the call (only for tools and tests; a game polls de_backend_call_done). */
DE_API void de_backend_call_wait(de_backend_call *call);
/** Frees the handle. A running call finishes in the background first. NULL does nothing. */
DE_API void de_backend_call_release(de_backend_call *call);

DE_EXTERN_C_END
#endif /* DE_BACKEND_CLIENT_H */
