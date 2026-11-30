/* Smoke test for de_tp_sqlite: open an in-memory database, round-trip a row, and check the
 * compile options the backend relies on (FTS5 on, extension loading off). */
#include <string.h>

#include <sqlite3.h>

#include "de_test.h"

TEST(de_tp_smoke_sqlite, roundtrip) {
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(a INTEGER, b TEXT) STRICT;"
                               "INSERT INTO t VALUES(7, 'seven');",
                           NULL, NULL, NULL),
              SQLITE_OK);
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT a, b FROM t", -1, &st, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(st, 0), 7);
    EXPECT_STREQ((const char *)sqlite3_column_text(st, 1), "seven");
    EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
    sqlite3_finalize(st);
    sqlite3_close(db);
}

TEST(de_tp_smoke_sqlite, compile_options) {
    EXPECT_EQ(sqlite3_compileoption_used("ENABLE_FTS5"), 1);
    EXPECT_EQ(sqlite3_compileoption_used("OMIT_LOAD_EXTENSION"), 1);
    EXPECT_EQ(sqlite3_threadsafe(), 1);
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(db, "CREATE VIRTUAL TABLE f USING fts5(body);"
                               "INSERT INTO f VALUES('hello world');",
                           NULL, NULL, NULL),
              SQLITE_OK);
    sqlite3_close(db);
}
