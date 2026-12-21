/* The prepared-statement cache of the backend SQLite layer (DENG-1427): hits, re-entrancy,
 * eviction, reset and cleared bindings on reuse, schema changes, rollback, tenant scope checks,
 * and close without leaks. The public statement API behaves as without the cache. */
#include <stdio.h>
#include <string.h>

#include <sqlite3.h>

#include <dengine/de_backend.h>

#include "backend/backend_internal.h"
#include "de_test.h"

/* Counts the wrapper's allocations, chained to the default heap. */
typedef struct counting {
    const de_allocator *base;
    i64 live_blocks;
    i64 live_bytes;
} counting;

static void *c_alloc(void *u, size_t size, size_t align, u32 tag) {
    counting *c = (counting *)u;
    void *p = DE_ALLOC(c->base, size, align, tag);
    if (p) {
        c->live_blocks++;
        c->live_bytes += (i64)size;
    }
    return p;
}

static void *c_realloc(void *u, void *ptr, size_t old_size, size_t new_size, size_t align,
                       u32 tag) {
    counting *c = (counting *)u;
    void *p = c->base->realloc(c->base->user, ptr, old_size, new_size, align, tag);
    if (p) {
        c->live_blocks += ptr ? 0 : 1;
        c->live_bytes += (i64)new_size - (i64)(ptr ? old_size : 0);
    }
    return p;
}

static void c_free(void *u, void *ptr, size_t size) {
    counting *c = (counting *)u;
    if (!ptr)
        return;
    c->live_blocks--;
    c->live_bytes -= (i64)size;
    DE_FREE(c->base, ptr, size);
}

static de_backend_db *open_db(const de_allocator *a) {
    de_backend_db *db = NULL;
    const de_backend_db_desc d = {.allocator = a};
    if (de_backend_db_open(&d, &db) != DE_OK)
        return NULL;
    return db;
}

static de__backend_db_cache_stats stats(de_backend_db *db) {
    de__backend_db_cache_stats s;
    de__backend_db_cache_stats_get(db, &s);
    return s;
}

static i64 select_i64(de_backend_db *db, const char *sql, i64 arg) {
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(db, sql, &st) != DE_OK)
        return -1;
    i64 v = -1;
    bool row = false;
    if (de_backend_stmt_bind_i64(st, 1, arg) == DE_OK && de_backend_stmt_step(st, &row) == DE_OK &&
        row)
        v = de_backend_stmt_column_is_null(st, 0) ? -2 : de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    return v;
}

TEST(backend_db_cache, hit_and_correct_result_after_reuse) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE t(k INTEGER PRIMARY KEY, v INTEGER) STRICT;"),
              DE_OK);
    const de__backend_db_cache_stats s0 = stats(db);
    de_backend_stmt *first = NULL;
    for (i64 k = 1; k <= 10; ++k) {
        de_backend_stmt *st = NULL;
        ASSERT_EQ(de_backend_db_prepare(db, "INSERT INTO t(k, v) VALUES(?1, ?2)", &st), DE_OK);
        if (k == 1)
            first = st;
        EXPECT_TRUE(st == first); /* the same statement every time */
        ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, k), DE_OK);
        ASSERT_EQ(de_backend_stmt_bind_i64(st, 2, k * 100), DE_OK);
        ASSERT_EQ(de_backend_stmt_step(st, NULL), DE_OK);
        de_backend_stmt_finalize(st);
    }
    const de__backend_db_cache_stats s1 = stats(db);
    EXPECT_EQ(s1.misses - s0.misses, 1u);
    EXPECT_EQ(s1.hits - s0.hits, 9u);
    EXPECT_EQ(s1.in_use, 0u);

    /* A statement left mid-iteration is reset on release: the next use starts from the top. */
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT v FROM t WHERE k >= ?1 ORDER BY k", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, 3), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    ASSERT_TRUE(row);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 300);
    de_backend_stmt_finalize(st);
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT v FROM t WHERE k >= ?1 ORDER BY k", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, 7), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    ASSERT_TRUE(row);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 700);
    de_backend_stmt_finalize(st);

    /* Bindings are cleared on release: an unbound parameter is NULL again. */
    EXPECT_EQ(select_i64(db, "SELECT ?1", 42), 42);
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT ?1", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    ASSERT_TRUE(row);
    EXPECT_TRUE(de_backend_stmt_column_is_null(st, 0));
    de_backend_stmt_finalize(st);

    /* A failed step does not poison the cached statement. */
    ASSERT_EQ(de_backend_db_prepare(db, "INSERT INTO t(k, v) VALUES(?1, ?2)", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, 1), DE_OK);
    EXPECT_EQ(de_backend_stmt_step(st, NULL), DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    de_backend_stmt_finalize(st);
    ASSERT_EQ(de_backend_db_prepare(db, "INSERT INTO t(k, v) VALUES(?1, ?2)", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, 11), DE_OK);
    EXPECT_EQ(de_backend_stmt_step(st, NULL), DE_OK);
    de_backend_stmt_finalize(st);
    EXPECT_EQ(select_i64(db, "SELECT count(*) FROM t WHERE k > ?1", 0), 11);
    EXPECT_EQ(select_i64(db, "SELECT v FROM t WHERE k = ?1", 11), -2); /* v was not bound */
    de_backend_db_close(db);
}

