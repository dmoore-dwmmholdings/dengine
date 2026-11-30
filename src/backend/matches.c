/* matches.c: de_backend match history (DENG-1094, Disegno DBE-R48).
 *
 * One match_history row per finished match and one match_seat row per seat that has an account.
 * The session host writes them (de_backend_matches_record, from the session pool's on_result);
 * players read their own matches at GET me/matches (DBE-R48.AC2, AC3). Retention runs at each
 * record (DBE-R48.AC4). Every statement is scoped to the tenant at ?1 (DBE-R10). */
#include "play_common.h"

#define MATCH_DEFAULT_KEEP_DAYS 365
#define MATCH_KEEP_DAYS_MAX     3650
#define MATCH_DEFAULT_PER_ACC   1000
#define MATCH_PER_ACC_MAX       10000

struct de_backend_matches {
    const de_allocator *alloc;
    u32 tag;
    de_backend_db *db;
    de_backend_tenancy *tc;
    de_backend_clock_fn clock;
    void *clock_user;
};

static const de_backend_migration k_matches_migrations[] = {
    {1, "CREATE TABLE match_history(match_id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " tenant TEXT NOT NULL, lobby_id INTEGER NOT NULL, ended_at INTEGER NOT NULL,"
        " reason INTEGER NOT NULL, seats INTEGER NOT NULL, actions INTEGER NOT NULL,"
        " content_item INTEGER, content_version INTEGER, seed TEXT, commitment TEXT,"
        " final_state_hash TEXT, worker_crashed INTEGER NOT NULL) STRICT;"
        "CREATE INDEX match_history_ended ON match_history(tenant, ended_at);"
        "CREATE TABLE match_seat(tenant TEXT NOT NULL, match_id INTEGER NOT NULL,"
        " seat INTEGER NOT NULL, account_id INTEGER NOT NULL, score INTEGER,"
        " PRIMARY KEY(tenant, match_id, seat)) STRICT;"
        "CREATE INDEX match_seat_account ON match_seat(tenant, account_id, match_id);"
        "CREATE TABLE match_config(tenant TEXT PRIMARY KEY, keep_days INTEGER NOT NULL,"
        " max_per_account INTEGER NOT NULL) STRICT;"},
};

/* ---------- Config section "match_history" ---------- */

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    (void)tenant;
    (void)user;
    if (!value)
        return;
    if (!play_is_object(value)) {
        de_backend_config_error(errs, "match_history", "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        const de_str key = de_backend_json_key_at(value, i);
        i64 n = 0;
        const bool num = de_backend_json_i64(de_backend_json_at(value, i), &n);
        if (de_str_eq(key, DE_STR("keep_days"))) {
            if (!num || n < 1 || n > MATCH_KEEP_DAYS_MAX)
                de_backend_config_error(errs, "match_history.keep_days", "must be 1..3650");
        } else if (de_str_eq(key, DE_STR("max_per_account"))) {
            if (!num || n < 1 || n > MATCH_PER_ACC_MAX)
                de_backend_config_error(errs, "match_history.max_per_account",
                                        "must be 1..10000");
        } else {
            de_backend_config_error(errs, "match_history",
                                    "unknown key (only \"keep_days\", \"max_per_account\")");
        }
    }
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_matches *m = user;
    i64 days = MATCH_DEFAULT_KEEP_DAYS, per = MATCH_DEFAULT_PER_ACC;
    if (value) {
        (void)de_backend_json_i64(de_backend_json_get(value, "keep_days"), &days);
        (void)de_backend_json_i64(de_backend_json_get(value, "max_per_account"), &per);
    }
    const arg args[] = {AI(days), AI(per)};
    return tq(m->db,
              "INSERT OR REPLACE INTO match_config(tenant, keep_days, max_per_account)"
              " VALUES(?1,?2,?3)",
              de_str_from_cstr(tenant), args, 2, NULL, NULL);
}

static void section_remove(const char *tenant, void *user) {
    de_backend_matches *m = user;
    if (tq(m->db, "DELETE FROM match_config WHERE tenant = ?1", de_str_from_cstr(tenant), NULL, 0,
           NULL, NULL) != DE_OK)
        de_error_clear();
}

