/* leaderboard.c: de_backend leaderboards (DENG-952, Disegno DBE-R14).
 *
 * Boards are declared in the tenant's "leaderboards" config. A score row belongs to one board,
 * content item (0 when the board is not per item), period start and account. A reset only moves
 * the "current" period forward: older periods keep their rows and stay readable with ?period=
 * (DBE-R14.AC2). rank_key is -score on a descending board and score on an ascending one, so one
 * ORDER BY rank_key, at, account_id ranks both (an earlier score wins a tie).
 *
 * Scores come in only through de_backend_leaderboards_submit() (session host process, server
 * hooks). The client route answers 403 (DBE-R14.AC1). */
#include "play_common.h"

#include <stdio.h>

#define BOARDS_MAX     32u
#define BOARD_ID_MAX   32u
#define LIST_DEFAULT   25
#define LIST_MAX       100
#define FRIENDS_MAX    100u
#define DAY_S          86400
#define WEEK_S         604800

typedef enum reset_kind { RESET_NONE = 0, RESET_DAILY, RESET_WEEKLY, RESET_MONTHLY } reset_kind;

typedef struct board {
    bool desc;
    reset_kind reset;
    i64 weekday; /* ISO 1..7 */
    i64 hour;    /* 0..23 */
    bool per_content;
    bool keep_latest;
} board;

struct de_backend_leaderboards {
    const de_allocator *alloc;
    u32 tag;
    de_backend_db *db;
    de_backend_tenancy *tc;
    de_backend_clock_fn clock;
    void *clock_user;
};

static const de_backend_migration k_lb_migrations[] = {
    {1, "CREATE TABLE lb_board(tenant TEXT NOT NULL, board TEXT NOT NULL,"
        " order_desc INTEGER NOT NULL, reset INTEGER NOT NULL, weekday INTEGER NOT NULL,"
        " hour INTEGER NOT NULL, per_content INTEGER NOT NULL, keep_latest INTEGER NOT NULL,"
        " PRIMARY KEY(tenant, board)) STRICT;"
        "CREATE TABLE lb_score(tenant TEXT NOT NULL, board TEXT NOT NULL,"
        " content_item INTEGER NOT NULL DEFAULT 0, period INTEGER NOT NULL,"
        " account_id INTEGER NOT NULL, score INTEGER NOT NULL, rank_key INTEGER NOT NULL,"
        " at INTEGER NOT NULL,"
        " PRIMARY KEY(tenant, board, content_item, period, account_id)) STRICT;"
        "CREATE INDEX lb_score_rank ON lb_score(tenant, board, content_item, period, rank_key,"
        " at, account_id);"},
};

static i64 now_s(const de_backend_leaderboards *lb) {
    return play_now(lb->clock, lb->clock_user);
}

/* ---------- Periods (UTC) ---------- */

static i64 floor_div(i64 a, i64 b) {
    i64 q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        --q;
    return q;
}