TEST(backend_db_cache, same_sql_twice_gets_two_statements) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    de_backend_stmt *a = NULL, *b = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT ?1 + 1", &a), DE_OK);
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT ?1 + 1", &b), DE_OK);
    EXPECT_TRUE(a != b);
    ASSERT_EQ(de_backend_stmt_bind_i64(a, 1, 1), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(b, 1, 10), DE_OK);
    bool ra = false, rb = false;
    ASSERT_EQ(de_backend_stmt_step(a, &ra), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(b, &rb), DE_OK);
    EXPECT_TRUE(ra && rb);
    EXPECT_EQ(de_backend_stmt_column_i64(a, 0), 2);
    EXPECT_EQ(de_backend_stmt_column_i64(b, 0), 11);
    EXPECT_EQ(stats(db).in_use, 2u);
    de_backend_stmt_finalize(a);
    de_backend_stmt_finalize(b);
    const de__backend_db_cache_stats s = stats(db);
    EXPECT_EQ(s.in_use, 0u);
    EXPECT_EQ(s.cached, 2u);
    EXPECT_EQ(select_i64(db, "SELECT ?1 + 1", 4), 5);
    EXPECT_EQ(stats(db).hits, s.hits + 1);
    de_backend_db_close(db);
}

TEST(backend_db_cache, bounded_with_lru_eviction) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    const u32 n = DE__BACKEND_STMT_CACHE_CAP + 5u;
    char sql[64];
    for (u32 i = 0; i < n; ++i) {
        (void)snprintf(sql, sizeof sql, "SELECT ?1 + %u", i);
        EXPECT_EQ(select_i64(db, sql, 1), (i64)i + 1);
    }
    de__backend_db_cache_stats s = stats(db);
    EXPECT_EQ(s.cached, DE__BACKEND_STMT_CACHE_CAP);
    EXPECT_EQ(s.evictions, 5u);
    EXPECT_EQ(s.misses, (u64)n);
    /* The newest is still cached; the oldest was evicted. */
    (void)snprintf(sql, sizeof sql, "SELECT ?1 + %u", n - 1u);
    EXPECT_EQ(select_i64(db, sql, 2), (i64)n + 1);
    EXPECT_EQ(stats(db).hits, s.hits + 1);
    s = stats(db);
    EXPECT_EQ(select_i64(db, "SELECT ?1 + 0", 2), 2);
    EXPECT_EQ(stats(db).misses, s.misses + 1);
    EXPECT_EQ(stats(db).cached, DE__BACKEND_STMT_CACHE_CAP);

    /* Every slot held: the next statement is not cached, and still works and finalizes. */
    de_backend_stmt *held[DE__BACKEND_STMT_CACHE_CAP];
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
        (void)snprintf(sql, sizeof sql, "SELECT %u", 1000u + i);
        ASSERT_EQ(de_backend_db_prepare(db, sql, &held[i]), DE_OK);
    }
    EXPECT_EQ(stats(db).in_use, DE__BACKEND_STMT_CACHE_CAP);
    EXPECT_EQ(select_i64(db, "SELECT ?1 * 3", 5), 15);
    EXPECT_EQ(stats(db).cached, DE__BACKEND_STMT_CACHE_CAP);
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i)
        de_backend_stmt_finalize(held[i]);
    EXPECT_EQ(stats(db).in_use, 0u);
    de_backend_db_close(db);
}