static de_result limits_of(de_backend_matches *m, de_str tenant, i64 *days, i64 *per) {
    *days = MATCH_DEFAULT_KEEP_DAYS;
    *per = MATCH_DEFAULT_PER_ACC;
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(m->db, "SELECT keep_days, max_per_account FROM match_config WHERE tenant = ?1",
                 tenant, NULL, 0, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        *days = de_backend_stmt_column_i64(st, 0);
        *per = de_backend_stmt_column_i64(st, 1);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Tenant data (DBE-R41, DBE-R43, DBE-R44, DBE-R48.AC5) ---------- */

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_matches *m = user;
    static const table_dump tables[] = {
        {"matches",
         "SELECT match_id, lobby_id, ended_at, reason, seats, actions, content_item,"
         " content_version, seed, commitment, final_state_hash, worker_crashed"
         " FROM match_history WHERE tenant = ?1 ORDER BY match_id",
         "match_id,lobby_id,ended_at,reason,seats,actions,content_item,content_version,seed,"
         "commitment,final_state_hash,worker_crashed",
         "iiiiiiiittti"},
        {"seats",
         "SELECT match_id, seat, account_id, score FROM match_seat WHERE tenant = ?1"
         " ORDER BY match_id, seat",
         "match_id,seat,account_id,score", "iiii"},
        {"config", "SELECT keep_days, max_per_account FROM match_config WHERE tenant = ?1",
         "keep_days,max_per_account", "ii"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(play_dump(m->alloc, m->tag, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM match_seat WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM match_history WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM match_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* The player's matches with their own seat only (other players' accounts stay out). */
static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_matches *m = user;
    static const table_dump tables[] = {
        {"matches",
         "SELECT h.match_id, h.lobby_id, h.ended_at, h.reason, h.seats, h.actions,"
         " h.content_item, h.content_version, s.seat, s.score FROM match_seat s"
         " JOIN match_history h ON h.tenant = s.tenant AND h.match_id = s.match_id"
         " WHERE s.tenant = ?1 AND s.account_id = ?2 ORDER BY s.match_id, s.seat",
         "match_id,lobby_id,ended_at,reason,seats,actions,content_item,content_version,seat,score",
         "iiiiiiiiii"},
    };
    return play_dump_account(m->alloc, m->tag, db, tenant, account, jw, tables, 1);
}

static de_result delete_orphans(de_backend_db *db, de_str t) {
    return tq(db,
              "DELETE FROM match_history WHERE tenant = ?1 AND NOT EXISTS (SELECT 1 FROM"
              " match_seat s WHERE s.tenant = ?1 AND s.match_id = match_history.match_id)",
              t, NULL, 0, NULL, NULL);
}

static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg args[] = {AI(account)};
    DE_TRY(tq(db, "DELETE FROM match_seat WHERE tenant = ?1 AND account_id = ?2", t, args, 1,
              NULL, NULL));
    return delete_orphans(db, t);
}

static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const arg a[] = {AI(from), AI(to)};
    return tq(db, "UPDATE match_seat SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              de_str_from_cstr(tenant), a, 2, NULL, NULL);
}

/* ---------- Recording (the session host) ---------- */

static void hex_or_null(const u8 *h, char out[65], arg *a) {
    if (!h) {
        *a = ANULL;
        return;
    }
    play_hex32(h, out);
    *a = AC(out);
}

static de_result record_in(de_backend_matches *m, de_str t, const de_backend_match_record *rec,
                           i64 *out_id) {
    de_backend_db *db = m->db;
    i64 days = 0, per = 0;
    DE_TRY(limits_of(m, t, &days, &per));
    const i64 now = play_now(m->clock, m->clock_user);
    char seed[65], commit[65], fsh[65];
    arg a_seed, a_commit, a_fsh;
    hex_or_null(rec->seed, seed, &a_seed);
    hex_or_null(rec->commitment, commit, &a_commit);
    hex_or_null(rec->final_state_hash, fsh, &a_fsh);
    const bool has_content = rec->content_item > 0;
    const arg args[] = {AI(rec->lobby_id),
                        AI(now),
                        AI(rec->reason),
                        AI(rec->seats),
                        AI(rec->actions),
                        has_content ? AI(rec->content_item) : ANULL,
                        has_content ? AI(rec->content_version) : ANULL,
                        a_seed,
                        a_commit,
                        a_fsh,
                        AI(rec->worker_crashed ? 1 : 0)};
    DE_TRY(tq(db,
              "INSERT INTO match_history(tenant, lobby_id, ended_at, reason, seats, actions,"
              " content_item, content_version, seed, commitment, final_state_hash,"
              " worker_crashed) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)",
              t, args, 11, NULL, NULL));
    const i64 id = de_backend_db_last_insert_id(db);
    for (u32 s = 0; s < rec->seats; ++s) {
        if (rec->accounts[s] <= 0)
            continue;
        const arg sa[] = {AI(id), AI(s), AI(rec->accounts[s]),
                          rec->scores ? AI(rec->scores[s]) : ANULL};
        DE_TRY(tq(db,
                  "INSERT INTO match_seat(tenant, match_id, seat, account_id, score)"
                  " VALUES(?1,?2,?3,?4,?5)",
                  t, sa, 4, NULL, NULL));
    }
    /* Retention (DBE-R48.AC4): by age for the tenant, then by count per seated account. */
    const arg a_cut[] = {AI(now - days * 86400)};
    DE_TRY(tq(db,
              "DELETE FROM match_seat WHERE tenant = ?1 AND match_id IN (SELECT match_id FROM"
              " match_history WHERE tenant = ?1 AND ended_at < ?2)",
              t, a_cut, 1, NULL, NULL));
    for (u32 s = 0; s < rec->seats; ++s) {
        if (rec->accounts[s] <= 0)
            continue;
        const arg ap[] = {AI(rec->accounts[s]), AI(per)};
        DE_TRY(tq(db,
                  "DELETE FROM match_seat WHERE tenant = ?1 AND account_id = ?2 AND match_id <"
                  " (SELECT COALESCE(MIN(match_id), 0) FROM (SELECT match_id FROM match_seat"
                  " WHERE tenant = ?1 AND account_id = ?2 ORDER BY match_id DESC LIMIT ?3))",
                  t, ap, 2, NULL, NULL));
    }
    DE_TRY(delete_orphans(db, t));
    bool kept = false;
    const arg a_id[] = {AI(id)};
    DE_TRY(tq(db, "SELECT 1 FROM match_history WHERE tenant = ?1 AND match_id = ?2", t, a_id, 1,
              NULL, &kept));
    *out_id = kept ? id : 0;
    return DE_OK;
}

de_result de_backend_matches_record(de_backend_matches *m, const char *tenant,
                                    const de_backend_match_record *rec, i64 *out_id) {
    if (!m || !tenant || !rec || (rec->seats && !rec->accounts))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_matches_record: NULL argument");
    if (out_id)
        *out_id = 0;
    bool any = false;
    for (u32 s = 0; s < rec->seats; ++s)
        any = any || rec->accounts[s] > 0;
    if (!any)
        return DE_OK; /* no player to show it to */
    /* A savepoint nests inside a caller's transaction and starts one when there is none. */
    DE_TRY(de_backend_db_exec(m->db, "SAVEPOINT match_record"));
    i64 id = 0;
    de_result r = record_in(m, de_str_from_cstr(tenant), rec, &id);
    if (r != DE_OK) {
        const de_error *e = de_error_last();
        de_error saved;
        if (e)
            saved = *e;
        (void)de_backend_db_exec(m->db, "ROLLBACK TO match_record");
        (void)de_backend_db_exec(m->db, "RELEASE match_record");
        if (!e)
            return r;
        return DE_FAIL(saved.result, "de_backend_matches_record: %s", saved.message);
    }
    r = de_backend_db_exec(m->db, "RELEASE match_record");
    if (r == DE_OK && out_id)
        *out_id = id;
    return r;
}

/* ---------- Route GET me/matches ---------- */

static const char *reason_name(i64 reason) {
    switch (reason) {
    case 1: return "finished";
    case 2: return "abandoned";
    case 3: return "aborted";
    default: return "unknown";
    }
}

static void col_i64_or_null(de_backend_jw *jw, de_backend_stmt *st, u32 col) {
    if (de_backend_stmt_column_is_null(st, col))
        de_backend_jw_null(jw);
    else
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, col));
}

static void col_text_or_null(de_backend_jw *jw, de_backend_stmt *st, u32 col) {
    if (de_backend_stmt_column_is_null(st, col))
        de_backend_jw_null(jw);
    else
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, col));
}

