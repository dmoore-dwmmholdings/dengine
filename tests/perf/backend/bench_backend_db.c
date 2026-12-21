/* bench_backend_db.c: cost of the backend SQLite layer per request, statement cache off vs on
 * (DENG-1427).
 *
 * One "request" runs the statements a typical tenant route runs: a tenant-scoped profile read, a
 * keyed read with a join, an insert, an update and a count. Each one is prepare, bind, step,
 * finalize through the public de_backend API, as the routes do. The database is a WAL file in a
 * temporary directory (POSIX) or in memory (Windows). Both modes run the same requests and must
 * read the same checksum.
 *
 *   bench_backend_db                     20000 requests per mode
 *   bench_backend_db --requests N
 *   bench_backend_db --quick             1000 requests per mode (CTest)
 *
 * Last line: `RESULT requests=... off_us=... on_us=... speedup=...` (microseconds per request).
 * Exit code 1 when a statement fails or the checksums differ; timings never fail. */
#include <dengine/de_backend.h>
#include <dengine/de_platform.h>

#include "backend/backend_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if ((x) != DE_OK) {                                                                        \
            fprintf(stderr, "bench_backend_db: %s failed at line %d\n", #x, __LINE__);            \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static i64 one_row(de_backend_stmt *st) {
    bool row = false;
    CHECK(de_backend_stmt_step(st, &row));
    const i64 v = row ? de_backend_stmt_column_i64(st, 0) : 0;
    de_backend_stmt_finalize(st);
    return v;
}

static i64 request(de_backend_db *db, u32 i) {
    const de_str tenant = DE_STR("bench");
    const i64 account = (i64)(i % 500u) + 1;
    de_backend_stmt *st = NULL;
    i64 sum = 0;
    CHECK(de_backend_tenant_prepare(db,
                                    "SELECT level FROM profile WHERE tenant = ?1 AND account = ?2",
                                    tenant, &st));
    CHECK(de_backend_stmt_bind_i64(st, 2, account));
    sum += one_row(st);
    CHECK(de_backend_db_prepare(db,
                                "SELECT count(*) FROM deck d JOIN profile p ON p.account = d.owner"
                                " WHERE d.owner = ?1 AND p.tenant = 'bench'",
                                &st));
    CHECK(de_backend_stmt_bind_i64(st, 1, account));
    sum += one_row(st);
    CHECK(de_backend_db_prepare(db, "INSERT INTO deck(owner, title) VALUES(?1, ?2)", &st));
    CHECK(de_backend_stmt_bind_i64(st, 1, account));
    CHECK(de_backend_stmt_bind_text(st, 2, DE_STR("starter deck")));
    (void)one_row(st);
    CHECK(de_backend_db_prepare(db, "UPDATE profile SET level = level + 1 WHERE account = ?1",
                                &st));
    CHECK(de_backend_stmt_bind_i64(st, 1, account));
    (void)one_row(st);
    CHECK(de_backend_db_prepare(db, "SELECT count(*) FROM deck WHERE owner = ?1", &st));
    CHECK(de_backend_stmt_bind_i64(st, 1, account));
    sum += one_row(st);
    return sum;
}

typedef struct run_result {
    double us_per_request;
    i64 checksum;
} run_result;

static run_result run(const char *path, bool cache, u32 requests) {
    if (path) {
        char p[1100];
        (void)remove(path);
        snprintf(p, sizeof p, "%s-wal", path);
        (void)remove(p);
        snprintf(p, sizeof p, "%s-shm", path);
        (void)remove(p);
    }
    de_backend_db *db = NULL;
    const de_backend_db_desc d = {.path = path};
    CHECK(de_backend_db_open(&d, &db));
    de__backend_db_set_cache(db, cache);
    CHECK(de_backend_db_exec(db,
                             "CREATE TABLE profile(account INTEGER PRIMARY KEY,"
                             " tenant TEXT NOT NULL, level INTEGER NOT NULL) STRICT;"
                             "CREATE TABLE deck(id INTEGER PRIMARY KEY, owner INTEGER NOT NULL,"
                             " title TEXT NOT NULL) STRICT;"
                             "CREATE INDEX deck_owner ON deck(owner);"
                             "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n"
                             " WHERE x < 500) INSERT INTO profile SELECT x, 'bench', 1 FROM n;"));
    run_result r = {0};
    const u64 t0 = de_time_now_ns();
    for (u32 i = 0; i < requests; ++i)
        r.checksum += request(db, i);
    const u64 t1 = de_time_now_ns();
    de__backend_db_cache_stats s;
    de__backend_db_cache_stats_get(db, &s);
    de_backend_db_close(db);
    r.us_per_request = (double)(t1 - t0) / 1000.0 / (double)requests;
    printf("cache=%s requests=%u us_per_request=%.2f hits=%llu misses=%llu\n", cache ? "on" : "off",
           requests, r.us_per_request, (unsigned long long)s.hits, (unsigned long long)s.misses);
    return r;
}

int main(int argc, char **argv) {
    u32 requests = 20000;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0)
            requests = 1000;
        else if (strcmp(argv[i], "--requests") == 0 && i + 1 < argc)
            requests = (u32)strtoul(argv[++i], NULL, 10);
    }
    if (!requests)
        requests = 1;
    char dir[1024] = {0};
    char path[1100] = {0};
    const char *db_path = NULL;
#if !defined(_WIN32)
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, sizeof dir, "%s/de_bench_db_%ld", tmp && tmp[0] ? tmp : "/tmp", (long)getpid());
    if (mkdir(dir, 0700) == 0) {
        snprintf(path, sizeof path, "%s/bench.db", dir);
        db_path = path;
    }
#endif
    (void)run(db_path, true, requests / 10u + 1u); /* warm-up */
    const run_result off = run(db_path, false, requests);
    const run_result on = run(db_path, true, requests);
    if (db_path) {
        char p[1200];
        (void)remove(path);
        snprintf(p, sizeof p, "%s-wal", path);
        (void)remove(p);
        snprintf(p, sizeof p, "%s-shm", path);
        (void)remove(p);
#if !defined(_WIN32)
        (void)rmdir(dir);
#endif
    }
    printf("RESULT requests=%u off_us=%.2f on_us=%.2f speedup=%.2fx\n", requests,
           off.us_per_request, on.us_per_request,
           on.us_per_request > 0 ? off.us_per_request / on.us_per_request : 0.0);
    if (off.checksum != on.checksum) {
        fprintf(stderr, "bench_backend_db: checksums differ (%lld vs %lld)\n",
                (long long)off.checksum, (long long)on.checksum);
        return 1;
    }
    return 0;
}