TEST(backend_db_cache, schema_change_reprepares) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE t(a INTEGER) STRICT;"
                                     "INSERT INTO t VALUES(1);"),
              DE_OK);
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT * FROM t", &st), DE_OK);
    EXPECT_EQ(sqlite3_column_count((sqlite3_stmt *)(void *)st), 1);
    de_backend_stmt_finalize(st);
    EXPECT_GE(stats(db).cached, 1u);

    /* DDL through exec drops the idle statements; the next prepare sees the new shape. */
    ASSERT_EQ(de_backend_db_exec(db, "ALTER TABLE t ADD COLUMN b INTEGER NOT NULL DEFAULT 7;"),
              DE_OK);
    EXPECT_EQ(stats(db).cached, 0u);
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT * FROM t", &st), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    ASSERT_TRUE(row);
    EXPECT_EQ(sqlite3_column_count((sqlite3_stmt *)(void *)st), 2);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 1), 7);
    de_backend_stmt_finalize(st);

    /* DDL through prepare drops them too. */
    EXPECT_GE(stats(db).cached, 1u);
    ASSERT_EQ(de_backend_db_prepare(db, "DROP TABLE t", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(st, NULL), DE_OK);
    de_backend_stmt_finalize(st);
    EXPECT_EQ(stats(db).cached, 0u);
    EXPECT_NE(de_backend_db_prepare(db, "SELECT * FROM t", &st), DE_OK); /* no such table */
    de_error_clear();

    /* A schema change from another connection: SQLite re-prepares the cached statement. */
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE u(a INTEGER) STRICT; INSERT INTO u VALUES(5);"),
              DE_OK);
    EXPECT_EQ(select_i64(db, "SELECT a FROM u WHERE ?1", 1), 5);
    ASSERT_EQ(sqlite3_exec(de__backend_db_handle(db), "ALTER TABLE u RENAME COLUMN a TO z", NULL,
                           NULL, NULL),
              SQLITE_OK);
    EXPECT_EQ(select_i64(db, "SELECT a FROM u WHERE ?1", 1), -1); /* column gone */
    de_error_clear();
    EXPECT_EQ(select_i64(db, "SELECT z FROM u WHERE ?1", 1), 5);
    de_backend_db_close(db);
}

TEST(backend_db_cache, rollback_with_cached_statements) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE t(k INTEGER PRIMARY KEY) STRICT;"), DE_OK);
    EXPECT_EQ(select_i64(db, "SELECT count(*) FROM t WHERE k > ?1", 0), 0);
    ASSERT_EQ(de_backend_db_begin(db), DE_OK);
    EXPECT_EQ(select_i64(db, "INSERT INTO t(k) VALUES(?1) RETURNING k", 3), 3);
    EXPECT_EQ(select_i64(db, "SELECT count(*) FROM t WHERE k > ?1", 0), 1);
    ASSERT_EQ(de_backend_db_rollback(db), DE_OK);
    EXPECT_EQ(select_i64(db, "SELECT count(*) FROM t WHERE k > ?1", 0), 0);
    EXPECT_EQ(select_i64(db, "INSERT INTO t(k) VALUES(?1) RETURNING k", 4), 4);
    EXPECT_EQ(select_i64(db, "SELECT count(*) FROM t WHERE k > ?1", 0), 1);
    EXPECT_GE(stats(db).hits, 3u);
    de_backend_db_close(db);
}

