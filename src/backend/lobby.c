/* lobby.c: de_backend lobbies, invites, join codes, matchmaking and join tickets (DENG-952,
 * Disegno DBE-R13).
 *
 * A lobby is a row plus its seats. Every change that adds a seat runs in one BEGIN IMMEDIATE
 * transaction that counts the seats first, so a lobby never holds more than its max_seats, and
 * max_seats is never above the tenant's (DBE-R13.AC1). The matchmaking queue groups entries by a
 * canonical key built from the fields the tenant declares, in declared order, so only equal keys
 * meet (DBE-R13.AC2). A join code is good while the lobby is open and before code_expires_at, at
 * most 30 minutes after it was made; starting the lobby ends it (DBE-R13.AC3).
 *
 * Join tickets are 32 random bytes in base64url. Only their SHA-256 is stored; a ticket is good
 * for 60 seconds and once (DBE §8).
 *
 * Connect tokens (DENG-1097): with a connect key, each join ticket comes with a de_net connect
 * token for the caller's account and the tenant (de_backend_tenant_token_user) and the session
 * host's public address. Tokens are made per response and never stored or logged; the key is
 * copied at create and wiped at destroy. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* strnlen under -std=c11 */
#endif
#include "play_common.h"

#include <monocypher.h>
#include <stdio.h>

#if DE_HAS_NET
#include <dengine/de_net.h>
_Static_assert(DE_BACKEND_CONNECT_KEY_BYTES == DE_NET_SERVER_KEY_BYTES, "connect key size");
#endif

#define CONNECT_TOKEN_BYTES 128u /* DE_NET_CONNECT_TOKEN_BYTES */

#define QUEUE_FIELDS_MAX 8u
#define FIELD_MAX        32u
#define KEY_VALUE_MAX    32u
#define KEY_MAX          ((FIELD_MAX + KEY_VALUE_MAX + 5u) * QUEUE_FIELDS_MAX + 1u)
#define SETTINGS_MAX     4096u
#define INVITES_MAX      64
#define MINE_DEFAULT     50u
#define MINE_MAX         100u
#define CODE_LEN         6u
#define TICKET_BYTES     32u
#define SMALL_BODY       8192u

typedef enum lobby_state { LOBBY_OPEN = 0, LOBBY_STARTED, LOBBY_CLOSED } lobby_state;

typedef struct lcfg {
    i64 min_seats, max_seats, code_ttl;
    char fields[QUEUE_FIELDS_MAX][FIELD_MAX + 1];
    u32 field_count;
    char size_field[FIELD_MAX + 1];
} lcfg;

typedef struct lobby {
    i64 id, host, min_seats, max_seats, item, version, code_expires_at, session_host;
    lobby_state state;
    char code[CODE_LEN + 1];
} lobby;

struct de_backend_lobbies {
    const de_allocator *alloc;
    u32 tag;
    de_backend_db *db;
    de_backend_tenancy *tc;
    de_backend_content *content;
    de_backend_assign_host_fn assign_host;
    void *assign_host_user;
    de_backend_assign_host_ex_fn assign_host_ex;
    void *assign_host_ex_user;
    de_backend_clock_fn clock;
    void *clock_user;
    bool connect;                                 /* connect tokens are issued */
    u8 connect_key[DE_BACKEND_CONNECT_KEY_BYTES]; /* a secret: never logged */
    char session_address[DE_BACKEND_SESSION_ADDRESS_MAX + 1]; /* "" = none (callback only) */
    de_backend_session_address_fn session_address_fn;
    void *session_address_user;
    i64 connect_ttl_s;
};

static const de_backend_migration k_lobby_migrations[] = {
    {1, "CREATE TABLE lobby(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL, host INTEGER NOT NULL,"
        " state INTEGER NOT NULL, min_seats INTEGER NOT NULL, max_seats INTEGER NOT NULL,"
        " content_item INTEGER NOT NULL DEFAULT 0, content_version INTEGER NOT NULL DEFAULT 0,"
        " settings TEXT NOT NULL, join_code TEXT NOT NULL, code_expires_at INTEGER NOT NULL,"
        " match_key TEXT, session_host INTEGER, created_at INTEGER NOT NULL,"
        " started_at INTEGER) STRICT;"
        "CREATE INDEX lobby_code ON lobby(tenant, join_code, id);"
        "CREATE TABLE lobby_seat(tenant TEXT NOT NULL, lobby_id INTEGER NOT NULL,"
        " seat INTEGER NOT NULL, account_id INTEGER NOT NULL, joined_at INTEGER NOT NULL,"
        " PRIMARY KEY(lobby_id, account_id)) STRICT;"
        "CREATE INDEX lobby_seat_account ON lobby_seat(tenant, account_id);"
        "CREATE TABLE lobby_invite(tenant TEXT NOT NULL, lobby_id INTEGER NOT NULL,"
        " account_id INTEGER NOT NULL, invited_by INTEGER NOT NULL, at INTEGER NOT NULL,"
        " PRIMARY KEY(lobby_id, account_id)) STRICT;"
        "CREATE TABLE lobby_queue(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " account_id INTEGER NOT NULL, match_key TEXT NOT NULL, group_size INTEGER NOT NULL,"
        " enqueued_at INTEGER NOT NULL, lobby_id INTEGER, UNIQUE(tenant, account_id)) STRICT;"
        "CREATE INDEX lobby_queue_key ON lobby_queue(tenant, match_key, lobby_id, id);"
        "CREATE TABLE join_ticket(hash TEXT PRIMARY KEY, tenant TEXT NOT NULL,"
        " lobby_id INTEGER NOT NULL, account_id INTEGER NOT NULL, seat INTEGER NOT NULL,"
        " expires_at INTEGER NOT NULL, used_at INTEGER) STRICT;"
        "CREATE TABLE lobby_config(tenant TEXT PRIMARY KEY, min_seats INTEGER NOT NULL,"
        " max_seats INTEGER NOT NULL, queue_fields TEXT NOT NULL, size_field TEXT NOT NULL,"
        " code_ttl INTEGER NOT NULL) STRICT;"},
};

static i64 now_s(const de_backend_lobbies *l) {
    return play_now(l->clock, l->clock_user);
}

/* ---------- Config section "lobbies" ---------- */

static void cfg_defaults(lcfg *c) {
    memset(c, 0, sizeof *c);
    c->min_seats = 2;
    c->max_seats = 8;
    c->code_ttl = DE_BACKEND_JOIN_CODE_TTL;
}