static bool write_seats(de_backend_matches *m, de_backend_jw *jw, de_str tenant, i64 match_id) {
    de_backend_stmt *st = NULL;
    const arg a[] = {AI(match_id)};
    if (tstmt(m->db,
              "SELECT seat, account_id, score FROM match_seat WHERE tenant = ?1 AND match_id = ?2"
              " ORDER BY seat",
              tenant, a, 1, &st) != DE_OK)
        return false;
    de_backend_jw_key(jw, DE_STR("seats"));
    de_backend_jw_array_begin(jw);
    bool ok = true;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            ok = false;
            break;
        }
        if (!row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("seat"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("score"));
        col_i64_or_null(jw, st, 2);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return ok;
}

static void h_list(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_matches *m = user;
    const de_str tenant = de_backend_request_tenant(req);
    const i64 caller = play_caller(req);
    if (!caller || !tenant.len) {
        play_fail(resp, 401, "unauthenticated", "sign in first");
        return;
    }
    /* Newest first; the cursor holds the match_id of the last match sent (DBE-R48.AC3). */
    de_backend_page pg;
    if (de_backend_page_read(req, resp, 20, 100, 1, &pg) != DE_OK) {
        de_error_clear();
        return;
    }
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(caller), AI(pg.has_cursor ? pg.keys[0] : INT64_MAX),
                        AI((i64)pg.limit + 1)};
    if (tstmt(m->db,
              "SELECT h.match_id, h.lobby_id, h.ended_at, h.reason, h.content_item,"
              " h.content_version, MIN(s.seat), s.score, h.actions, h.seed, h.commitment,"
              " h.final_state_hash, h.worker_crashed FROM match_seat s"
              " JOIN match_history h ON h.tenant = s.tenant AND h.match_id = s.match_id"
              " WHERE s.tenant = ?1 AND s.account_id = ?2 AND s.match_id < ?3"
              " GROUP BY s.match_id ORDER BY s.match_id DESC LIMIT ?4",
              tenant, args, 3, &st) != DE_OK) {
        play_fail_db(m->db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("matches"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK || !row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("match_id"));
        de_backend_jw_i64(jw, last);
        de_backend_jw_key(jw, DE_STR("lobby_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("ended_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_key(jw, DE_STR("reason"));
        de_backend_jw_cstr(jw, reason_name(de_backend_stmt_column_i64(st, 3)));
        de_backend_jw_key(jw, DE_STR("content_item"));
        col_i64_or_null(jw, st, 4);
        de_backend_jw_key(jw, DE_STR("content_version"));
        col_i64_or_null(jw, st, 5);
        de_backend_jw_key(jw, DE_STR("seat"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 6));
        de_backend_jw_key(jw, DE_STR("score"));
        col_i64_or_null(jw, st, 7);
        de_backend_jw_key(jw, DE_STR("actions"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 8));
        de_backend_jw_key(jw, DE_STR("seed"));
        col_text_or_null(jw, st, 9);
        de_backend_jw_key(jw, DE_STR("commitment"));
        col_text_or_null(jw, st, 10);
        de_backend_jw_key(jw, DE_STR("final_state_hash"));
        col_text_or_null(jw, st, 11);
        de_backend_jw_key(jw, DE_STR("worker_crashed"));
        de_backend_jw_bool(jw, de_backend_stmt_column_i64(st, 12) != 0);
        (void)write_seats(m, jw, tenant, last);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
    de_error_clear();
}

/* ---------- Lifetime ---------- */

de_result de_backend_matches_create(de_backend_server *srv, const de_backend_matches_desc *desc,
                                    de_backend_matches **out) {
    if (!srv || !desc || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_matches_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_matches *m =
        (de_backend_matches *)DE_ALLOC(alloc, sizeof *m, DE_ALIGNOF(de_backend_matches), tag);
    if (!m)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_matches_create: no memory");
    memset(m, 0, sizeof *m);
    m->alloc = alloc;
    m->tag = tag;
    m->db = de_backend_server_db(srv);
    m->tc = desc->tenancy;
    m->clock = desc->clock;
    m->clock_user = desc->clock_user;
    de_result r = de_backend_db_migrate(
        m->db, "matches", k_matches_migrations,
        (u32)(sizeof k_matches_migrations / sizeof k_matches_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"match_history", section_validate,
                                                    section_apply, section_remove, m};
        r = de_backend_tenancy_add_section(m->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "matches",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = m,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
        r = de_backend_tenancy_add_data(m->tc, &data);
    }
    const play_route routes[] = {
        {DE_BACKEND_GET, "me/matches", h_list, 0, DE_BACKEND_CLASS_API},
    };
    if (r == DE_OK)
        r = play_add_routes(srv, routes, (u32)(sizeof routes / sizeof routes[0]), m);
    if (r != DE_OK) {
        DE_FREE(alloc, m, sizeof *m);
        return r;
    }
    *out = m;
    return DE_OK;
}

void de_backend_matches_destroy(de_backend_matches *m) {
    if (!m)
        return;
    DE_FREE(m->alloc, m, sizeof *m);
}