TEST(backend_db_cache, tenant_prepare_checks_still_apply) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE s(tenant TEXT NOT NULL, v INTEGER) STRICT;"
                                     "INSERT INTO s VALUES('alpha', 1), ('beta', 2);"),
              DE_OK);
    for (int i = 0; i < 3; ++i) {
        de_backend_stmt *st = NULL;
        ASSERT_EQ(de_backend_tenant_prepare(db, "SELECT v FROM s WHERE tenant = ?1",
                                            DE_STR("beta"), &st),
                  DE_OK);
        bool row = false;
        ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
        ASSERT_TRUE(row);
        EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 2);
        de_backend_stmt_finalize(st);
    }
    EXPECT_GE(stats(db).hits, 2u);
    de_backend_stmt *st = NULL;
    /* A bad tenant is refused even when the SQL is cached and known to be scoped. */
    EXPECT_EQ(de_backend_tenant_prepare(db, "SELECT v FROM s WHERE tenant = ?1", DE_STR(""), &st),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    /* Unscoped SQL is refused, cached or not. */
    EXPECT_EQ(select_i64(db, "SELECT v FROM s WHERE v = ?1", 1), 1);
    EXPECT_EQ(de_backend_tenant_prepare(db, "SELECT v FROM s WHERE v = ?1", DE_STR("alpha"), &st),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_db_close(db);
}

TEST(backend_db_cache, close_frees_everything) {
    counting c = {.base = de_heap_allocator()};
    const de_allocator a = {c_alloc, c_realloc, c_free, &c};
    const sqlite3_int64 sqlite_before = sqlite3_memory_used();
    de_backend_db *db = open_db(&a);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE t(k INTEGER PRIMARY KEY) STRICT;"), DE_OK);
    char sql[64];
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP + 3u; ++i) {
        (void)snprintf(sql, sizeof sql, "SELECT count(*) + %u FROM t WHERE k > ?1", i);
        EXPECT_EQ(select_i64(db, sql, 0), (i64)i);
    }
    /* Statements of this connection: exactly the cached ones. */
    int live = 0;
    for (sqlite3_stmt *s = sqlite3_next_stmt(de__backend_db_handle(db), NULL); s;
         s = sqlite3_next_stmt(de__backend_db_handle(db), s))
        live++;
    EXPECT_EQ((u32)live, stats(db).cached);
    /* One statement still held at close stays usable until the caller finalizes it. */
    de_backend_stmt *held = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT ?1 + 2", &held), DE_OK);
    de_backend_db_close(db);
    ASSERT_EQ(de_backend_stmt_bind_i64(held, 1, 1), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(held, &row), DE_OK);
    EXPECT_TRUE(row);
    EXPECT_EQ(de_backend_stmt_column_i64(held, 0), 3);
    de_backend_stmt_finalize(held); /* completes the lazy close */
    EXPECT_EQ(c.live_blocks, 0);
    EXPECT_EQ(c.live_bytes, 0);
    EXPECT_EQ(sqlite3_memory_used(), sqlite_before);
}

TEST(backend_db_cache, off_prepares_every_time) {
    de_backend_db *db = open_db(NULL);
    ASSERT_TRUE(db != NULL);
    EXPECT_EQ(select_i64(db, "SELECT ?1", 1), 1);
    EXPECT_EQ(stats(db).cached, 1u);
    de__backend_db_set_cache(db, false);
    EXPECT_EQ(stats(db).cached, 0u);
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(select_i64(db, "SELECT ?1", i), i);
    EXPECT_EQ(stats(db).cached, 0u);
    EXPECT_EQ(stats(db).hits, 0u);
    de_backend_db_close(db);
}