/* Reads the section into `c`; reports problems when `errs` is not NULL. */
static bool cfg_from(const de_backend_json *v, lcfg *c, de_backend_config_errors *errs) {
    cfg_defaults(c);
    if (!v)
        return true;
    if (!play_is_object(v)) {
        if (errs)
            de_backend_config_error(errs, "lobbies", "must be an object");
        return false;
    }
    bool ok = true;
#define BAD(path, msg)                                                                             \
    do {                                                                                           \
        ok = false;                                                                                \
        if (errs)                                                                                  \
            de_backend_config_error(errs, path, msg);                                              \
    } while (0)
    for (u32 i = 0; i < de_backend_json_count(v); ++i) {
        const de_str key = de_backend_json_key_at(v, i);
        const de_backend_json *x = de_backend_json_at(v, i);
        i64 n = 0;
        const bool num = de_backend_json_i64(x, &n);
        if (de_str_eq(key, DE_STR("min_seats"))) {
            if (!num || n < 1 || n > (i64)DE_BACKEND_LOBBY_SEATS_MAX)
                BAD("lobbies.min_seats", "must be 1..64");
            else
                c->min_seats = n;
        } else if (de_str_eq(key, DE_STR("max_seats"))) {
            if (!num || n < 1 || n > (i64)DE_BACKEND_LOBBY_SEATS_MAX)
                BAD("lobbies.max_seats", "must be 1..64");
            else
                c->max_seats = n;
        } else if (de_str_eq(key, DE_STR("join_code_ttl_s"))) {
            if (!num || n < 60 || n > DE_BACKEND_JOIN_CODE_TTL)
                BAD("lobbies.join_code_ttl_s", "must be 60..1800");
            else
                c->code_ttl = n;
        } else if (de_str_eq(key, DE_STR("queue_fields"))) {
            if (de_backend_json_type_of(x) != DE_BACKEND_JSON_ARRAY ||
                de_backend_json_count(x) > QUEUE_FIELDS_MAX) {
                BAD("lobbies.queue_fields", "must be an array of at most 8 field names");
                continue;
            }
            for (u32 k = 0; k < de_backend_json_count(x); ++k) {
                const de_str f = de_backend_json_string(de_backend_json_at(x, k));
                bool dup = false;
                for (u32 j = 0; j < c->field_count; ++j)
                    dup = dup || de_str_eq(f, de_str_from_cstr(c->fields[j]));
                if (!play_valid_name(f, FIELD_MAX, true) || dup) {
                    BAD("lobbies.queue_fields",
                        "names must be distinct and match ^[a-z][a-z0-9_.-]{0,31}$");
                    break;
                }
                (void)play_cstr(f, c->fields[c->field_count++], FIELD_MAX + 1);
            }
        } else if (de_str_eq(key, DE_STR("size_field"))) {
            const de_str f = de_backend_json_string(x);
            if (!play_valid_name(f, FIELD_MAX, true))
                BAD("lobbies.size_field", "must be a field name");
            else
                (void)play_cstr(f, c->size_field, sizeof c->size_field);
        } else {
            BAD("lobbies", "unknown key");
        }
    }
    if (c->min_seats > c->max_seats)
        BAD("lobbies.min_seats", "must not be above max_seats");
    if (c->size_field[0]) {
        bool listed = false;
        for (u32 j = 0; j < c->field_count; ++j)
            listed = listed || strcmp(c->fields[j], c->size_field) == 0;
        if (!listed)
            BAD("lobbies.size_field", "must be one of queue_fields");
    }
#undef BAD
    return ok;
}

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    (void)tenant;
    (void)user;
    lcfg c;
    (void)cfg_from(value, &c, errs);
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_lobbies *l = user;
    lcfg c;
    (void)cfg_from(value, &c, NULL);
    char fields[QUEUE_FIELDS_MAX * (FIELD_MAX + 1) + 1] = {0};
    size_t len = 0;
    for (u32 i = 0; i < c.field_count; ++i) {
        const size_t n = strlen(c.fields[i]);
        if (i)
            fields[len++] = ',';
        memcpy(fields + len, c.fields[i], n);
        len += n;
    }
    fields[len] = '\0';
    const arg args[] = {AI(c.min_seats), AI(c.max_seats), AC(fields), AC(c.size_field),
                        AI(c.code_ttl)};
    return tq(l->db,
              "INSERT OR REPLACE INTO lobby_config(tenant, min_seats, max_seats, queue_fields,"
              " size_field, code_ttl) VALUES(?1,?2,?3,?4,?5,?6)",
              de_str_from_cstr(tenant), args, 5, NULL, NULL);
}

static void section_remove(const char *tenant, void *user) {
    de_backend_lobbies *l = user;
    if (tq(l->db, "DELETE FROM lobby_config WHERE tenant = ?1", de_str_from_cstr(tenant), NULL, 0,
           NULL, NULL) != DE_OK)
        de_error_clear();
}