/* Days since 1970-01-01 of a civil date (H. Hinnant's algorithm). */
static i64 days_from_civil(i64 y, i64 m, i64 d) {
    y -= m <= 2;
    const i64 era = floor_div(y, 400);
    const i64 yoe = y - era * 400;
    const i64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const i64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(i64 z, i64 *y, i64 *m) {
    z += 719468;
    const i64 era = floor_div(z, 146097);
    const i64 doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const i64 mp = (5 * doy + 2) / 153;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = yoe + era * 400 + (*m <= 2);
}

/* The period that holds `at`: [start, end). A board that never resets has start = end = 0. */
static void period_of(const board *b, i64 at, i64 *start, i64 *end) {
    const i64 hour_s = b->hour * 3600;
    switch (b->reset) {
    case RESET_NONE: *start = *end = 0; return;
    case RESET_DAILY:
        *start = floor_div(at - hour_s, DAY_S) * DAY_S + hour_s;
        *end = *start + DAY_S;
        return;
    case RESET_WEEKLY: {
        /* 1970-01-01 was a Thursday (ISO 4). */
        const i64 off = ((b->weekday - 4 + 7) % 7) * DAY_S + hour_s;
        *start = floor_div(at - off, WEEK_S) * WEEK_S + off;
        *end = *start + WEEK_S;
        return;
    }
    case RESET_MONTHLY: {
        i64 y = 0, m = 0;
        civil_from_days(floor_div(at - hour_s, DAY_S), &y, &m);
        *start = days_from_civil(y, m, 1) * DAY_S + hour_s;
        *end = days_from_civil(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) * DAY_S + hour_s;
        return;
    }
    }
}

/* ---------- Config section "leaderboards" ---------- */

static bool reset_from(const de_backend_json *v, reset_kind *out) {
    static const char *const k_names[] = {"none", "daily", "weekly", "monthly"};
    const de_str s = de_backend_json_string(v);
    for (u32 i = 0; i < 4; ++i) {
        if (de_str_eq(s, de_str_from_cstr(k_names[i]))) {
            *out = (reset_kind)i;
            return true;
        }
    }
    return false;
}

static void cfg_error(de_backend_config_errors *errs, de_str id, const char *field,
                      const char *msg) {
    char path[96];
    if (id.len)
        snprintf(path, sizeof path, "leaderboards.boards.%.*s%s%s", (int)id.len, id.ptr,
                 field ? "." : "", field ? field : "");
    else
        snprintf(path, sizeof path, "leaderboards%s%s", field ? "." : "", field ? field : "");
    de_backend_config_error(errs, path, msg);
}

/* Reads one board declaration; reports problems when `errs` is not NULL. */
static bool board_from(const de_backend_json *v, de_str id, board *b,
                       de_backend_config_errors *errs) {
    *b = (board){true, RESET_NONE, 1, 0, false, false};
    if (!play_is_object(v)) {
        if (errs)
            cfg_error(errs, id, NULL, "must be an object");
        return false;
    }
    bool ok = true;
    for (u32 k = 0; k < de_backend_json_count(v); ++k) {
        const de_str key = de_backend_json_key_at(v, k);
        const de_backend_json *x = de_backend_json_at(v, k);
        const de_str s = de_backend_json_string(x);
        const de_backend_json_type t = de_backend_json_type_of(x);
        const bool is_bool = t == DE_BACKEND_JSON_TRUE || t == DE_BACKEND_JSON_FALSE;
        i64 n = 0;
        const char *bad = NULL;
        const char *field = NULL;
        if (de_str_eq(key, DE_STR("order"))) {
            if (de_str_eq(s, DE_STR("desc")) || de_str_eq(s, DE_STR("asc")))
                b->desc = de_str_eq(s, DE_STR("desc"));
            else
                field = "order", bad = "must be \"desc\" or \"asc\"";
        } else if (de_str_eq(key, DE_STR("reset"))) {
            if (!reset_from(x, &b->reset))
                field = "reset", bad = "must be \"none\", \"daily\", \"weekly\" or \"monthly\"";
        } else if (de_str_eq(key, DE_STR("reset_weekday"))) {
            if (de_backend_json_i64(x, &n) && n >= 1 && n <= 7)
                b->weekday = n;
            else
                field = "reset_weekday", bad = "must be 1..7 (Monday = 1)";
        } else if (de_str_eq(key, DE_STR("reset_hour"))) {
            if (de_backend_json_i64(x, &n) && n >= 0 && n <= 23)
                b->hour = n;
            else
                field = "reset_hour", bad = "must be 0..23 (UTC)";
        } else if (de_str_eq(key, DE_STR("per_content"))) {
            if (is_bool)
                b->per_content = t == DE_BACKEND_JSON_TRUE;
            else
                field = "per_content", bad = "must be true or false";
        } else if (de_str_eq(key, DE_STR("keep"))) {
            if (de_str_eq(s, DE_STR("best")) || de_str_eq(s, DE_STR("latest")))
                b->keep_latest = de_str_eq(s, DE_STR("latest"));
            else
                field = "keep", bad = "must be \"best\" or \"latest\"";
        } else {
            bad = "unknown key";
        }
        if (bad) {
            ok = false;
            if (errs)
                cfg_error(errs, id, field, bad);
        }
    }
    return ok;
}

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    (void)tenant;
    (void)user;
    const de_str none = {NULL, 0};
    if (!value)
        return;
    if (!play_is_object(value)) {
        cfg_error(errs, none, NULL, "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        if (!de_str_eq(de_backend_json_key_at(value, i), DE_STR("boards")))
            cfg_error(errs, none, NULL, "unknown key (only \"boards\")");
    }
    const de_backend_json *boards = de_backend_json_get(value, "boards");
    if (!boards)
        return;
    if (!play_is_object(boards)) {
        cfg_error(errs, none, "boards", "must be an object");
        return;
    }
    if (de_backend_json_count(boards) > BOARDS_MAX)
        cfg_error(errs, none, "boards", "at most 32 boards");
    for (u32 i = 0; i < de_backend_json_count(boards); ++i) {
        const de_str id = de_backend_json_key_at(boards, i);
        board b;
        if (!play_valid_name(id, BOARD_ID_MAX, false)) {
            cfg_error(errs, none, "boards", "a board id must match ^[a-z0-9][a-z0-9_.-]{0,31}$");
            continue;
        }
        (void)board_from(de_backend_json_at(boards, i), id, &b, errs);
    }
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_leaderboards *lb = user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(lb->db, "DELETE FROM lb_board WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    const de_backend_json *boards = value ? de_backend_json_get(value, "boards") : NULL;
    for (u32 i = 0; i < de_backend_json_count(boards); ++i) {
        const de_str id = de_backend_json_key_at(boards, i);
        board b;
        (void)board_from(de_backend_json_at(boards, i), id, &b, NULL);
        const arg args[] = {AS(id),         AI(b.desc),        AI(b.reset),
                            AI(b.weekday),  AI(b.hour),        AI(b.per_content),
                            AI(b.keep_latest)};
        DE_TRY(tq(lb->db,
                  "INSERT INTO lb_board(tenant, board, order_desc, reset, weekday, hour,"
                  " per_content, keep_latest) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
                  t, args, 7, NULL, NULL));
    }
    return DE_OK;
}

static void section_remove(const char *tenant, void *user) {
    de_backend_leaderboards *lb = user;
    if (tq(lb->db, "DELETE FROM lb_board WHERE tenant = ?1", de_str_from_cstr(tenant), NULL, 0,
           NULL, NULL) != DE_OK)
        de_error_clear();
}

/* Loads board `id` of `tenant`; `*found` false when the tenant has no such board. */
static de_result board_load(de_backend_leaderboards *lb, de_str tenant, de_str id, board *b,
                            bool *found) {
    de_backend_stmt *st = NULL;
    const arg args[] = {AS(id)};
    DE_TRY(tstmt(lb->db,
                 "SELECT order_desc, reset, weekday, hour, per_content, keep_latest FROM lb_board"
                 " WHERE tenant = ?1 AND board = ?2",
                 tenant, args, 1, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        b->desc = de_backend_stmt_column_i64(st, 0) != 0;
        b->reset = (reset_kind)de_backend_stmt_column_i64(st, 1);
        b->weekday = de_backend_stmt_column_i64(st, 2);
        b->hour = de_backend_stmt_column_i64(st, 3);
        b->per_content = de_backend_stmt_column_i64(st, 4) != 0;
        b->keep_latest = de_backend_stmt_column_i64(st, 5) != 0;
    }
    de_backend_stmt_finalize(st);
    *found = row;
    return r;
}

/* ---------- Tenant data (DBE-R41) ---------- */

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_leaderboards *lb = user;
    static const table_dump tables[] = {
        {"boards",
         "SELECT board, order_desc, reset, weekday, hour, per_content, keep_latest FROM lb_board"
         " WHERE tenant = ?1 ORDER BY board",
         "board,order_desc,reset,weekday,hour,per_content,keep_latest", "tiiiiii"},
        {"scores",
         "SELECT board, content_item, period, account_id, score, at FROM lb_score"
         " WHERE tenant = ?1 ORDER BY board, content_item, period, rank_key, at, account_id",
         "board,content_item,period,account_id,score,at", "tiiiii"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(play_dump(lb->alloc, lb->tag, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM lb_score WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM lb_board WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* One player's scores (DBE-R43, DBE-R44). */
static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_leaderboards *lb = user;
    static const table_dump tables[] = {
        {"scores",
         "SELECT board, content_item, period, score, at FROM lb_score"
         " WHERE tenant = ?1 AND account_id = ?2 ORDER BY board, content_item, period, at",
         "board,content_item,period,score,at", "tiiii"},
    };
    return play_dump_account(lb->alloc, lb->tag, db, tenant, account, jw, tables, 1);
}

static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const arg args[] = {AI(account)};
    return tq(db, "DELETE FROM lb_score WHERE tenant = ?1 AND account_id = ?2",
              de_str_from_cstr(tenant), args, 1, NULL, NULL);
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    DE_TRY(tq(db,
              "UPDATE OR IGNORE lb_score SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              t, a, 2, NULL, NULL));
    return DE_OK;
}

/* ---------- Trusted API ---------- */

de_result de_backend_leaderboards_per_content(de_backend_leaderboards *lb, const char *tenant,
                                              const char *board_id, bool *per_content) {
    if (!lb || !tenant || !board_id || !per_content)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_leaderboards_per_content: bad argument");
    board b;
    bool found = false;
    DE_TRY(board_load(lb, de_str_from_cstr(tenant), de_str_from_cstr(board_id), &b, &found));
    if (!found)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_leaderboards_per_content: no board '%s'",
                       board_id);
    *per_content = b.per_content;
    return DE_OK;
}

de_result de_backend_leaderboards_submit(de_backend_leaderboards *lb, const char *tenant,
                                         const char *board_id, i64 content_item, i64 account_id,
                                         i64 score) {
    if (!lb || !tenant || !board_id || account_id <= 0 || score == INT64_MIN ||
        content_item < 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_leaderboards_submit: bad argument");
    const de_str t = de_str_from_cstr(tenant);
    const de_str id = de_str_from_cstr(board_id);
    board b;
    bool found = false;
    DE_TRY(board_load(lb, t, id, &b, &found));
    if (!found)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_leaderboards_submit: no board '%s'",
                       board_id);
    if (b.per_content != (content_item > 0))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_leaderboards_submit: content_item does not fit the board");
    const i64 now = now_s(lb);
    i64 start = 0, end = 0;
    period_of(&b, now, &start, &end);
    const arg args[] = {AS(id),         AI(content_item),         AI(start), AI(account_id),
                        AI(score),      AI(b.desc ? -score : score), AI(now)};
    if (b.keep_latest)
        return tq(lb->db,
                  "INSERT INTO lb_score(tenant, board, content_item, period, account_id, score,"
                  " rank_key, at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"
                  " ON CONFLICT(tenant, board, content_item, period, account_id) DO UPDATE SET"
                  " score = excluded.score, rank_key = excluded.rank_key, at = excluded.at",
                  t, args, 7, NULL, NULL);
    return tq(lb->db,
              "INSERT INTO lb_score(tenant, board, content_item, period, account_id, score,"
              " rank_key, at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"
              " ON CONFLICT(tenant, board, content_item, period, account_id) DO UPDATE SET"
              " score = excluded.score, rank_key = excluded.rank_key, at = excluded.at"
              " WHERE excluded.rank_key < lb_score.rank_key",
              t, args, 7, NULL, NULL);
}

de_result de_backend_leaderboards_period(de_backend_leaderboards *lb, const char *tenant,
                                         const char *board_id, i64 at, i64 *start, i64 *end) {
    if (!lb || !tenant || !board_id || !start || !end)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_leaderboards_period: bad argument");
    board b;
    bool found = false;
    DE_TRY(board_load(lb, de_str_from_cstr(tenant), de_str_from_cstr(board_id), &b, &found));
    if (!found)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_leaderboards_period: no board '%s'",
                       board_id);
    period_of(&b, at, start, end);
    return DE_OK;
}

/* ---------- Routes ---------- */

static void h_submit(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    (void)user;
    play_fail(resp, 403, "score_forbidden",
              "scores come from the session host or a server hook, not from clients");
}

typedef enum range_kind { RANGE_TOP = 0, RANGE_AROUND, RANGE_FRIENDS } range_kind;

/* Rows: account_id, score, at, rn, rank_key. `last` gets the keyset of the last entry written
 * (rank_key, at, account_id). */
static void write_entries(de_backend_jw *jw, de_backend_stmt *st, i64 limit, i64 last[3],
                          bool *more) {
    *more = false;
    last[0] = last[1] = last[2] = 0;
    i64 n = 0;
    de_backend_jw_key(jw, DE_STR("entries"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK || !row)
            break;
        if (n == limit) {
            *more = true;
            break;
        }
        ++n;
        last[0] = de_backend_stmt_column_i64(st, 4);
        last[1] = de_backend_stmt_column_i64(st, 2);
        last[2] = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("rank"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 3));
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("score"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_error_clear();
}

/* ",1,2,3," of the caller and the `accounts` query (at most FRIENDS_MAX ids). */
static bool friend_list(de_str q, i64 caller, char *out, size_t cap) {
    size_t len = (size_t)snprintf(out, cap, ",%lld,", (long long)caller);
    u32 count = 0;
    size_t i = 0;
    while (i < q.len) {
        size_t j = i;
        while (j < q.len && q.ptr[j] != ',')
            ++j;
        i64 id = 0;
        if (!play_parse_id((de_str){q.ptr + i, j - i}, &id) || ++count > FRIENDS_MAX)
            return false;
        const int w = snprintf(out + len, cap - len, "%lld,", (long long)id);
        if (w < 0 || (size_t)w >= cap - len)
            return false;
        len += (size_t)w;
        i = j + 1;
    }
    return true;
}

static void h_read(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_leaderboards *lb = user;
    const de_str tenant = de_backend_request_tenant(req);
    const i64 caller = play_caller(req);
    if (!caller || !tenant.len) {
        play_fail(resp, 401, "unauthenticated", "sign in first");
        return;
    }
    const de_str id = de_backend_request_param(req, "id");
    board b;
    bool found = false;
    if (!play_valid_name(id, BOARD_ID_MAX, false)) {
        play_fail(resp, 404, "board_not_found", "no such leaderboard");
        return;
    }
    if (board_load(lb, tenant, id, &b, &found) != DE_OK) {
        play_fail_db(lb->db, resp, false);
        return;
    }
    if (!found) {
        play_fail(resp, 404, "board_not_found", "no such leaderboard");
        return;
    }
    const de_str rs = de_backend_request_query(req, "range");
    range_kind range = RANGE_TOP;
    if (de_str_eq(rs, DE_STR("around")))
        range = RANGE_AROUND;
    else if (de_str_eq(rs, DE_STR("friends")))
        range = RANGE_FRIENDS;
    else if (rs.len && !de_str_eq(rs, DE_STR("top"))) {
        play_fail(resp, 422, "invalid_range", "range must be top, around or friends");
        return;
    }
    i64 limit = LIST_DEFAULT;
    const de_str ls = de_backend_request_query(req, "limit");
    if (ls.len && (!play_parse_id(ls, &limit) || limit > LIST_MAX)) {
        play_fail(resp, 422, "invalid_limit", "limit must be 1..100");
        return;
    }
    /* The cursor is a keyset ("c1.<rank_key>.<at>.<account_id>", DBE-R28.AC1): scores added
     * ahead of it do not repeat entries on the next page. A plain rank number still works. */
    i64 cursor = 0;
    i64 keyset[3] = {0, 0, 0};
    bool by_key = false;
    const de_str cs = de_backend_request_query(req, "cursor");
    if (cs.len && de__cursor_parse(cs, 3, keyset))
        by_key = true;
    else if (cs.len && (!play_parse_i64(cs, &cursor) || cursor < 0)) {
        play_fail(resp, 422, "invalid_cursor", "cursor is not one this board gave");
        return;
    }
    i64 content = 0;
    const de_str ct = de_backend_request_query(req, "content");
    if (b.per_content != (ct.len > 0) || (ct.len && !play_parse_id(ct, &content))) {
        play_fail(resp, 422, "invalid_content",
                  b.per_content ? "this board needs ?content=<item>"
                                : "this board is not per content item");
        return;
    }
    i64 start = 0, end = 0;
    period_of(&b, now_s(lb), &start, &end);
    const de_str ps = de_backend_request_query(req, "period");
    if (de_str_eq(ps, DE_STR("previous"))) {
        if (b.reset != RESET_NONE)
            period_of(&b, start - 1, &start, &end);
    } else if (ps.len && !de_str_eq(ps, DE_STR("current"))) {
        i64 want = 0;
        if (!play_parse_i64(ps, &want)) {
            play_fail(resp, 422, "invalid_period", "period must be current, previous or a start");
            return;
        }
        period_of(&b, want, &start, &end);
        if (start != want) {
            play_fail(resp, 422, "invalid_period", "period is not the start of a period");
            return;
        }
    }

    de_backend_db *db = lb->db;
    /* The caller's own rank. */
    i64 me_rank = 0, me_score = 0;
    {
        de_backend_stmt *st = NULL;
        const arg args[] = {AS(id), AI(content), AI(start), AI(caller)};
        bool row = false;
        if (tstmt(db,
                  "SELECT rn, score FROM (SELECT account_id, score, ROW_NUMBER() OVER"
                  " (ORDER BY rank_key, at, account_id) AS rn FROM lb_score WHERE tenant = ?1"
                  " AND board = ?2 AND content_item = ?3 AND period = ?4) WHERE account_id = ?5",
                  tenant, args, 4, &st) != DE_OK ||
            de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            play_fail_db(db, resp, false);
            return;
        }
        if (row) {
            me_rank = de_backend_stmt_column_i64(st, 0);
            me_score = de_backend_stmt_column_i64(st, 1);
        }
        de_backend_stmt_finalize(st);
    }
    if (range == RANGE_AROUND && !cs.len && me_rank > 0)
        cursor = me_rank - 1 - limit / 2 > 0 ? me_rank - 1 - limit / 2 : 0;

    de_backend_stmt *st = NULL;
    char friends[(FRIENDS_MAX + 1) * 21 + 2];
    friends[0] = '\0';
    if (range == RANGE_FRIENDS &&
        !friend_list(de_backend_request_query(req, "accounts"), caller, friends, sizeof friends)) {
        play_fail(resp, 422, "invalid_accounts", "accounts must be up to 100 account ids");
        return;
    }
    if (range == RANGE_AROUND && me_rank == 0)
        limit = 0; /* the caller has no score: no neighbours */
    const arg args[] = {AS(id),       AI(content),   AI(start),     AI(cursor),
                        AI(limit + 1), AC(friends),  AI(by_key),    AI(keyset[0]),
                        AI(keyset[1]), AI(keyset[2])};
    const de_result r =
        tstmt(db,
              "SELECT account_id, score, at, rn, rank_key FROM (SELECT account_id, score, at,"
              " rank_key, ROW_NUMBER() OVER (ORDER BY rank_key, at, account_id) AS rn"
              " FROM lb_score WHERE tenant = ?1 AND board = ?2 AND content_item = ?3"
              " AND period = ?4)"
              " WHERE ((?8 = 0 AND rn > ?5) OR (?8 = 1 AND (rank_key, at, account_id) >"
              " (?9, ?10, ?11)))"
              " AND (?7 = '' OR instr(?7, ',' || account_id || ',') > 0) ORDER BY rn LIMIT ?6",
              tenant, args, 10, &st);
    if (r != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("board"));
    de_backend_jw_string(jw, id);
    de_backend_jw_key(jw, DE_STR("period_start"));
    de_backend_jw_i64(jw, start);
    de_backend_jw_key(jw, DE_STR("period_end"));
    if (b.reset == RESET_NONE)
        de_backend_jw_null(jw);
    else
        de_backend_jw_i64(jw, end);
    i64 last[3];
    bool more = false;
    write_entries(jw, st, limit, last, &more);
    de_backend_stmt_finalize(st);
    de_backend_page_write_next(jw, more, last, 3);
    de_backend_jw_key(jw, DE_STR("me"));
    if (me_rank > 0) {
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("rank"));
        de_backend_jw_i64(jw, me_rank);
        de_backend_jw_key(jw, DE_STR("score"));
        de_backend_jw_i64(jw, me_score);
        de_backend_jw_object_end(jw);
    } else {
        de_backend_jw_null(jw);
    }
    de_backend_jw_object_end(jw);
}

/* ---------- Lifetime ---------- */

de_result de_backend_leaderboards_create(de_backend_server *srv,
                                         const de_backend_leaderboards_desc *desc,
                                         de_backend_leaderboards **out) {
    if (!srv || !desc || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_leaderboards_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_leaderboards *lb = (de_backend_leaderboards *)DE_ALLOC(
        alloc, sizeof *lb, DE_ALIGNOF(de_backend_leaderboards), tag);
    if (!lb)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_leaderboards_create: no memory");
    memset(lb, 0, sizeof *lb);
    lb->alloc = alloc;
    lb->tag = tag;
    lb->db = de_backend_server_db(srv);
    lb->tc = desc->tenancy;
    lb->clock = desc->clock;
    lb->clock_user = desc->clock_user;
    de_result r = de_backend_db_migrate(lb->db, "leaderboards", k_lb_migrations,
                                        (u32)(sizeof k_lb_migrations / sizeof k_lb_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"leaderboards", section_validate,
                                                    section_apply, section_remove, lb};
        r = de_backend_tenancy_add_section(lb->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "leaderboards",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = lb,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
        r = de_backend_tenancy_add_data(lb->tc, &data);
    }
    const play_route routes[] = {
        {DE_BACKEND_GET, "leaderboards/{id}", h_read, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "leaderboards/{id}/scores", h_submit, 0, DE_BACKEND_CLASS_API},
    };
    if (r == DE_OK)
        r = play_add_routes(srv, routes, (u32)(sizeof routes / sizeof routes[0]), lb);
    if (r != DE_OK) {
        DE_FREE(alloc, lb, sizeof *lb);
        return r;
    }
    *out = lb;
    return DE_OK;
}

void de_backend_leaderboards_destroy(de_backend_leaderboards *lb) {
    if (!lb)
        return;
    DE_FREE(lb->alloc, lb, sizeof *lb);
}
