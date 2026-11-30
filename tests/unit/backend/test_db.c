/* SQLite storage and forward migrations of the backend (DBE-R1: SQLite with migrations;
 * DBE-R1.AC2: migrations apply forward from any earlier version). */
#include <string.h>

#include <dengine/de_backend.h>

#include "core/de_strbuf.h"
#include "de_test.h"

/* A sample component with four schema steps, including a table rebuild and data moves. */
static const de_backend_migration k_steps[] = {
    {1, "CREATE TABLE player(id INTEGER PRIMARY KEY, name TEXT NOT NULL) STRICT;"},
    {2, "ALTER TABLE player ADD COLUMN level INTEGER NOT NULL DEFAULT 1;"
        "CREATE INDEX player_name ON player(name);"},
    {3, "CREATE TABLE deck(id INTEGER PRIMARY KEY, owner INTEGER NOT NULL REFERENCES player(id),"
        " title TEXT NOT NULL) STRICT;"},
    {4, "CREATE TABLE player_new(id INTEGER PRIMARY KEY, name TEXT NOT NULL, level INTEGER NOT "
        "NULL DEFAULT 1, xp INTEGER NOT NULL DEFAULT 0) STRICT;"
        "INSERT INTO player_new(id, name, level) SELECT id, name, level FROM player;"
        "DROP INDEX player_name;"
        "ALTER TABLE player RENAME TO player_old;"
        "ALTER TABLE player_new RENAME TO player;"
        "DROP TABLE player_old;"
        "CREATE INDEX player_name ON player(name);"},
};
#define STEP_COUNT 4u

static de_backend_db *open_mem(void) {
    de_backend_db *db = NULL;
    const de_backend_db_desc d = {0};
    if (de_backend_db_open(&d, &db) != DE_OK)
        return NULL;
    return db;
}

/* The schema as text: every object of sqlite_schema, in name order. */
static void schema_text(de_backend_db *db, de_strbuf *out) {
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(db,
                              "SELECT type, name, tbl_name, coalesce(sql, '') FROM sqlite_schema "
                              "ORDER BY type, name",
                              &st) != DE_OK)
        return;
    bool row = false;
    while (de_backend_stmt_step(st, &row) == DE_OK && row) {
        for (u32 c = 0; c < 4; ++c) {
            (void)de_strbuf_append(out, de_backend_stmt_column_text(st, c));
            (void)de_strbuf_append_char(out, '|');
        }
        (void)de_strbuf_append_char(out, '\n');
    }
    de_backend_stmt_finalize(st);
}

TEST(backend_db, statements) {
    de_backend_db *db = open_mem();
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_exec(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB) STRICT;"), DE_OK);
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "INSERT INTO t(k, v) VALUES(?1, ?2)", &st), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_text(st, 1, DE_STR("a")), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_blob(st, 2, "\x00\x01", 2), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(st, NULL), DE_OK);
    EXPECT_EQ(de_backend_db_changes(db), 1);
    de_backend_stmt_reset(st);
    ASSERT_EQ(de_backend_stmt_bind_text(st, 1, DE_STR("a")), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_null(st, 2), DE_OK);
    EXPECT_EQ(de_backend_stmt_step(st, NULL), DE_ERR_ALREADY_EXISTS); /* primary key */
    de_error_clear();
    de_backend_stmt_finalize(st);
    EXPECT_NE(de_backend_db_prepare(db, "SELECT 1; SELECT 2", &st), DE_OK);
    de_error_clear();
    de_backend_db_close(db);
}

TEST(backend_db, migrates_forward_from_every_version) {
    /* The reference: a fresh database migrated in one go. */
    de_backend_db *ref = open_mem();
    ASSERT_TRUE(ref != NULL);
    ASSERT_EQ(de_backend_db_migrate(ref, "sample", k_steps, STEP_COUNT), DE_OK);
    de_strbuf want;
    de_strbuf_init(&want, de_heap_allocator());
    schema_text(ref, &want);
    ASSERT_GT(want.len, (size_t)0);
    de_backend_db_close(ref);

    for (u32 from = 0; from <= STEP_COUNT; ++from) {
        de_backend_db *db = open_mem();
        ASSERT_TRUE(db != NULL);
        if (from > 0) {
            ASSERT_EQ(de_backend_db_migrate(db, "sample", k_steps, from), DE_OK);
            ASSERT_EQ(de_backend_db_exec(db, "INSERT INTO player(id, name) VALUES(7, 'ann');"),
                      DE_OK);
        }
        u32 v = 99;
        ASSERT_EQ(de_backend_db_schema_version(db, "sample", &v), DE_OK);
        EXPECT_EQ(v, from);
        ASSERT_EQ(de_backend_db_migrate(db, "sample", k_steps, STEP_COUNT), DE_OK);
        ASSERT_EQ(de_backend_db_schema_version(db, "sample", &v), DE_OK);
        EXPECT_EQ(v, STEP_COUNT);
        de_strbuf got;
        de_strbuf_init(&got, de_heap_allocator());
        schema_text(db, &got);
        EXPECT_TRUE(de_str_eq(de_strbuf_view(&got), de_strbuf_view(&want)));
        if (from > 0) { /* the data survived */
            de_backend_stmt *st = NULL;
            ASSERT_EQ(de_backend_db_prepare(db, "SELECT name, xp FROM player WHERE id = 7", &st),
                      DE_OK);
            bool row = false;
            ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
            EXPECT_TRUE(row);
            EXPECT_TRUE(de_str_eq(de_backend_stmt_column_text(st, 0), DE_STR("ann")));
            de_backend_stmt_finalize(st);
        }
        /* Running it again is a no-op. */
        EXPECT_EQ(de_backend_db_migrate(db, "sample", k_steps, STEP_COUNT), DE_OK);
        de_strbuf_free(&got);
        de_backend_db_close(db);
    }
    de_strbuf_free(&want);
}

TEST(backend_db, refuses_newer_schema_and_bad_steps) {
    de_backend_db *db = open_mem();
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ(de_backend_db_migrate(db, "sample", k_steps, STEP_COUNT), DE_OK);
    EXPECT_EQ(de_backend_db_migrate(db, "sample", k_steps, 2), DE_ERR_VERSION_MISMATCH);
    de_error_clear();
    static const de_backend_migration gap[] = {{1, "SELECT 1;"}, {3, "SELECT 1;"}};
    EXPECT_EQ(de_backend_db_migrate(db, "other", gap, 2), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_db_close(db);
}

TEST(backend_db, failed_step_rolls_back) {
    de_backend_db *db = open_mem();
    ASSERT_TRUE(db != NULL);
    static const de_backend_migration bad[] = {
        {1, "CREATE TABLE a(x INTEGER) STRICT;"},
        {2, "CREATE TABLE b(x INTEGER) STRICT; CREATE TABLE a(y INTEGER);"}, /* fails */
    };
    EXPECT_NE(de_backend_db_migrate(db, "c", bad, 2), DE_OK);
    de_error_clear();
    u32 v = 0;
    ASSERT_EQ(de_backend_db_schema_version(db, "c", &v), DE_OK);
    EXPECT_EQ(v, 1u);
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(db, "SELECT count(*) FROM sqlite_schema WHERE name = 'b'", &st),
              DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 0);
    de_backend_stmt_finalize(st);
    de_backend_db_close(db);
}

TEST(backend_db, core_schema) {
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(NULL, &srv), DE_OK);
    u32 v = 0;
    ASSERT_EQ(de_backend_db_schema_version(de_backend_server_db(srv), "core", &v), DE_OK);
    EXPECT_GE(v, 1u);
    de_backend_server_destroy(srv);
}