static de_result cfg_load(de_backend_lobbies *l, de_str tenant, lcfg *c) {
    cfg_defaults(c);
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(l->db,
                 "SELECT min_seats, max_seats, queue_fields, size_field, code_ttl FROM lobby_config"
                 " WHERE tenant = ?1",
                 tenant, NULL, 0, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        c->min_seats = de_backend_stmt_column_i64(st, 0);
        c->max_seats = de_backend_stmt_column_i64(st, 1);
        const de_str f = de_backend_stmt_column_text(st, 2);
        size_t i = 0;
        while (i < f.len && c->field_count < QUEUE_FIELDS_MAX) {
            size_t j = i;
            while (j < f.len && f.ptr[j] != ',')
                ++j;
            (void)play_cstr((de_str){f.ptr + i, j - i}, c->fields[c->field_count++],
                            FIELD_MAX + 1);
            i = j + 1;
        }
        (void)play_cstr(de_backend_stmt_column_text(st, 3), c->size_field, sizeof c->size_field);
        c->code_ttl = de_backend_stmt_column_i64(st, 4);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Tenant data (DBE-R41) ---------- */

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_lobbies *l = user;
    static const table_dump tables[] = {
        {"lobbies",
         "SELECT id, host, state, min_seats, max_seats, content_item, content_version, settings,"
         " join_code, code_expires_at, match_key, session_host, created_at, started_at FROM lobby"
         " WHERE tenant = ?1 ORDER BY id",
         "id,host,state,min_seats,max_seats,content_item,content_version,settings,join_code,"
         "code_expires_at,match_key,session_host,created_at,started_at",
         "iiiiiiittitiii"},
        {"seats",
         "SELECT lobby_id, seat, account_id, joined_at FROM lobby_seat WHERE tenant = ?1"
         " ORDER BY lobby_id, seat",
         "lobby_id,seat,account_id,joined_at", "iiii"},
        {"invites",
         "SELECT lobby_id, account_id, invited_by, at FROM lobby_invite WHERE tenant = ?1"
         " ORDER BY lobby_id, account_id",
         "lobby_id,account_id,invited_by,at", "iiii"},
        {"queue",
         "SELECT id, account_id, match_key, group_size, enqueued_at, lobby_id FROM lobby_queue"
         " WHERE tenant = ?1 ORDER BY id",
         "id,account_id,match_key,group_size,enqueued_at,lobby_id", "iitiii"},
        {"tickets",
         "SELECT lobby_id, account_id, seat, expires_at, used_at FROM join_ticket"
         " WHERE tenant = ?1 ORDER BY lobby_id, account_id, expires_at",
         "lobby_id,account_id,seat,expires_at,used_at", "iiiii"},
        {"config",
         "SELECT min_seats, max_seats, queue_fields, size_field, code_ttl FROM lobby_config"
         " WHERE tenant = ?1",
         "min_seats,max_seats,queue_fields,size_field,code_ttl", "iitti"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(play_dump(l->alloc, l->tag, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM join_ticket WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM lobby_queue WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM lobby_invite WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM lobby_seat WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM lobby WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM lobby_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* One player's lobby records (DBE-R43, DBE-R44). Join ticket hashes are bearer secrets and stay
 * out of the export (DBE-R31). */
static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_lobbies *l = user;
    static const table_dump tables[] = {
        {"hosted",
         "SELECT id, state, min_seats, max_seats, content_item, content_version, settings,"
         " match_key, created_at, started_at FROM lobby WHERE tenant = ?1 AND host = ?2"
         " ORDER BY id",
         "id,state,min_seats,max_seats,content_item,content_version,settings,match_key,"
         "created_at,started_at",
         "iiiiiittii"},
        {"seats",
         "SELECT lobby_id, seat, joined_at FROM lobby_seat WHERE tenant = ?1 AND account_id = ?2"
         " ORDER BY lobby_id",
         "lobby_id,seat,joined_at", "iii"},
        {"invites",
         "SELECT lobby_id, account_id, invited_by, at FROM lobby_invite WHERE tenant = ?1"
         " AND (account_id = ?2 OR invited_by = ?2) ORDER BY lobby_id, account_id",
         "lobby_id,account_id,invited_by,at", "iiii"},
        {"queue",
         "SELECT match_key, group_size, enqueued_at, lobby_id FROM lobby_queue"
         " WHERE tenant = ?1 AND account_id = ?2",
         "match_key,group_size,enqueued_at,lobby_id", "tiii"},
        {"tickets",
         "SELECT lobby_id, seat, expires_at, used_at FROM join_ticket WHERE tenant = ?1"
         " AND account_id = ?2 ORDER BY lobby_id, expires_at",
         "lobby_id,seat,expires_at,used_at", "iiii"},
    };
    return play_dump_account(l->alloc, l->tag, db, tenant, account, jw, tables,
                             (u32)(sizeof tables / sizeof tables[0]));
}

/* Removes the player from every lobby and queue. A lobby they host passes to the lowest seat
 * left, as on leave; one with nobody left is closed with no host (0). */
static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(account)};
    DE_TRY(tq(db, "DELETE FROM join_ticket WHERE tenant = ?1 AND account_id = ?2", t, a, 1, NULL,
              NULL));
    DE_TRY(tq(db, "DELETE FROM lobby_queue WHERE tenant = ?1 AND account_id = ?2", t, a, 1, NULL,
              NULL));
    DE_TRY(tq(db,
              "DELETE FROM lobby_invite WHERE tenant = ?1 AND (account_id = ?2 OR invited_by = ?2)",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM lobby_seat WHERE tenant = ?1 AND account_id = ?2", t, a, 1, NULL,
              NULL));
    DE_TRY(tq(db,
              "UPDATE lobby SET host = (SELECT s.account_id FROM lobby_seat s WHERE s.tenant = ?1"
              " AND s.lobby_id = lobby.id ORDER BY s.seat LIMIT 1) WHERE tenant = ?1 AND host = ?2"
              " AND EXISTS(SELECT 1 FROM lobby_seat s WHERE s.tenant = ?1 AND s.lobby_id = lobby.id)",
              t, a, 1, NULL, NULL));
    const arg closed[] = {AI(account), AI(LOBBY_CLOSED)};
    DE_TRY(tq(db,
              "DELETE FROM lobby_invite WHERE tenant = ?1 AND lobby_id IN"
              " (SELECT id FROM lobby WHERE tenant = ?1 AND host = ?2)",
              t, a, 1, NULL, NULL));
    return tq(db, "UPDATE lobby SET state = ?3, host = 0 WHERE tenant = ?1 AND host = ?2", t,
              closed, 2, NULL, NULL);
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    DE_TRY(
        tq(db, "UPDATE lobby SET host = ?3 WHERE tenant = ?1 AND host = ?2", t, a, 2, NULL, NULL));
    DE_TRY(tq(db, "UPDATE lobby SET session_host = ?3 WHERE tenant = ?1 AND session_host = ?2", t,
              a, 2, NULL, NULL));
    DE_TRY(tq(
        db, "UPDATE OR IGNORE lobby_seat SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
        t, a, 2, NULL, NULL));
    DE_TRY(tq(
        db,
        "UPDATE OR IGNORE lobby_invite SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
        t, a, 2, NULL, NULL));
    DE_TRY(tq(
        db,
        "UPDATE OR IGNORE lobby_invite SET invited_by = ?3 WHERE tenant = ?1 AND invited_by = ?2",
        t, a, 2, NULL, NULL));
    DE_TRY(
        tq(db,
           "UPDATE OR IGNORE lobby_queue SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
           t, a, 2, NULL, NULL));
    DE_TRY(tq(db, "UPDATE join_ticket SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2", t,
              a, 2, NULL, NULL));
    return DE_OK;
}

/* ---------- Lobby rows ---------- */

static de_result lobby_load(de_backend_db *db, de_str tenant, i64 id, lobby *lb, bool *found) {
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id)};
    DE_TRY(tstmt(db,
                 "SELECT host, state, min_seats, max_seats, content_item, content_version,"
                 " join_code, code_expires_at, session_host FROM lobby WHERE tenant = ?1"
                 " AND id = ?2",
                 tenant, args, 1, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        lb->id = id;
        lb->host = de_backend_stmt_column_i64(st, 0);
        lb->state = (lobby_state)de_backend_stmt_column_i64(st, 1);
        lb->min_seats = de_backend_stmt_column_i64(st, 2);
        lb->max_seats = de_backend_stmt_column_i64(st, 3);
        lb->item = de_backend_stmt_column_i64(st, 4);
        lb->version = de_backend_stmt_column_i64(st, 5);
        (void)play_cstr(de_backend_stmt_column_text(st, 6), lb->code, sizeof lb->code);
        lb->code_expires_at = de_backend_stmt_column_i64(st, 7);
        lb->session_host =
            de_backend_stmt_column_is_null(st, 8) ? 0 : de_backend_stmt_column_i64(st, 8);
    }
    de_backend_stmt_finalize(st);
    *found = row;
    return r;
}

static de_result seat_of(de_backend_db *db, de_str tenant, i64 lobby_id, i64 account, i64 *seat) {
    bool found = false;
    *seat = 0;
    const arg args[] = {AI(lobby_id), AI(account)};
    DE_TRY(tq(db,
              "SELECT seat FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2 AND account_id = ?3",
              tenant, args, 2, seat, &found));
    if (!found)
        *seat = 0;
    return DE_OK;
}

static de_result seat_count(de_backend_db *db, de_str tenant, i64 lobby_id, i64 *n) {
    const arg args[] = {AI(lobby_id)};
    return tq(db, "SELECT COUNT(*) FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2", tenant,
              args, 1, n, NULL);
}

static de_result seat_add(de_backend_db *db, de_str tenant, i64 lobby_id, i64 account, i64 now) {
    const arg args[] = {AI(lobby_id), AI(account), AI(now)};
    DE_TRY(tq(db,
              "INSERT INTO lobby_seat(tenant, lobby_id, seat, account_id, joined_at)"
              " VALUES(?1,?2,(SELECT COALESCE(MAX(seat),0)+1 FROM lobby_seat WHERE tenant = ?1"
              " AND lobby_id = ?2),?3,?4)",
              tenant, args, 3, NULL, NULL));
    const arg a_inv[] = {AI(lobby_id), AI(account)};
    return tq(db, "DELETE FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2 AND account_id = ?3",
              tenant, a_inv, 2, NULL, NULL);
}

/* A join code no open lobby of the tenant holds. */
static de_result new_code(de_backend_db *db, de_str tenant, i64 now, char out[CODE_LEN + 1]) {
    static const char k_alpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    for (u32 attempt = 0; attempt < 16; ++attempt) {
        u8 raw[CODE_LEN];
        DE_TRY(de__backend_random(raw, sizeof raw));
        for (u32 i = 0; i < CODE_LEN; ++i)
            out[i] = k_alpha[raw[i] & 31u];
        out[CODE_LEN] = '\0';
        bool taken = false;
        const arg args[] = {AC(out), AI(LOBBY_OPEN), AI(now)};
        DE_TRY(tq(db,
                  "SELECT 1 FROM lobby WHERE tenant = ?1 AND join_code = ?2 AND state = ?3"
                  " AND code_expires_at > ?4",
                  tenant, args, 3, NULL, &taken));
        if (!taken)
            return DE_OK;
    }
    return DE_FAIL(DE_ERR_ALREADY_EXISTS, "lobby: no free join code");
}

/* Inserts an open lobby and seats `host` (inside the caller's transaction). */
static de_result lobby_insert(de_backend_lobbies *l, de_str tenant, const lcfg *c, i64 host,
                              i64 min_seats, i64 max_seats, i64 item, i64 version, de_str settings,
                              const char *match_key, i64 *id) {
    const i64 now = now_s(l);
    char code[CODE_LEN + 1];
    DE_TRY(new_code(l->db, tenant, now, code));
    const arg args[] = {AI(host),         AI(LOBBY_OPEN),     AI(min_seats),
                        AI(max_seats),    AI(item),           AI(version),
                        AS(settings),     AC(code),           AI(now + c->code_ttl),
                        match_key ? AC(match_key) : ANULL,    AI(now)};
    DE_TRY(tq(l->db,
              "INSERT INTO lobby(tenant, host, state, min_seats, max_seats, content_item,"
              " content_version, settings, join_code, code_expires_at, match_key, created_at)"
              " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)",
              tenant, args, 11, NULL, NULL));
    *id = de_backend_db_last_insert_id(l->db);
    return seat_add(l->db, tenant, *id, host, now);
}

static void holder_of(i64 lobby_id, char out[32]) {
    snprintf(out, 32, "lobby:%lld", (long long)lobby_id);
}

/* ---------- Writing a lobby ---------- */

/* A host:port made of the allowed characters (see DE_BACKEND_SESSION_ADDRESS_MAX). */
static bool address_valid(const char *a, size_t n) {
    bool ok = a && n > 0 && n <= DE_BACKEND_SESSION_ADDRESS_MAX && memchr(a, ':', n) != NULL;
    for (size_t i = 0; ok && i < n; ++i) {
        const char c = a[i];
        ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             c == '.' || c == ':' || c == '[' || c == ']' || c == '%' || c == '-';
    }
    return ok;
}

typedef struct reqctx {
    de_backend_lobbies *l;
    de_str tenant;
    i64 caller;
} reqctx;

static bool start(de_backend_lobbies *l, de_backend_request *req, de_backend_response *resp,
                  reqctx *rc) {
    rc->l = l;
    rc->tenant = de_backend_request_tenant(req);
    rc->caller = play_caller(req);
    if (!rc->caller || !rc->tenant.len) {
        play_fail(resp, 401, "unauthenticated", "sign in first");
        return false;
    }
    return true;
}

/* Writes the opaque settings text as JSON (re-parsed, so the response stays well formed). */
static void write_settings(de_backend_lobbies *l, de_backend_jw *jw, de_str text) {
    de_backend_json_doc *doc = NULL;
    de_backend_json_error err;
    if (de_backend_json_parse(l->alloc, text, 0, &doc, &err) != DE_OK) {
        de_error_clear();
        de_backend_jw_object_begin(jw);
        de_backend_jw_object_end(jw);
        return;
    }
    de_json_writer_value(&jw->w, de__bjson(de_backend_json_doc_root(doc)));
    de_backend_json_doc_destroy(doc);
}

static de_result write_lobby(reqctx *rc, de_backend_jw *jw, i64 id) {
    de_backend_db *db = rc->l->db;
    const i64 now = now_s(rc->l);
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id)};
    DE_TRY(tstmt(db,
                 "SELECT host, state, min_seats, max_seats, content_item, content_version,"
                 " settings, join_code, code_expires_at, match_key, session_host, created_at,"
                 " started_at FROM lobby WHERE tenant = ?1 AND id = ?2",
                 rc->tenant, args, 1, &st));
    bool row = false;
    de_result r = de_backend_stmt_step(st, &row);
    if (r != DE_OK || !row) {
        de_backend_stmt_finalize(st);
        return r != DE_OK ? r : DE_FAIL(DE_ERR_NOT_FOUND, "lobby: gone");
    }
    const lobby_state state = (lobby_state)de_backend_stmt_column_i64(st, 1);
    static const char *const k_states[] = {"open", "started", "closed"};
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, id);
    de_backend_jw_key(jw, DE_STR("host"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, k_states[(u32)state < 3u ? (u32)state : 2u]);
    de_backend_jw_key(jw, DE_STR("min_seats"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
    de_backend_jw_key(jw, DE_STR("max_seats"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 3));
    de_backend_jw_key(jw, DE_STR("content"));
    if (de_backend_stmt_column_i64(st, 4) > 0) {
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("item"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
        de_backend_jw_key(jw, DE_STR("version"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 5));
        de_backend_jw_object_end(jw);
    } else {
        de_backend_jw_null(jw);
    }
    de_backend_jw_key(jw, DE_STR("settings"));
    write_settings(rc->l, jw, de_backend_stmt_column_text(st, 6));
    const i64 code_exp = de_backend_stmt_column_i64(st, 8);
    const bool code_ok = state == LOBBY_OPEN && now < code_exp;
    de_backend_jw_key(jw, DE_STR("join_code"));
    if (code_ok)
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 7));
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("code_expires_at"));
    if (code_ok)
        de_backend_jw_i64(jw, code_exp);
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("match_key"));
    if (de_backend_stmt_column_is_null(st, 9))
        de_backend_jw_null(jw);
    else
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 9));
    de_backend_jw_key(jw, DE_STR("session_host"));
    if (de_backend_stmt_column_is_null(st, 10))
        de_backend_jw_null(jw);
    else
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 10));
    de_backend_jw_key(jw, DE_STR("created_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 11));
    de_backend_jw_key(jw, DE_STR("started_at"));
    if (de_backend_stmt_column_is_null(st, 12))
        de_backend_jw_null(jw);
    else
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 12));
    de_backend_stmt_finalize(st);

    de_backend_jw_key(jw, DE_STR("seats"));
    de_backend_jw_array_begin(jw);
    r = tstmt(db,
              "SELECT seat, account_id FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2"
              " ORDER BY seat",
              rc->tenant, args, 1, &st);
    for (; r == DE_OK;) {
        row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("seat"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    st = NULL;
    de_backend_jw_array_end(jw);

    de_backend_jw_key(jw, DE_STR("invites"));
    de_backend_jw_array_begin(jw);
    if (r == DE_OK)
        r = tstmt(db,
                  "SELECT account_id FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2"
                  " ORDER BY account_id",
                  rc->tenant, args, 1, &st);
    for (; r == DE_OK;) {
        row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
    return r;
}

static void respond_lobby(reqctx *rc, de_backend_response *resp, u16 status, i64 id) {
    if (write_lobby(rc, de_backend_respond_writer(resp, status), id) != DE_OK)
        play_fail_db(rc->l->db, resp, false);
}

/* Reads the lobby named by the {id} parameter that the caller may see (seated or invited).
 * Answers 404 and returns false otherwise. */
static bool load_visible(reqctx *rc, de_backend_request *req, de_backend_response *resp,
                         lobby *lb, i64 *seat) {
    i64 id = 0;
    bool found = false;
    if (!play_parse_id(de_backend_request_param(req, "id"), &id)) {
        play_fail(resp, 404, "lobby_not_found", "no such lobby");
        return false;
    }
    de_backend_db *db = rc->l->db;
    if (lobby_load(db, rc->tenant, id, lb, &found) != DE_OK ||
        (found && seat_of(db, rc->tenant, id, rc->caller, seat) != DE_OK)) {
        play_fail_db(db, resp, false);
        return false;
    }
    if (found && !*seat) {
        const arg args[] = {AI(id), AI(rc->caller)};
        if (tq(db,
               "SELECT 1 FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2"
               " AND account_id = ?3",
               rc->tenant, args, 2, NULL, &found) != DE_OK) {
            play_fail_db(db, resp, false);
            return false;
        }
    }
    if (!found) {
        play_fail(resp, 404, "lobby_not_found", "no such lobby");
        return false;
    }
    return true;
}

/* ---------- Body fields ---------- */

/* Serialises the "settings" object into `*out` (allocated, `*cap` bytes). */
static bool settings_text(de_backend_lobbies *l, const de_backend_json *v, de_backend_response *resp,
                          de_backend_jw **out, de_str *text) {
    if (!play_is_object(v)) {
        play_fail(resp, 422, "invalid_settings", "settings must be an object");
        return false;
    }
    de_backend_jw *jw = NULL;
    if (de_backend_jw_create(l->alloc, &jw) != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "out of memory");
        return false;
    }
    de_json_writer_value(&jw->w, de__bjson(v));
    if (de_backend_jw_text(jw, text) != DE_OK || text->len > SETTINGS_MAX) {
        de_error_clear();
        de_backend_jw_destroy(jw);
        play_fail(resp, 422, "settings_too_large", "settings must be at most 4096 bytes");
        return false;
    }
    *out = jw;
    return true;
}

static bool content_from(const de_backend_json *v, de_backend_response *resp, i64 *item,
                         i64 *version) {
    *item = *version = 0;
    if (!v || de_backend_json_type_of(v) == DE_BACKEND_JSON_NULL)
        return true;
    if (!play_is_object(v) || !de_backend_json_i64(de_backend_json_get(v, "item"), item) ||
        !de_backend_json_i64(de_backend_json_get(v, "version"), version) || *item <= 0 ||
        *version <= 0 || de_backend_json_count(v) != 2) {
        play_fail(resp, 422, "invalid_content", "content must be {\"item\",\"version\"}");
        return false;
    }
    return true;
}

static bool only_keys(const de_backend_json *body, const char *const *keys, u32 n,
                      de_backend_response *resp) {
    for (u32 i = 0; i < de_backend_json_count(body); ++i) {
        const de_str k = de_backend_json_key_at(body, i);
        bool known = false;
        for (u32 j = 0; j < n; ++j)
            known = known || de_str_eq(k, de_str_from_cstr(keys[j]));
        if (!known) {
            play_fail(resp, 422, "invalid_body", "unknown key");
            return false;
        }
    }
    return true;
}

/* ---------- Handlers ---------- */

static void h_create(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    static const char *const k_keys[] = {"min_seats", "max_seats", "content", "settings"};
    if (!play_is_object(body)) {
        play_fail(resp, 422, "invalid_body", "body must be an object");
        return;
    }
    if (!only_keys(body, k_keys, 4, resp))
        return;
    lcfg c;
    if (cfg_load(rc.l, rc.tenant, &c) != DE_OK) {
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    i64 min = c.min_seats, max = c.max_seats;
    const de_backend_json *mv = de_backend_json_get(body, "max_seats");
    const de_backend_json *nv = de_backend_json_get(body, "min_seats");
    if ((mv && !de_backend_json_i64(mv, &max)) || (nv && !de_backend_json_i64(nv, &min))) {
        play_fail(resp, 422, "invalid_seats", "min_seats and max_seats must be integers");
        return;
    }
    if (max > c.max_seats) {
        play_fail(resp, 422, "too_many_seats", "max_seats is above the tenant's limit");
        return;
    }
    if (min < c.min_seats || min > max || max < 1) {
        play_fail(resp, 422, "invalid_seats", "seats must fit the tenant's min..max seats");
        return;
    }
    i64 item = 0, version = 0;
    if (!content_from(de_backend_json_get(body, "content"), resp, &item, &version))
        return;
    de_backend_jw *sj = NULL;
    de_str settings = DE_STR("{}");
    const de_backend_json *sv = de_backend_json_get(body, "settings");
    if (sv && !settings_text(rc.l, sv, resp, &sj, &settings))
        return;
    de_backend_db *db = rc.l->db;
    i64 id = 0;
    de_result r = de_backend_db_begin(db);
    if (r == DE_OK)
        r = lobby_insert(rc.l, rc.tenant, &c, rc.caller, min, max, item, version, settings, NULL,
                         &id);
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    de_backend_jw_destroy(sj);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    respond_lobby(&rc, resp, 201, id);
}

static void h_mine(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    /* Newest lobby first; the cursor holds the id of the last lobby sent (DBE-R28.AC1). */
    de_backend_page pg;
    if (de_backend_page_read(req, resp, MINE_DEFAULT, MINE_MAX, 1, &pg) != DE_OK) {
        de_error_clear();
        return;
    }
    i64 ids[MINE_MAX];
    u32 n = 0;
    bool more = false;
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(rc.caller), AI(LOBBY_CLOSED), AI((i64)pg.limit + 1),
                        AI(pg.has_cursor ? pg.keys[0] : INT64_MAX)};
    de_result r = tstmt(rc.l->db,
                        "SELECT l.id FROM lobby_seat s JOIN lobby l ON l.id = s.lobby_id"
                        " WHERE s.tenant = ?1 AND l.tenant = ?1 AND s.account_id = ?2"
                        " AND l.state <> ?3 AND l.id < ?5 ORDER BY l.id DESC LIMIT ?4",
                        rc.tenant, args, 4, &st);
    while (r == DE_OK) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ids[n++] = de_backend_stmt_column_i64(st, 0);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("lobbies"));
    de_backend_jw_array_begin(jw);
    for (u32 i = 0; i < n && r == DE_OK; ++i)
        r = write_lobby(&rc, jw, ids[i]);
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, n ? &ids[n - 1] : NULL, 1);
    de_backend_jw_object_end(jw);
    if (r != DE_OK)
        play_fail_db(rc.l->db, resp, false);
}

static void h_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    respond_lobby(&rc, resp, 200, lb.id);
}

static void h_patch(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    if (lb.host != rc.caller) {
        play_fail(resp, 403, "not_host", "only the lobby host may change the lobby");
        return;
    }
    if (lb.state != LOBBY_OPEN) {
        play_fail(resp, 409, "lobby_not_open", "the lobby has started or closed");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    static const char *const k_keys[] = {"max_seats", "content", "settings"};
    if (!play_is_object(body)) {
        play_fail(resp, 422, "invalid_body", "body must be an object");
        return;
    }
    if (!only_keys(body, k_keys, 3, resp))
        return;
    lcfg c;
    i64 seated = 0;
    de_backend_db *db = rc.l->db;
    if (cfg_load(rc.l, rc.tenant, &c) != DE_OK ||
        seat_count(db, rc.tenant, lb.id, &seated) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    i64 max = lb.max_seats;
    const de_backend_json *mv = de_backend_json_get(body, "max_seats");
    if (mv && !de_backend_json_i64(mv, &max)) {
        play_fail(resp, 422, "invalid_seats", "max_seats must be an integer");
        return;
    }
    if (max > c.max_seats) {
        play_fail(resp, 422, "too_many_seats", "max_seats is above the tenant's limit");
        return;
    }
    if (max < lb.min_seats || max < seated) {
        play_fail(resp, 422, "invalid_seats", "max_seats is below min_seats or the seated count");
        return;
    }
    i64 item = lb.item, version = lb.version;
    const de_backend_json *cv = de_backend_json_get(body, "content");
    if (cv && !content_from(cv, resp, &item, &version))
        return;
    de_backend_jw *sj = NULL;
    de_str settings = {NULL, 0};
    const de_backend_json *sv = de_backend_json_get(body, "settings");
    if (sv && !settings_text(rc.l, sv, resp, &sj, &settings))
        return;
    const arg args[] = {AI(lb.id), AI(max), AI(item), AI(version),
                        sv ? AS(settings) : ANULL};
    const de_result r = tq(db,
                           "UPDATE lobby SET max_seats = ?3, content_item = ?4,"
                           " content_version = ?5, settings = COALESCE(?6, settings)"
                           " WHERE tenant = ?1 AND id = ?2",
                           rc.tenant, args, 5, NULL, NULL);
    de_backend_jw_destroy(sj);
    if (r != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    respond_lobby(&rc, resp, 200, lb.id);
}

static void h_invite(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    if (!seat) {
        play_fail(resp, 403, "not_seated", "only a seated player may invite");
        return;
    }
    if (lb.state != LOBBY_OPEN) {
        play_fail(resp, 409, "lobby_not_open", "the lobby has started or closed");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    i64 who = 0;
    if (!play_is_object(body) || de_backend_json_count(body) != 1 ||
        !de_backend_json_i64(de_backend_json_get(body, "account_id"), &who) || who <= 0) {
        play_fail(resp, 422, "invalid_body", "body must be {\"account_id\"}");
        return;
    }
    de_backend_db *db = rc.l->db;
    i64 count = 0, other = 0;
    const arg a_lobby[] = {AI(lb.id)};
    if (tq(db, "SELECT COUNT(*) FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2",
           rc.tenant, a_lobby, 1, &count, NULL) != DE_OK ||
        seat_of(db, rc.tenant, lb.id, who, &other) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    if (other) {
        play_fail(resp, 409, "already_seated", "the player is already in the lobby");
        return;
    }
    if (count >= INVITES_MAX) {
        play_fail(resp, 422, "too_many_invites", "a lobby holds at most 64 open invites");
        return;
    }
    const arg args[] = {AI(lb.id), AI(who), AI(rc.caller), AI(now_s(rc.l))};
    if (tq(db,
           "INSERT OR IGNORE INTO lobby_invite(tenant, lobby_id, account_id, invited_by, at)"
           " VALUES(?1,?2,?3,?4,?5)",
           rc.tenant, args, 4, NULL, NULL) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("lobby_id"));
    de_backend_jw_i64(jw, lb.id);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, who);
    de_backend_jw_object_end(jw);
}

/* Seats the caller in `id` (open, below max_seats) and answers with the lobby. */
static void join_lobby(reqctx *rc, de_backend_response *resp, i64 id) {
    de_backend_db *db = rc->l->db;
    if (de_backend_db_begin(db) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    lobby lb;
    bool found = false;
    i64 seat = 0, seated = 0;
    de_result r = lobby_load(db, rc->tenant, id, &lb, &found);
    if (r == DE_OK && found)
        r = seat_of(db, rc->tenant, id, rc->caller, &seat);
    if (r == DE_OK && found)
        r = seat_count(db, rc->tenant, id, &seated);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    if (!found || seat || lb.state != LOBBY_OPEN || seated >= lb.max_seats) {
        (void)de_backend_db_rollback(db);
        if (!found)
            play_fail(resp, 404, "lobby_not_found", "no such lobby");
        else if (seat)
            respond_lobby(rc, resp, 200, id);
        else if (lb.state != LOBBY_OPEN)
            play_fail(resp, 409, "lobby_not_open", "the lobby has started or closed");
        else
            play_fail(resp, 409, "lobby_full", "the lobby has no free seat");
        return;
    }
    r = seat_add(db, rc->tenant, id, rc->caller, now_s(rc->l));
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    respond_lobby(rc, resp, 200, id);
}

static void h_join_invite(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    join_lobby(&rc, resp, lb.id);
}

static void h_join_code(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    const de_str code = de_backend_json_string(de_backend_json_get(body, "code"));
    if (!play_is_object(body) || de_backend_json_count(body) != 1 || code.len != CODE_LEN) {
        play_fail(resp, 422, "invalid_body", "body must be {\"code\"} with a 6-character code");
        return;
    }
    char upper[CODE_LEN + 1];
    for (u32 i = 0; i < CODE_LEN; ++i) {
        const char ch = code.ptr[i];
        upper[i] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
    }
    upper[CODE_LEN] = '\0';
    de_backend_stmt *st = NULL;
    const arg args[] = {AC(upper)};
    bool row = false;
    if (tstmt(rc.l->db,
              "SELECT id, state, code_expires_at FROM lobby WHERE tenant = ?1 AND join_code = ?2"
              " ORDER BY id DESC LIMIT 1",
              rc.tenant, args, 1, &st) != DE_OK ||
        de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    const i64 id = row ? de_backend_stmt_column_i64(st, 0) : 0;
    const lobby_state state = row ? (lobby_state)de_backend_stmt_column_i64(st, 1) : LOBBY_CLOSED;
    const i64 exp = row ? de_backend_stmt_column_i64(st, 2) : 0;
    de_backend_stmt_finalize(st);
    if (!row) {
        play_fail(resp, 404, "join_code_unknown", "no lobby has this join code");
        return;
    }
    if (state != LOBBY_OPEN || now_s(rc.l) >= exp) {
        play_fail(resp, 410, "join_code_expired", "the join code has expired");
        return;
    }
    join_lobby(&rc, resp, id);
}

/* Closes `lb` and unpins its content (inside or outside a transaction). */
static de_result close_lobby(de_backend_lobbies *l, de_str tenant, const lobby *lb) {
    const arg args[] = {AI(lb->id), AI(LOBBY_CLOSED)};
    DE_TRY(tq(l->db, "UPDATE lobby SET state = ?3 WHERE tenant = ?1 AND id = ?2", tenant, args, 2,
              NULL, NULL));
    const arg a_t[] = {AI(lb->id)};
    DE_TRY(tq(l->db, "DELETE FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2", tenant, a_t,
              1, NULL, NULL));
    if (l->content && lb->item > 0 && lb->state == LOBBY_STARTED) {
        char holder[32], tc[PLAY_TENANT_MAX + 1];
        holder_of(lb->id, holder);
        if (play_cstr(tenant, tc, sizeof tc))
            DE_TRY(de_backend_content_unpin(l->content, tc, lb->item, lb->version, holder));
    }
    return DE_OK;
}

static void h_leave(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    if (!seat) {
        play_fail(resp, 404, "not_seated", "the caller is not in the lobby");
        return;
    }
    de_backend_db *db = rc.l->db;
    de_result r = de_backend_db_begin(db);
    const arg a_me[] = {AI(lb.id), AI(rc.caller)};
    if (r == DE_OK)
        r = tq(db, "DELETE FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2 AND account_id = ?3",
               rc.tenant, a_me, 2, NULL, NULL);
    i64 next = 0;
    bool any = false;
    const arg a_l[] = {AI(lb.id)};
    if (r == DE_OK)
        r = tq(db,
               "SELECT account_id FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2"
               " ORDER BY seat LIMIT 1",
               rc.tenant, a_l, 1, &next, &any);
    if (r == DE_OK && !any && lb.state != LOBBY_CLOSED) {
        r = close_lobby(rc.l, rc.tenant, &lb);
    } else if (r == DE_OK && lb.host == rc.caller) {
        const arg a_h[] = {AI(lb.id), AI(next)};
        r = tq(db, "UPDATE lobby SET host = ?3 WHERE tenant = ?1 AND id = ?2", rc.tenant, a_h, 2,
               NULL, NULL);
    }
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

static void h_start(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    if (lb.host != rc.caller) {
        play_fail(resp, 403, "not_host", "only the lobby host may start the lobby");
        return;
    }
    if (lb.state != LOBBY_OPEN) {
        play_fail(resp, 409, "lobby_not_open", "the lobby has started or closed");
        return;
    }
    de_backend_lobbies *l = rc.l;
    de_backend_db *db = l->db;
    i64 accounts[DE_BACKEND_LOBBY_SEATS_MAX];
    u32 n = 0;
    de_backend_stmt *st = NULL;
    const arg a_l[] = {AI(lb.id)};
    de_result r = tstmt(db,
                        "SELECT account_id FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2"
                        " ORDER BY seat",
                        rc.tenant, a_l, 1, &st);
    while (r == DE_OK && n < DE_BACKEND_LOBBY_SEATS_MAX) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        accounts[n++] = de_backend_stmt_column_i64(st, 0);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    if ((i64)n < lb.min_seats) {
        play_fail(resp, 409, "not_enough_players", "the lobby needs min_seats players to start");
        return;
    }
    char tc[PLAY_TENANT_MAX + 1];
    if (!play_cstr(rc.tenant, tc, sizeof tc)) {
        play_fail(resp, 500, "internal_error", "bad tenant");
        return;
    }
    i64 session_host = lb.host;
    if (l->assign_host || l->assign_host_ex) {
        const de_backend_lobby_content lc = {.item = lb.item > 0 ? lb.item : 0,
                                             .version = lb.item > 0 ? lb.version : 0};
        const i64 pick = l->assign_host_ex
                             ? l->assign_host_ex(tc, lb.id, accounts, n, &lc, l->assign_host_ex_user)
                             : l->assign_host(tc, lb.id, accounts, n, l->assign_host_user);
        for (u32 i = 0; i < n; ++i) {
            if (accounts[i] == pick)
                session_host = pick;
        }
    }
    if (l->content && lb.item > 0) {
        char holder[32];
        holder_of(lb.id, holder);
        if (de_backend_content_pin(l->content, tc, lb.item, lb.version, holder) != DE_OK) {
            de_error_clear();
            play_fail(resp, 409, "content_unavailable", "the lobby's content version is gone");
            return;
        }
    }
    const i64 now = now_s(l);
    const arg args[] = {AI(lb.id), AI(LOBBY_STARTED), AI(session_host), AI(now)};
    r = tq(db,
           "UPDATE lobby SET state = ?3, session_host = ?4, started_at = ?5,"
           " code_expires_at = MIN(code_expires_at, ?5) WHERE tenant = ?1 AND id = ?2",
           rc.tenant, args, 4, NULL, NULL);
    if (r == DE_OK)
        r = tq(db, "DELETE FROM lobby_invite WHERE tenant = ?1 AND lobby_id = ?2", rc.tenant, a_l,
               1, NULL, NULL);
    if (r != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    respond_lobby(&rc, resp, 200, lb.id);
}

static void ticket_hash(de_str ticket, char hex[65]) {
    u8 h[32];
    de__sha256(ticket.ptr, ticket.len, h);
    play_hex32(h, hex);
}

/* The domain-separated tenant hash; never 0 (0 means a direct connect). */
u64 de_backend_tenant_token_user(const char *tenant) {
    if (!tenant)
        return 0;
    static const char k_domain[] = "dengine.session.tenant.v1";
    const size_t n = strlen(tenant);
    u8 buf[sizeof k_domain + PLAY_TENANT_MAX + 1];
    if (n > PLAY_TENANT_MAX)
        return 0;
    memcpy(buf, k_domain, sizeof k_domain); /* includes the NUL separator */
    memcpy(buf + sizeof k_domain, tenant, n);
    u8 h[32];
    de__sha256(buf, sizeof k_domain + n, h);
    u64 v = 0;
    for (u32 i = 0; i < 8; ++i)
        v = (v << 8) | h[i];
    return v ? v : 1u;
}

/* A connect token for `account` of `tenant` in base64url (DENG-1097). Never logged. */
static de_result make_connect_token(const de_backend_lobbies *l, de_str tenant, i64 account,
                                    i64 now, char *out, size_t *out_len) {
#if DE_HAS_NET
    char tc[PLAY_TENANT_MAX + 1];
    if (account <= 0 || !play_cstr(tenant, tc, sizeof tc))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "connect token: bad account or tenant");
    u8 raw[DE_NET_CONNECT_TOKEN_BYTES];
    const de_result r =
        de_net_connect_token_generate(l->connect_key, (u64)account, (u64)(now + l->connect_ttl_s),
                                      de_backend_tenant_token_user(tc), raw);
    if (r == DE_OK)
        *out_len = de__b64url_encode(raw, sizeof raw, out);
    crypto_wipe(raw, sizeof raw);
    return r;
#else
    (void)l, (void)tenant, (void)account, (void)now, (void)out, (void)out_len;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "connect token: built without the net module");
#endif
}

static void h_ticket(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    lobby lb;
    i64 seat = 0;
    if (!start(user, req, resp, &rc) || !load_visible(&rc, req, resp, &lb, &seat))
        return;
    if (!seat) {
        play_fail(resp, 403, "not_seated", "only a seated player gets a join ticket");
        return;
    }
    if (lb.state != LOBBY_STARTED) {
        play_fail(resp, 409, "lobby_not_started", "join tickets exist once the lobby starts");
        return;
    }
    u8 raw[TICKET_BYTES];
    char ticket[64];
    char hex[65];
    if (de__backend_random(raw, sizeof raw) != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "no randomness");
        return;
    }
    const size_t len = de__b64url_encode(raw, sizeof raw, ticket);
    ticket_hash((de_str){ticket, len}, hex);
    const i64 now = now_s(rc.l);
    char token[CONNECT_TOKEN_BYTES * 2u];
    size_t token_len = 0;
    char address[DE_BACKEND_SESSION_ADDRESS_MAX + 1];
    address[0] = '\0';
    if (rc.l->connect) {
        size_t alen = 0;
        char tc[PLAY_TENANT_MAX + 1];
        if (rc.l->session_address_fn && !play_cstr(rc.tenant, tc, sizeof tc)) {
            play_fail(resp, 500, "internal_error", "bad tenant");
            return;
        }
        if (rc.l->session_address_fn) {
            alen = rc.l->session_address_fn(tc, lb.id, lb.session_host, address,
                                            sizeof address, rc.l->session_address_user);
            if (alen >= sizeof address || (alen && strnlen(address, sizeof address) != alen))
                alen = sizeof address; /* invalid, below */
        }
        if (alen == 0) {
            memcpy(address, rc.l->session_address, sizeof address);
            alen = strlen(address);
        }
        if (!address_valid(address, alen)) {
            play_fail(resp, 500, "internal_error", "no session address for the session host");
            return;
        }
    }
    if (rc.l->connect && make_connect_token(rc.l, rc.tenant, rc.caller, now, token,
                                            &token_len) != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "no connect token");
        return;
    }
    const arg args[] = {AC(hex), AI(lb.id), AI(rc.caller), AI(seat),
                        AI(now + DE_BACKEND_JOIN_TICKET_TTL)};
    if (tq(rc.l->db,
           "INSERT INTO join_ticket(tenant, hash, lobby_id, account_id, seat, expires_at)"
           " VALUES(?1,?2,?3,?4,?5,?6)",
           rc.tenant, args, 5, NULL, NULL) != DE_OK) {
        crypto_wipe(token, sizeof token);
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("ticket"));
    de_backend_jw_string(jw, (de_str){ticket, len});
    de_backend_jw_key(jw, DE_STR("expires_in"));
    de_backend_jw_i64(jw, DE_BACKEND_JOIN_TICKET_TTL);
    de_backend_jw_key(jw, DE_STR("lobby_id"));
    de_backend_jw_i64(jw, lb.id);
    de_backend_jw_key(jw, DE_STR("session_host"));
    de_backend_jw_i64(jw, lb.session_host);
    de_backend_jw_key(jw, DE_STR("seat"));
    de_backend_jw_i64(jw, seat);
    if (rc.l->connect) {
        de_backend_jw_key(jw, DE_STR("connect_token"));
        de_backend_jw_string(jw, (de_str){token, token_len});
        de_backend_jw_key(jw, DE_STR("connect_expires_in"));
        de_backend_jw_i64(jw, rc.l->connect_ttl_s);
        de_backend_jw_key(jw, DE_STR("session_address"));
        de_backend_jw_string(jw, de_str_from_cstr(address));
    }
    de_backend_jw_object_end(jw);
    crypto_wipe(token, sizeof token);
}

/* ---------- Matchmaking ---------- */

/* Canonical key "field=i:<n>;" / "field=s:<text>;" in declared order; group size in `*group`. */
static bool match_key_of(const lcfg *c, const de_backend_json *key, char out[KEY_MAX],
                         i64 *group, de_backend_response *resp) {
    *group = c->min_seats;
    out[0] = '\0';
    if (key && !play_is_object(key)) {
        play_fail(resp, 422, "invalid_key", "key must be an object");
        return false;
    }
    if (de_backend_json_count(key) != c->field_count) {
        play_fail(resp, 422, "invalid_key", "key must hold exactly the tenant's queue fields");
        return false;
    }
    size_t len = 0;
    for (u32 i = 0; i < c->field_count; ++i) {
        const de_backend_json *v = de_backend_json_get(key, c->fields[i]);
        i64 n = 0;
        int w = 0;
        if (de_backend_json_i64(v, &n)) {
            w = snprintf(out + len, KEY_MAX - len, "%s=i:%lld;", c->fields[i], (long long)n);
            if (c->size_field[0] && strcmp(c->fields[i], c->size_field) == 0) {
                if (n < c->min_seats || n > c->max_seats) {
                    play_fail(resp, 422, "invalid_key", "the size field is outside min..max seats");
                    return false;
                }
                *group = n;
            }
        } else {
            const de_str s = de_backend_json_string(v);
            bool ok = de_backend_json_type_of(v) == DE_BACKEND_JSON_STRING && s.len >= 1 &&
                      s.len <= KEY_VALUE_MAX;
            for (size_t k = 0; ok && k < s.len; ++k) {
                const char ch = s.ptr[k];
                ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
            }
            if (!ok || (c->size_field[0] && strcmp(c->fields[i], c->size_field) == 0)) {
                play_fail(resp, 422, "invalid_key",
                          "key values are integers or 1..32 characters of [A-Za-z0-9_.-]");
                return false;
            }
            w = snprintf(out + len, KEY_MAX - len, "%s=s:%.*s;", c->fields[i], (int)s.len, s.ptr);
        }
        if (w < 0 || (size_t)w >= KEY_MAX - len) {
            play_fail(resp, 422, "invalid_key", "key is too long");
            return false;
        }
        len += (size_t)w;
    }
    return true;
}

static void h_queue_join(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    static const char *const k_keys[] = {"key"};
    if (!play_is_object(body)) {
        play_fail(resp, 422, "invalid_body", "body must be an object");
        return;
    }
    if (!only_keys(body, k_keys, 1, resp))
        return;
    de_backend_lobbies *l = rc.l;
    de_backend_db *db = l->db;
    lcfg c;
    if (cfg_load(l, rc.tenant, &c) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    char key[KEY_MAX];
    i64 group = 0;
    if (!match_key_of(&c, de_backend_json_get(body, "key"), key, &group, resp))
        return;
    const i64 now = now_s(l);
    de_result r = de_backend_db_begin(db);
    const arg a_me[] = {AI(rc.caller)};
    if (r == DE_OK)
        r = tq(db, "DELETE FROM lobby_queue WHERE tenant = ?1 AND account_id = ?2", rc.tenant,
               a_me, 1, NULL, NULL);
    const arg a_in[] = {AI(rc.caller), AC(key), AI(group), AI(now)};
    if (r == DE_OK)
        r = tq(db,
               "INSERT INTO lobby_queue(tenant, account_id, match_key, group_size, enqueued_at)"
               " VALUES(?1,?2,?3,?4,?5)",
               rc.tenant, a_in, 4, NULL, NULL);
    i64 accounts[DE_BACKEND_LOBBY_SEATS_MAX];
    u32 n = 0;
    de_backend_stmt *st = NULL;
    const arg a_key[] = {AC(key), AI(group)};
    if (r == DE_OK)
        r = tstmt(db,
                  "SELECT account_id FROM lobby_queue WHERE tenant = ?1 AND match_key = ?2"
                  " AND lobby_id IS NULL ORDER BY enqueued_at, id LIMIT ?3",
                  rc.tenant, a_key, 2, &st);
    while (r == DE_OK && n < DE_BACKEND_LOBBY_SEATS_MAX) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        accounts[n++] = de_backend_stmt_column_i64(st, 0);
    }
    de_backend_stmt_finalize(st);
    i64 lobby_id = 0;
    if (r == DE_OK && (i64)n == group) {
        r = lobby_insert(l, rc.tenant, &c, accounts[0], c.min_seats, c.max_seats, 0, 0,
                         DE_STR("{}"), key, &lobby_id);
        for (u32 i = 1; r == DE_OK && i < n; ++i)
            r = seat_add(db, rc.tenant, lobby_id, accounts[i], now);
        for (u32 i = 0; r == DE_OK && i < n; ++i) {
            const arg a_m[] = {AI(accounts[i]), AI(lobby_id)};
            r = tq(db,
                   "UPDATE lobby_queue SET lobby_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
                   rc.tenant, a_m, 2, NULL, NULL);
        }
    }
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, lobby_id ? 200 : 202);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("status"));
    de_backend_jw_cstr(jw, lobby_id ? "matched" : "queued");
    de_backend_jw_key(jw, DE_STR("key"));
    de_backend_jw_cstr(jw, key);
    if (lobby_id) {
        de_backend_jw_key(jw, DE_STR("lobby_id"));
        de_backend_jw_i64(jw, lobby_id);
    }
    de_backend_jw_object_end(jw);
}

static void h_queue_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(rc.caller)};
    bool row = false;
    if (tstmt(rc.l->db,
              "SELECT match_key, lobby_id, enqueued_at FROM lobby_queue WHERE tenant = ?1"
              " AND account_id = ?2",
              rc.tenant, args, 1, &st) != DE_OK ||
        de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("status"));
    if (!row) {
        de_backend_jw_cstr(jw, "none");
    } else {
        const bool matched = !de_backend_stmt_column_is_null(st, 1);
        de_backend_jw_cstr(jw, matched ? "matched" : "queued");
        de_backend_jw_key(jw, DE_STR("key"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 0));
        de_backend_jw_key(jw, DE_STR("since"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        if (matched) {
            de_backend_jw_key(jw, DE_STR("lobby_id"));
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        }
    }
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
}

static void h_queue_leave(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const arg args[] = {AI(rc.caller)};
    if (tq(rc.l->db, "DELETE FROM lobby_queue WHERE tenant = ?1 AND account_id = ?2", rc.tenant,
           args, 1, NULL, NULL) != DE_OK) {
        play_fail_db(rc.l->db, resp, false);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* ---------- Session-host API ---------- */

de_result de_backend_lobbies_redeem_ticket(de_backend_lobbies *l, const char *tenant,
                                           const char *ticket, de_backend_join_ticket *out) {
    if (!l || !tenant || !ticket || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_lobbies_redeem_ticket: NULL argument");
    const de_str t = de_str_from_cstr(tenant);
    char hex[65];
    ticket_hash(de_str_from_cstr(ticket), hex);
    const arg args[] = {AC(hex), AI(now_s(l))};
    DE_TRY(tq(l->db,
              "UPDATE join_ticket SET used_at = ?3 WHERE tenant = ?1 AND hash = ?2"
              " AND used_at IS NULL AND expires_at > ?3",
              t, args, 2, NULL, NULL));
    if (de_backend_db_changes(l->db) != 1)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_lobbies_redeem_ticket: no such ticket");
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(l->db,
                 "SELECT lobby_id, account_id, seat FROM join_ticket WHERE tenant = ?1"
                 " AND hash = ?2",
                 t, args, 1, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        out->lobby_id = de_backend_stmt_column_i64(st, 0);
        out->account_id = de_backend_stmt_column_i64(st, 1);
        out->seat = de_backend_stmt_column_i64(st, 2);
    }
    de_backend_stmt_finalize(st);
    return r;
}

de_result de_backend_lobbies_session(de_backend_lobbies *l, const char *tenant, i64 lobby_id,
                                     de_backend_lobby_session *out) {
    if (!l || !tenant || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_lobbies_session: NULL argument");
    memset(out, 0, sizeof *out);
    const de_str t = de_str_from_cstr(tenant);
    lobby lb;
    bool found = false;
    DE_TRY(lobby_load(l->db, t, lobby_id, &lb, &found));
    if (!found || lb.state != LOBBY_STARTED)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_lobbies_session: no started lobby %lld",
                       (long long)lobby_id);
    de_backend_stmt *st = NULL;
    const arg a_l[] = {AI(lobby_id)};
    DE_TRY(tstmt(l->db,
                 "SELECT account_id FROM lobby_seat WHERE tenant = ?1 AND lobby_id = ?2"
                 " ORDER BY seat",
                 t, a_l, 1, &st));
    de_result r = DE_OK;
    while (out->count < DE_BACKEND_LOBBY_SEATS_MAX) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        out->accounts[out->count++] = de_backend_stmt_column_i64(st, 0);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        memset(out, 0, sizeof *out);
        return r;
    }
    out->content.item = lb.item > 0 ? lb.item : 0;
    out->content.version = lb.item > 0 ? lb.version : 0;
    out->session_host = lb.session_host;
    return DE_OK;
}

de_result de_backend_lobbies_close(de_backend_lobbies *l, const char *tenant, i64 lobby_id) {
    if (!l || !tenant)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_lobbies_close: NULL argument");
    const de_str t = de_str_from_cstr(tenant);
    lobby lb;
    bool found = false;
    DE_TRY(lobby_load(l->db, t, lobby_id, &lb, &found));
    if (!found)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_lobbies_close: no such lobby");
    if (lb.state == LOBBY_CLOSED)
        return DE_OK;
    return close_lobby(l, t, &lb);
}

/* ---------- Lifetime ---------- */

/* The connect token settings (DENG-1097). Never prints the key. */
static de_result connect_desc_check(const de_backend_lobbies_desc *d) {
#if DE_HAS_NET
    u8 any = 0;
    for (u32 i = 0; i < DE_BACKEND_CONNECT_KEY_BYTES; ++i)
        any |= d->connect_key[i];
    if (!any)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_lobbies_create: all-zero connect key");
    if (d->connect_token_ttl_s > DE_BACKEND_CONNECT_TOKEN_TTL_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_lobbies_create: connect_token_ttl_s over %u",
                       DE_BACKEND_CONNECT_TOKEN_TTL_MAX);
    if (d->session_address || !d->session_address_fn) {
        if (!address_valid(d->session_address, d->session_address ? strlen(d->session_address) : 0))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_backend_lobbies_create: connect_key needs a session_address "
                           "host:port");
    }
    return DE_OK;
#else
    (void)d;
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "de_backend_lobbies_create: connect tokens need the net module");
#endif
}

de_result de_backend_lobbies_create(de_backend_server *srv, const de_backend_lobbies_desc *desc,
                                    de_backend_lobbies **out) {
    if (!srv || !desc || !desc->auth || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_lobbies_create: NULL argument");
    if (desc->connect_key) {
        DE_TRY(connect_desc_check(desc));
    }
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_lobbies *l =
        (de_backend_lobbies *)DE_ALLOC(alloc, sizeof *l, DE_ALIGNOF(de_backend_lobbies), tag);
    if (!l)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_lobbies_create: no memory");
    memset(l, 0, sizeof *l);
    l->alloc = alloc;
    l->tag = tag;
    l->db = de_backend_server_db(srv);
    l->tc = desc->tenancy;
    l->content = desc->content;
    l->assign_host = desc->assign_host;
    l->assign_host_user = desc->assign_host_user;
    l->assign_host_ex = desc->assign_host_ex;
    l->assign_host_ex_user = desc->assign_host_ex_user;
    l->clock = desc->clock;
    l->clock_user = desc->clock_user;
    if (desc->connect_key) {
        l->connect = true;
        memcpy(l->connect_key, desc->connect_key, sizeof l->connect_key);
        if (desc->session_address)
            memcpy(l->session_address, desc->session_address, strlen(desc->session_address) + 1);
        l->session_address_fn = desc->session_address_fn;
        l->session_address_user = desc->session_address_user;
        l->connect_ttl_s = desc->connect_token_ttl_s ? (i64)desc->connect_token_ttl_s
                                                     : DE_BACKEND_CONNECT_TOKEN_TTL;
    }
    de_result r = de_backend_db_migrate(
        l->db, "lobbies", k_lobby_migrations,
        (u32)(sizeof k_lobby_migrations / sizeof k_lobby_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"lobbies", section_validate, section_apply,
                                                    section_remove, l};
        r = de_backend_tenancy_add_section(l->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "lobbies",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = l,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
        r = de_backend_tenancy_add_data(l->tc, &data);
    }
    const de_backend_route_class cls = DE_BACKEND_CLASS_LOBBY;
    const play_route routes[] = {
        {DE_BACKEND_POST, "lobbies", h_create, SMALL_BODY, cls},
        {DE_BACKEND_GET, "lobbies/mine", h_mine, 0, cls},
        {DE_BACKEND_POST, "lobbies/join", h_join_code, 0, cls},
        {DE_BACKEND_GET, "lobbies/{id}", h_get, 0, cls},
        {DE_BACKEND_PATCH, "lobbies/{id}", h_patch, SMALL_BODY, cls},
        {DE_BACKEND_POST, "lobbies/{id}/invites", h_invite, 0, cls},
        {DE_BACKEND_POST, "lobbies/{id}/join", h_join_invite, 0, cls},
        {DE_BACKEND_POST, "lobbies/{id}/leave", h_leave, 0, cls},
        {DE_BACKEND_POST, "lobbies/{id}/start", h_start, 0, cls},
        {DE_BACKEND_POST, "lobbies/{id}/ticket", h_ticket, 0, cls},
        {DE_BACKEND_POST, "matchmaking/queue", h_queue_join, 0, cls},
        {DE_BACKEND_GET, "matchmaking/queue", h_queue_get, 0, cls},
        {DE_BACKEND_DELETE, "matchmaking/queue", h_queue_leave, 0, cls},
    };
    if (r == DE_OK)
        r = play_add_routes(srv, routes, (u32)(sizeof routes / sizeof routes[0]), l);
    if (r != DE_OK) {
        crypto_wipe(l, sizeof *l);
        DE_FREE(alloc, l, sizeof *l);
        return r;
    }
    *out = l;
    return DE_OK;
}

void de_backend_lobbies_destroy(de_backend_lobbies *l) {
    if (!l)
        return;
    const de_allocator *alloc = l->alloc;
    crypto_wipe(l, sizeof *l); /* the connect key */
    DE_FREE(alloc, l, sizeof *l);
}
