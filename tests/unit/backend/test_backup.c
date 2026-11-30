/* de_backend backups and single-tenant restore (DENG-992, Disegno DBE-R38), restore objectives
 * (DENG-996, Disegno DBE-R47).
 *
 * DBE-R38.AC2 backup_under_write_load_is_consistent
 * DBE-R38.AC3 tenant_restore_holds_only_that_tenant
 * DBE-R47.AC2 restore_to_new_server_keeps_accounts_and_tenants_consistent
 * DBE-R47     restore_refuses_orphan_account_references, prune_and_status (RPO), config (interval)
 * also: config parsing, the encrypted stream (round trip, wrong key, cut, changed, extra bytes),
 * the retention policy, the fail-closed rule for unclassified tables, and the CLI (the key is
 * never printed). The file-system tests are POSIX-only; Windows builds the pure ones. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>
#include <sqlite3.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#include <dengine/de_platform.h>

#define T0 1700000100 /* 2023-11-14T22:15:00Z */

static const u8 k_key[32] = {7, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3,
                             2, 3, 8, 4, 6, 2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5};
static const char k_key_hex[] =
    "0701040105090206050305080907090302030804060206040303080302070905";

/* ---------- config ---------- */

TEST(backend_backup, config_parses_defaults_and_values) {
    de_backend_backup_config c;
    const char *a = "[backup]\ndatabase = \"/srv/de/backend.db\"\nwork_dir = \"/srv/de/bk\"\n"
                    "destinations = [\"/mnt/disk2/de\", \"/mnt/offsite/de\"]\n";
    ASSERT_EQ(de_backend_backup_config_parse(a, strlen(a), "a.toml", &c), DE_OK);
    EXPECT_STREQ(c.database, "/srv/de/backend.db");
    EXPECT_EQ(c.destination_count, 2u);
    EXPECT_STREQ(c.destinations[1], "/mnt/offsite/de");
    EXPECT_STREQ(c.prefix, "de_backend");
    EXPECT_EQ(c.interval_minutes, 55u); /* a 5-minute tick keeps the 1 h RPO (DBE-R47) */
    EXPECT_EQ(c.keep_all_hours, 48u);
    EXPECT_EQ(c.retention_days, 30u);
    const char *b = "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\n"
                    "prefix = \"game-1\"\ninterval_minutes = 15\nkeep_all_hours = 24\n"
                    "retention_days = 7\n";
    ASSERT_EQ(de_backend_backup_config_parse(b, strlen(b), NULL, &c), DE_OK);
    EXPECT_STREQ(c.prefix, "game-1");
    EXPECT_EQ(c.interval_minutes, 15u);
    EXPECT_EQ(c.keep_all_hours, 24u);
    EXPECT_EQ(c.retention_days, 7u);
}

TEST(backend_backup, config_refuses_bad_values) {
    static const char *const bad[] = {
        "[backup]\nwork_dir = \"w\"\ndestinations = [\"x\"]\n",             /* no database */
        "[backup]\ndatabase = \"d\"\ndestinations = [\"x\"]\n",              /* no work_dir */
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\n",                    /* no destination */
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = []\n",
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"a\",\"b\",\"c\",\"d\","
        "\"e\"]\n",
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\nprefix = \"A b\"\n",
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\n"
        "interval_minutes = 1\n",
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\n"
        "interval_minutes = 61\n", /* would miss the 1 h RPO (DBE-R47) */
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\n"
        "retention_days = 1\nkeep_all_hours = 48\n",
        "[backup]\ndatabase = \"d\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\nkey = \"secret\"\n",
        "[backup]\ndatabase = 3\nwork_dir = \"w\"\ndestinations = [\"x\"]\n",
        "[backup]\ndatabase = \"\"\nwork_dir = \"w\"\ndestinations = [\"x\"]\n",
        "backup = 1\n",
        "[backup\n",
    };
    de_backend_backup_config c;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        EXPECT_EQ(de_backend_backup_config_parse(bad[i], strlen(bad[i]), "bad.toml", &c),
                  DE_ERR_PARSE);
        EXPECT_EQ(c.destination_count, 0u);
        de_error_clear();
    }
    EXPECT_EQ(de_backend_backup_config_parse("x = 1\n", 6, NULL, &c), DE_ERR_NOT_FOUND);
    de_error_clear();
}

TEST(backend_backup, key_parse) {
    u8 key[32];
    ASSERT_EQ(de_backend_backup_key_parse(de_str_from_cstr(k_key_hex), key), DE_OK);
    EXPECT_MEMEQ(key, k_key, 32);
    char nl[80];
    snprintf(nl, sizeof nl, "%s\n", k_key_hex);
    ASSERT_EQ(de_backend_backup_key_parse(de_str_from_cstr(nl), key), DE_OK);
    EXPECT_EQ(de_backend_backup_key_parse(de_str_from_cstr("abcd"), key), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    char bad[80];
    memcpy(bad, k_key_hex, sizeof k_key_hex);
    bad[10] = 'g';
    EXPECT_EQ(de_backend_backup_key_parse(de_str_from_cstr(bad), key), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(strstr(de_error_last()->message, "0701") == NULL);
    de_error_clear();
}

/* ---------- encrypted stream ---------- */

typedef struct mem {
    u8 *p;
    size_t len, cap, pos;
} mem;

static size_t mem_rd(void *user, u8 *buf, size_t cap) {
    mem *m = (mem *)user;
    size_t n = m->len - m->pos;
    if (n > cap)
        n = cap;
    if (n > 7000)
        n = 7000; /* short reads on purpose */
    memcpy(buf, m->p + m->pos, n);
    m->pos += n;
    return n;
}

static bool mem_wr(void *user, const u8 *buf, size_t len) {
    mem *m = (mem *)user;
    if (m->len + len > m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 4096;
        while (cap < m->len + len)
            cap *= 2;
        u8 *p = (u8 *)realloc(m->p, cap);
        if (!p)
            return false;
        m->p = p;
        m->cap = cap;
    }
    memcpy(m->p + m->len, buf, len);
    m->len += len;
    return true;
}

static de_result decrypt_mem(const u8 key[32], const mem *in, mem *out) {
    mem src = *in;
    src.pos = 0;
    out->len = 0;
    return de__backup_decrypt(key, mem_rd, &src, mem_wr, out, NULL);
}

TEST(backend_backup, stream_round_trip_sizes) {
    static const size_t sizes[] = {0, 1, 65535, 65536, 65537, 200000};
    const u8 nonce[24] = {1, 2, 3};
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; ++s) {
        mem plain = {0}, enc = {0}, back = {0};
        for (size_t i = 0; i < sizes[s]; ++i) {
            const u8 b = (u8)(i * 31 + 7);
            ASSERT_TRUE(mem_wr(&plain, &b, 1));
        }
        ASSERT_EQ(de__backup_encrypt(k_key, nonce, mem_rd, &plain, mem_wr, &enc), DE_OK);
        u64 n = 99;
        mem src = enc;
        src.pos = 0;
        ASSERT_EQ(de__backup_decrypt(k_key, mem_rd, &src, mem_wr, &back, &n), DE_OK);
        EXPECT_EQ(n, (u64)sizes[s]);
        ASSERT_EQ(back.len, sizes[s]);
        if (sizes[s])
            EXPECT_MEMEQ(back.p, plain.p, sizes[s]);
        EXPECT_TRUE(enc.len > sizes[s]);
        free(plain.p);
        free(enc.p);
        free(back.p);
    }
}

TEST(backend_backup, stream_refuses_wrong_key_cut_change_and_extra) {
    const u8 nonce[24] = {9};
    mem plain = {0}, enc = {0}, back = {0};
    for (u32 i = 0; i < 150000; ++i) {
        const u8 b = (u8)(i ^ (i >> 8));
        ASSERT_TRUE(mem_wr(&plain, &b, 1));
    }
    ASSERT_EQ(de__backup_encrypt(k_key, nonce, mem_rd, &plain, mem_wr, &enc), DE_OK);
    u8 other[32];
    memcpy(other, k_key, 32);
    other[31] ^= 1;
    EXPECT_EQ(decrypt_mem(other, &enc, &back), DE_ERR_PARSE);
    de_error_clear();
    /* Cut at a record boundary: the first record alone is not a whole backup. */
    mem cut = enc;
    cut.len = 36 + 5 + 65536 + 16;
    EXPECT_EQ(decrypt_mem(k_key, &cut, &back), DE_ERR_PARSE);
    de_error_clear();
    cut.len = enc.len - 1;
    EXPECT_EQ(decrypt_mem(k_key, &cut, &back), DE_ERR_PARSE);
    de_error_clear();
    const size_t at[] = {3, 12, 40, 36 + 4, 70000, enc.len - 1};
    for (size_t i = 0; i < sizeof at / sizeof at[0]; ++i) {
        enc.p[at[i]] ^= 0x20;
        EXPECT_NE(decrypt_mem(k_key, &enc, &back), DE_OK);
        de_error_clear();
        enc.p[at[i]] ^= 0x20;
    }
    const u8 extra = 0;
    ASSERT_TRUE(mem_wr(&enc, &extra, 1));
    EXPECT_EQ(decrypt_mem(k_key, &enc, &back), DE_ERR_PARSE);
    de_error_clear();
    enc.len--;
    ASSERT_EQ(decrypt_mem(k_key, &enc, &back), DE_OK);
    EXPECT_EQ(back.len, plain.len);
    free(plain.p);
    free(enc.p);
    free(back.p);
}

/* ---------- retention ---------- */

TEST(backend_backup, retention_policy) {
    const i64 now = T0;
    EXPECT_TRUE(de__backup_keep(now - 3600, now, 48, 30, false));
    EXPECT_TRUE(de__backup_keep(now - 47 * 3600, now, 48, 30, false));
    EXPECT_FALSE(de__backup_keep(now - 49 * 3600, now, 48, 30, false));
    EXPECT_TRUE(de__backup_keep(now - 49 * 3600, now, 48, 30, true));
    EXPECT_TRUE(de__backup_keep(now - 29 * 86400, now, 48, 30, true));
    EXPECT_FALSE(de__backup_keep(now - 30 * 86400, now, 48, 30, true));
    EXPECT_FALSE(de__backup_keep(now - 31 * 86400, now, 48, 30, true));
}

#if !defined(_WIN32)

/* ---------- files ---------- */

static void tmp_dir(char *out, size_t cap, const char *name) {
    const char *dir = getenv("TMPDIR");
    snprintf(out, cap, "%s/de_bk_%ld_%s", dir && dir[0] ? dir : "/tmp", (long)getpid(), name);
    (void)mkdir(out, 0700);
}

/* Removes the files in `dir` (no subdirectories are made by these tests) and the directory. */
static void rm_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        for (struct dirent *e = readdir(d); e; e = readdir(d)) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char p[1024];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            (void)remove(p);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

static u32 count_files(const char *dir, const char *suffix) {
    u32 n = 0;
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    for (struct dirent *e = readdir(d); e; e = readdir(d)) {
        const size_t l = strlen(e->d_name), s = strlen(suffix);
        if (e->d_name[0] == '.')
            continue;
        if (l > s && strcmp(e->d_name + l - s, suffix) == 0)
            n++;
    }
    closedir(d);
    return n;
}

typedef struct bk_env {
    char root[512], work[600], d1[600], d2[600], db[600];
    de_backend_backup_config cfg;
} bk_env;

static void bk_open(bk_env *b, const char *name) {
    memset(b, 0, sizeof *b);
    tmp_dir(b->root, sizeof b->root, name);
    snprintf(b->work, sizeof b->work, "%s/work", b->root);
    snprintf(b->d1, sizeof b->d1, "%s/disk2", b->root);
    snprintf(b->d2, sizeof b->d2, "%s/offsite", b->root);
    snprintf(b->db, sizeof b->db, "%s/live.db", b->root);
    (void)mkdir(b->work, 0700);
    (void)mkdir(b->d1, 0700);
    (void)mkdir(b->d2, 0700);
    char toml[4096];
    snprintf(toml, sizeof toml,
             "[backup]\ndatabase = \"%s\"\nwork_dir = \"%s\"\ndestinations = [\"%s\", \"%s\"]\n",
             b->db, b->work, b->d1, b->d2);
    ASSERT_EQ(de_backend_backup_config_parse(toml, strlen(toml), "test", &b->cfg), DE_OK);
}

static void bk_close(bk_env *b) {
    rm_dir(b->work);
    rm_dir(b->d1);
    rm_dir(b->d2);
    rm_dir(b->root);
}

static sqlite3 *db_open(const char *path) {
    sqlite3 *h = NULL;
    ASSERT_EQ(sqlite3_open_v2(path, &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL),
              SQLITE_OK);
    sqlite3_busy_timeout(h, 10000);
    return h;
}

static i64 q_i64(sqlite3 *h, const char *sql) {
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(h, sql, -1, &st, NULL), SQLITE_OK);
    const i64 v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
    sqlite3_finalize(st);
    return v;
}

static void exec_ok(sqlite3 *h, const char *sql) {
    char *msg = NULL;
    const int rc = sqlite3_exec(h, sql, NULL, NULL, &msg);
    if (rc != SQLITE_OK)
        fprintf(stderr, "sql failed: %s\n", msg ? msg : "?");
    sqlite3_free(msg);
    ASSERT_EQ(rc, SQLITE_OK);
}

/* ---------- DBE-R38.AC2: a backup under write load is consistent ---------- */

typedef struct writer {
    const char *path;
    i64 written;
    int failed;
} writer;

/* Each transaction adds one row to both tables; the writer stops when `stop` has a row. */
static i32 writer_main(void *user) {
    writer *w = (writer *)user;
    sqlite3 *h = NULL;
    if (sqlite3_open_v2(w->path, &h, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        w->failed = 1;
        sqlite3_close(h);
        return 1;
    }
    sqlite3_busy_timeout(h, 10000);
    sqlite3_stmt *a = NULL, *b = NULL, *stop = NULL;
    sqlite3_prepare_v2(h, "INSERT INTO a(v, pad) VALUES(?1, randomblob(700))", -1, &a, NULL);
    sqlite3_prepare_v2(h, "INSERT INTO b(v) VALUES(?1)", -1, &b, NULL);
    sqlite3_prepare_v2(h, "SELECT count(*) FROM stop", -1, &stop, NULL);
    for (i64 i = 1; i <= 1000000; ++i) {
        if (sqlite3_exec(h, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            w->failed = 2;
            break;
        }
        sqlite3_bind_int64(a, 1, i);
        sqlite3_bind_int64(b, 1, i);
        const bool ok = sqlite3_step(a) == SQLITE_DONE && sqlite3_step(b) == SQLITE_DONE;
        sqlite3_reset(a);
        sqlite3_reset(b);
        if (!ok || sqlite3_exec(h, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
            w->failed = 3;
            break;
        }
        w->written = i;
        const bool done = sqlite3_step(stop) == SQLITE_ROW && sqlite3_column_int(stop, 0) > 0;
        sqlite3_reset(stop);
        if (done)
            break;
    }
    sqlite3_finalize(a);
    sqlite3_finalize(b);
    sqlite3_finalize(stop);
    sqlite3_close(h);
    return 0;
}

TEST(backend_backup, backup_under_write_load_is_consistent) {
    bk_env b;
    bk_open(&b, "load");
    sqlite3 *h = db_open(b.db);
    exec_ok(h, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
               "CREATE TABLE a(v INTEGER PRIMARY KEY, pad BLOB);"
               "CREATE TABLE b(v INTEGER PRIMARY KEY); CREATE TABLE stop(x)");
    writer w = {b.db, 0, 0};
    de_thread *t = NULL;
    ASSERT_EQ(de_thread_create(writer_main, &w, "bk-writer", DE_THREAD_NORMAL, 0, &t), DE_OK);
    /* Let the writer get going, then back up while it writes. */
    for (int i = 0; i < 2000 && q_i64(h, "SELECT count(*) FROM b") < 300; ++i)
        de_sleep_ns(2000000);
    de_backend_backup_result res;
    const de_result r = de_backend_backup_run(&b.cfg, k_key, T0, &res);
    exec_ok(h, "INSERT INTO stop VALUES(1)");
    de_thread_join(t);
    ASSERT_EQ(r, DE_OK);
    EXPECT_EQ(w.failed, 0);
    EXPECT_EQ(res.copies, 2u);
    EXPECT_STREQ(res.name, "de_backend-20231114T221500Z.debk");
    EXPECT_EQ(count_files(b.work, ""), 0u); /* the plain copy is gone */
    char from[1024], to[1024];
    for (u32 d = 0; d < 2; ++d) {
        snprintf(from, sizeof from, "%s/%s", d ? b.d2 : b.d1, res.name);
        snprintf(to, sizeof to, "%s/restored%u.db", b.root, (unsigned)d);
        ASSERT_EQ(de_backend_backup_restore(k_key, from, to), DE_OK);
        ASSERT_EQ(de_backend_backup_integrity_check(to), DE_OK);
        sqlite3 *rh = db_open(to);
        const i64 na = q_i64(rh, "SELECT count(*) FROM a");
        const i64 nb = q_i64(rh, "SELECT count(*) FROM b");
        EXPECT_GE(na, 300);
        EXPECT_EQ(na, nb); /* one commit's state: both tables agree */
        EXPECT_EQ(q_i64(rh, "SELECT max(v) FROM a"), na);
        EXPECT_LT(na, w.written); /* the writer kept going during and after the backup */
        sqlite3_close(rh);
        remove(to);
    }
    /* The backup is encrypted: no SQLite header in the file. */
    FILE *f = fopen(from, "rb");
    ASSERT_TRUE(f != NULL);
    char head[16] = {0};
    EXPECT_EQ(fread(head, 1, 16, f), (size_t)16);
    fclose(f);
    EXPECT_TRUE(memcmp(head, "DEBACKUP", 8) == 0);
    /* A restore never overwrites a database. */
    EXPECT_EQ(de_backend_backup_restore(k_key, from, b.db), DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    u8 other[32];
    memcpy(other, k_key, 32);
    other[0] ^= 1;
    snprintf(to, sizeof to, "%s/wrong.db", b.root);
    EXPECT_EQ(de_backend_backup_restore(other, from, to), DE_ERR_PARSE);
    de_error_clear();
    FILE *g = fopen(to, "rb");
    EXPECT_TRUE(g == NULL); /* nothing left behind */
    if (g)
        fclose(g);
    /* A second run at the same second refuses to overwrite. */
    EXPECT_NE(de_backend_backup_run(&b.cfg, k_key, T0, &res), DE_OK);
    de_error_clear();
    sqlite3_close(h);
    remove(b.db);
    snprintf(to, sizeof to, "%s-wal", b.db);
    remove(to);
    snprintf(to, sizeof to, "%s-shm", b.db);
    remove(to);
    bk_close(&b);
}

/* ---------- DBE-R38.AC3: one tenant restores to staging alone ---------- */

static i64 g_now;

static i64 fake_clock(void *user) {
    (void)user;
    return g_now;
}

static de_result no_fetch(const char *url, char *body, size_t cap, size_t *len, u16 *status,
                          void *user) {
    (void)url, (void)body, (void)cap, (void)len, (void)status, (void)user;
    return DE_FAIL(DE_ERR_NETWORK, "no network in this test");
}

static const u8 k_secret[32] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3,
                                2, 3, 8, 4, 6, 2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5};

typedef struct stack {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    de_backend_saves *sv;
    bt_resp r;
} stack;

static de_result apply_config(stack *s, const char *id) {
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
             "\"saves\":{\"max_bytes\":16,\"max_slots\":2}}",
             id);
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(s->tc, de_str_from_cstr(cfg), false, jw);
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static void stack_open(stack *s, const char *db_path) {
    memset(s, 0, sizeof *s);
    g_now = T0;
    de_backend_server_desc d = {0};
    d.db_path = db_path;
    ASSERT_EQ(de_backend_server_create(&d, &s->srv), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c)
        for (u32 k = 0; k < DE_BACKEND_RATE_SCOPE_COUNT_; ++k) {
            rd.defaults.rules[c][k].per_minute = 100000;
            rd.defaults.rules[c][k].burst = 100000;
        }
    ASSERT_EQ(de_backend_ratelimit_create(s->srv, &rd, &s->rl), DE_OK);
    const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    ad.clock = fake_clock;
    ad.fetch = no_fetch;
    ASSERT_EQ(de_backend_auth_create(s->srv, &ad, &s->auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = s->auth;
    td.ratelimit = s->rl;
    td.clock = fake_clock;
    ASSERT_EQ(de_backend_tenancy_create(s->srv, &td, &s->tc), DE_OK);
    de_backend_content_desc cd = {0};
    cd.auth = s->auth;
    cd.tenancy = s->tc;
    cd.clock = fake_clock;
    ASSERT_EQ(de_backend_content_create(s->srv, &cd, &s->ct), DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "bk.level";
    ASSERT_EQ(de_backend_content_register_type(s->ct, &level), DE_OK);
    de_backend_saves_desc svd = {0};
    svd.tenancy = s->tc;
    svd.clock = fake_clock;
    ASSERT_EQ(de_backend_saves_create(s->srv, &svd, &s->sv), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(s->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(s->srv), DE_OK);
}

static void stack_close(stack *s) {
    de_backend_saves_destroy(s->sv);
    de_backend_content_destroy(s->ct);
    de_backend_tenancy_destroy(s->tc);
    de_backend_auth_destroy(s->auth);
    de_backend_ratelimit_destroy(s->rl);
    de_backend_server_destroy(s->srv);
}

static i64 sign_in(stack *s, const char *tenant, u8 seed_byte, char access[512]) {
    u8 seed[32], sk[64], pk[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(sk, pk, seed);
    char path[96], ch[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(s->srv, "POST", path, NULL, "{}", &s->r));
    ASSERT_EQ(s->r.status, 200);
    at_str(s->r.body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96], body[512];
    de__b64url_encode(pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(body, sizeof body, "{\"public_key\":\"%s\",\"challenge\":\"%s\",\"signature\":\"%s\"}",
             pk64, ch, sig64);
    snprintf(path, sizeof path, "/v1/%s/auth/device", tenant);
    ASSERT_TRUE(at_request(s->srv, "POST", path, NULL, body, &s->r));
    ASSERT_EQ(s->r.status, 200);
    at_str(s->r.body, "access_token", access, 512);
    return at_int(s->r.body, "account_id");
}

static int treq(stack *s, const char *tenant, const char *token, const char *method,
                const char *path, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/%s/%s", tenant, path);
    ASSERT_TRUE(at_request(s->srv, method, full, token, json, &s->r));
    return s->r.status;
}

/* A save and a content item with one version (its data is a blob) named `title`. */
static void make_data(stack *s, const char *tenant, const char *token, const char *title) {
    char body[160], path[64];
    snprintf(body, sizeof body, "{\"schema\":\"%s.save\",\"base_version\":0,\"data\":\"YWFh\"}",
             title);
    ASSERT_EQ(treq(s, tenant, token, "PUT", "saves/main", body), 200);
    snprintf(body, sizeof body, "{\"type\":\"bk.level\",\"title\":\"%s\"}", title);
    ASSERT_EQ(treq(s, tenant, token, "POST", "items", body), 201);
    const i64 id = at_int(s->r.body, "id");
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    ASSERT_EQ(treq(s, tenant, token, "POST", path, "{\"data\":\"YWFh\",\"changelog\":\"v1\"}"),
              201);
}

/* Rows in every table of `h` whose tenant column is not `tenant`. */
static i64 foreign_rows(sqlite3 *h, const char *tenant) {
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(h,
                                 "SELECT m.name FROM sqlite_master m, pragma_table_info(m.name) c "
                                 "WHERE m.type = 'table' AND c.name = 'tenant'",
                                 -1, &st, NULL),
              SQLITE_OK);
    i64 n = 0;
    u32 tables = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        char sql[256];
        snprintf(sql, sizeof sql, "SELECT count(*) FROM \"%s\" WHERE tenant IS NOT '%s'",
                 (const char *)sqlite3_column_text(st, 0), tenant);
        n += q_i64(h, sql);
        tables++;
    }
    sqlite3_finalize(st);
    EXPECT_GT(tables, 10u);
    return n;
}

static bool has_text(sqlite3 *h, const char *sql, const char *needle) {
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(h, sql, -1, &st, NULL), SQLITE_OK);
    bool found = false;
    while (!found && sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        found = t && strstr((const char *)t, needle) != NULL;
    }
    sqlite3_finalize(st);
    return found;
}

TEST(backend_backup, tenant_restore_holds_only_that_tenant) {
    bk_env b;
    bk_open(&b, "tenant");
    stack s;
    stack_open(&s, b.db);
    ASSERT_EQ(apply_config(&s, "alpha"), DE_OK);
    ASSERT_EQ(apply_config(&s, "beta"), DE_OK);
    ASSERT_EQ(apply_config(&s, "gamma"), DE_OK);
    char tok[4][512];
    const i64 both = sign_in(&s, "alpha", 51, tok[0]); /* plays alpha and beta */
    const i64 alpha_only = sign_in(&s, "alpha", 52, tok[1]);
    ASSERT_EQ(sign_in(&s, "beta", 51, tok[2]), both);
    const i64 beta_only = sign_in(&s, "beta", 53, tok[3]);
    make_data(&s, "alpha", tok[0], "zebra");
    make_data(&s, "alpha", tok[1], "okapi");
    make_data(&s, "beta", tok[2], "lemur");
    make_data(&s, "beta", tok[3], "tapir");
    de_backend_backup_result res;
    ASSERT_EQ(de_backend_backup_run(&b.cfg, k_key, T0, &res), DE_OK);
    stack_close(&s);

    char from[1024], full[1024], staging[1024];
    snprintf(from, sizeof from, "%s/%s", b.d2, res.name);
    snprintf(full, sizeof full, "%s/full.db", b.root);
    snprintf(staging, sizeof staging, "%s/staging-alpha.db", b.root);
    ASSERT_EQ(de_backend_backup_restore(k_key, from, full), DE_OK);
    sqlite3 *fh = db_open(full);
    EXPECT_GT(foreign_rows(fh, "alpha"), 0); /* the full backup holds beta too */
    EXPECT_TRUE(has_text(fh, "SELECT title FROM content_item", "lemur"));

    ASSERT_EQ(de_backend_backup_restore_tenant(k_key, from, "alpha", staging), DE_OK);
    sqlite3 *h = db_open(staging);
    EXPECT_EQ(foreign_rows(h, "alpha"), 0);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM de_tenant"), 1);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM de_tenant WHERE id = 'alpha'"), 1);
    EXPECT_TRUE(has_text(h, "SELECT title FROM content_item", "zebra"));
    EXPECT_TRUE(has_text(h, "SELECT title FROM content_item", "okapi"));
    EXPECT_FALSE(has_text(h, "SELECT title FROM content_item", "lemur"));
    EXPECT_FALSE(has_text(h, "SELECT title FROM content_item", "tapir"));
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM content_version"),
              q_i64(fh, "SELECT count(*) FROM content_version WHERE tenant = 'alpha'"));
    EXPECT_GT(q_i64(h, "SELECT count(*) FROM save_slot"), 0);
    /* Only the accounts that play alpha, with their credentials. */
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM account"), 2);
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT count(*) FROM account WHERE id IN (%lld, %lld)",
             (long long)both, (long long)alpha_only);
    EXPECT_EQ(q_i64(h, sql), 2);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM account_credential WHERE account_id = %lld",
             (long long)beta_only);
    EXPECT_EQ(q_i64(h, sql), 0);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM account_credential"), 2);
    /* Tokens and deployment-only records are not carried to staging. */
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM auth_refresh"), 0);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM auth_audit"), 0);
    /* The schema is whole: same tables, indexes and triggers as the backup. */
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM sqlite_master"),
              q_i64(fh, "SELECT count(*) FROM sqlite_master"));
    EXPECT_EQ(q_i64(h, "SELECT max(version) FROM de_schema"),
              q_i64(fh, "SELECT max(version) FROM de_schema"));
    sqlite3_close(h);
    sqlite3_close(fh);

    /* The restored database serves alpha: the server opens it and alpha's player is known. */
    stack st2;
    stack_open(&st2, staging);
    char tok2[512];
    EXPECT_EQ(sign_in(&st2, "alpha", 52, tok2), alpha_only);
    EXPECT_EQ(treq(&st2, "alpha", tok2, "GET", "saves/main", NULL), 200);
    stack_close(&st2);

    /* Unknown tenant, bad id, existing target. */
    char other[1024];
    snprintf(other, sizeof other, "%s/other.db", b.root);
    EXPECT_EQ(de_backend_backup_restore_tenant(k_key, from, "delta", other), DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(de_backend_backup_restore_tenant(k_key, from, "x'--", other),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_EQ(de_backend_backup_restore_tenant(k_key, from, "beta", staging),
              DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    FILE *g = fopen(other, "rb");
    EXPECT_TRUE(g == NULL);
    if (g)
        fclose(g);
    bk_close(&b);
}

TEST(backend_backup, tenant_restore_refuses_unclassified_tables) {
    bk_env b;
    bk_open(&b, "unclassified");
    sqlite3 *h = db_open(b.db);
    exec_ok(h, "CREATE TABLE de_tenant(id TEXT PRIMARY KEY, created_at INTEGER);"
               "INSERT INTO de_tenant VALUES('alpha', 1), ('beta', 2);"
               "CREATE TABLE score(tenant TEXT, v INTEGER);"
               "INSERT INTO score VALUES('alpha', 1), ('beta', 2);"
               "CREATE TABLE mystery(note TEXT); INSERT INTO mystery VALUES('beta secret')");
    sqlite3_close(h);
    de_backend_backup_result res;
    ASSERT_EQ(de_backend_backup_run(&b.cfg, k_key, T0, &res), DE_OK);
    char from[1024], to[1024];
    snprintf(from, sizeof from, "%s/%s", b.d1, res.name);
    snprintf(to, sizeof to, "%s/staging.db", b.root);
    EXPECT_EQ(de_backend_backup_restore_tenant(k_key, from, "alpha", to), DE_ERR_UNSUPPORTED);
    EXPECT_TRUE(strstr(de_error_last()->message, "mystery") != NULL);
    de_error_clear();
    FILE *g = fopen(to, "rb");
    EXPECT_TRUE(g == NULL);
    if (g)
        fclose(g);
    remove(b.db);
    bk_close(&b);
}

/* ---------- DBE-R47.AC2: a restore keeps the account store and the tenants consistent ---------- */

/* Account references in every table of `h` (account_id columns and content_item.owner) that name
 * no account. Written apart from the library's check so the test does not trust it. */
static i64 orphan_refs(sqlite3 *h, u32 *tables) {
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(h,
                                 "SELECT m.name FROM sqlite_master m, pragma_table_info(m.name) c "
                                 "WHERE m.type = 'table' AND c.name = 'account_id'",
                                 -1, &st, NULL),
              SQLITE_OK);
    i64 n = 0;
    *tables = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        char sql[256];
        snprintf(sql, sizeof sql,
                 "SELECT count(*) FROM \"%s\" WHERE account_id IS NOT NULL AND account_id NOT IN "
                 "(SELECT id FROM account)",
                 (const char *)sqlite3_column_text(st, 0));
        n += q_i64(h, sql);
        (*tables)++;
    }
    sqlite3_finalize(st);
    n += q_i64(h, "SELECT count(*) FROM content_item WHERE owner NOT IN (SELECT id FROM account)");
    return n;
}

TEST(backend_backup, restore_to_new_server_keeps_accounts_and_tenants_consistent) {
    bk_env b;
    bk_open(&b, "newserver");
    stack s;
    stack_open(&s, b.db);
    ASSERT_EQ(apply_config(&s, "alpha"), DE_OK);
    ASSERT_EQ(apply_config(&s, "beta"), DE_OK);
    char tok[3][512];
    const i64 both = sign_in(&s, "alpha", 61, tok[0]);
    const i64 alpha_only = sign_in(&s, "alpha", 62, tok[1]);
    ASSERT_EQ(sign_in(&s, "beta", 61, tok[2]), both);
    make_data(&s, "alpha", tok[0], "heron");
    make_data(&s, "alpha", tok[1], "egret");
    make_data(&s, "beta", tok[2], "crane");
    de_backend_backup_result res;
    ASSERT_EQ(de_backend_backup_run(&b.cfg, k_key, T0, &res), DE_OK);
    stack_close(&s);

    /* The new server has only the off-site copy: restore it into a fresh directory. */
    char newsrv[700], from[1024], to[1024];
    snprintf(newsrv, sizeof newsrv, "%s/newsrv", b.root);
    (void)mkdir(newsrv, 0700);
    snprintf(from, sizeof from, "%s/%s", b.d2, res.name);
    snprintf(to, sizeof to, "%s/backend.db", newsrv);
    ASSERT_EQ(de_backend_backup_restore(k_key, from, to), DE_OK);

    de_backend_backup_consistency c;
    ASSERT_EQ(de_backend_backup_consistency_check(to, &c), DE_OK);
    EXPECT_EQ(c.orphans, 0u);
    EXPECT_STREQ(c.first_orphan_table, "");
    EXPECT_GE(c.tables, 8u);    /* credentials, tenant links, roles, saves, items, ... */
    EXPECT_GE(c.references, 9u);
    sqlite3 *h = db_open(to);
    u32 tables = 0;
    EXPECT_EQ(orphan_refs(h, &tables), 0);
    EXPECT_EQ(tables + 1u, c.tables); /* + content_item.owner */
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM de_tenant"), 2);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM account"), 2);
    sqlite3_close(h);

    /* The new server serves both tenants with the same accounts and data. */
    stack s2;
    stack_open(&s2, to);
    char t2[512];
    EXPECT_EQ(sign_in(&s2, "beta", 61, t2), both);
    EXPECT_EQ(treq(&s2, "beta", t2, "GET", "saves/main", NULL), 200);
    EXPECT_EQ(sign_in(&s2, "alpha", 62, t2), alpha_only);
    EXPECT_EQ(treq(&s2, "alpha", t2, "GET", "saves/main", NULL), 200);
    stack_close(&s2);

    /* A single-tenant restore is consistent too. */
    snprintf(to, sizeof to, "%s/staging-beta.db", newsrv);
    ASSERT_EQ(de_backend_backup_restore_tenant(k_key, from, "beta", to), DE_OK);
    ASSERT_EQ(de_backend_backup_consistency_check(to, &c), DE_OK);
    EXPECT_EQ(c.orphans, 0u);
    h = db_open(to);
    EXPECT_EQ(orphan_refs(h, &tables), 0);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM account"), 1);
    sqlite3_close(h);
    rm_dir(newsrv);
    bk_close(&b);
}

TEST(backend_backup, restore_refuses_orphan_account_references) {
    bk_env b;
    bk_open(&b, "orphan");
    sqlite3 *h = db_open(b.db);
    exec_ok(h, "CREATE TABLE account(id INTEGER PRIMARY KEY, created_at INTEGER);"
               "INSERT INTO account VALUES(1, 1), (2, 1);"
               "CREATE TABLE save_slot(tenant TEXT, account_id INTEGER, v INTEGER);"
               "INSERT INTO save_slot VALUES('alpha', 1, 1), ('alpha', 2, 2), ('beta', 7, 3);"
               "CREATE TABLE content_item(id INTEGER PRIMARY KEY, tenant TEXT, owner INTEGER);"
               "INSERT INTO content_item VALUES(1, 'alpha', 2), (2, 'beta', 9)");
    sqlite3_close(h);
    de_backend_backup_consistency c;
    EXPECT_EQ(de_backend_backup_consistency_check(b.db, &c), DE_ERR_PARSE);
    EXPECT_EQ(c.orphans, 2u);
    EXPECT_EQ(c.references, 5u);
    EXPECT_STREQ(c.first_orphan_table, "save_slot");
    EXPECT_TRUE(strstr(de_error_last()->message, "save_slot") != NULL);
    de_error_clear();
    de_backend_backup_result res;
    ASSERT_EQ(de_backend_backup_run(&b.cfg, k_key, T0, &res), DE_OK);
    char from[1024], to[1024];
    snprintf(from, sizeof from, "%s/%s", b.d2, res.name);
    snprintf(to, sizeof to, "%s/restored.db", b.root);
    EXPECT_EQ(de_backend_backup_restore(k_key, from, to), DE_ERR_PARSE);
    de_error_clear();
    FILE *g = fopen(to, "rb");
    EXPECT_TRUE(g == NULL); /* an inconsistent restore leaves nothing behind */
    if (g)
        fclose(g);
    /* Account references without an account store are all orphans. */
    h = db_open(b.db);
    exec_ok(h, "DROP TABLE account; DROP TABLE content_item; DELETE FROM save_slot");
    exec_ok(h, "INSERT INTO save_slot VALUES('alpha', 1, 1)");
    sqlite3_close(h);
    EXPECT_EQ(de_backend_backup_consistency_check(b.db, &c), DE_ERR_PARSE);
    EXPECT_EQ(c.orphans, 1u);
    de_error_clear();
    /* No account references at all is consistent. */
    h = db_open(b.db);
    exec_ok(h, "DROP TABLE save_slot; CREATE TABLE score(tenant TEXT, v INTEGER)");
    sqlite3_close(h);
    EXPECT_EQ(de_backend_backup_consistency_check(b.db, &c), DE_OK);
    EXPECT_EQ(c.tables, 0u);
    EXPECT_EQ(de_backend_backup_consistency_check(NULL, &c), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    remove(b.db);
    bk_close(&b);
}

/* ---------- retention on disk, status ---------- */

static void touch(const char *dir, const char *name) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    ASSERT_TRUE(f != NULL);
    fclose(f);
}

static bool exists(const char *dir, const char *name) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

/* <prefix>-YYYYMMDDTHHMMSSZ.debk for a UTC time (civil-from-days, Howard Hinnant). */
static void backup_name(i64 t, char *out, size_t cap) {
    const i64 z0 = t / 86400 + 719468, sec = t % 86400;
    const i64 era = z0 / 146097, doe = z0 - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const i64 d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    const i64 y = yoe + era * 400 + (m <= 2);
    snprintf(out, cap, "de_backend-%04lld%02lld%02lldT%02lld%02lld%02lldZ.debk", (long long)y,
             (long long)m, (long long)d, (long long)(sec / 3600), (long long)(sec / 60 % 60),
             (long long)(sec % 60));
}

TEST(backend_backup, prune_and_status) {
    bk_env b;
    bk_open(&b, "prune");
    const i64 now = 1700000000 + 86400 * 40; /* 2023-12-24T22:13:20Z */
    /* Hourly backups for 40 days in disk2; off-site holds one backup. */
    for (i64 t = 1700000000 - 1700000000 % 3600; t <= now; t += 3600) {
        char name[96];
        backup_name(t, name, sizeof name);
        touch(b.d1, name);
    }
    touch(b.d1, "notes.txt");
    touch(b.d1, "other-20231201T000000Z.debk");
    touch(b.d2, "de_backend-20231224T220000Z.debk");
    de_backend_backup_status st;
    ASSERT_EQ(de_backend_backup_status_get(&b.cfg, now, &st), DE_OK);
    EXPECT_EQ(st.destination_count, 2u);
    EXPECT_TRUE(st.destinations[0].reachable);
    EXPECT_EQ(st.destinations[0].count, 961u);
    EXPECT_FALSE(st.due); /* newest is 13 minutes old in both */
    EXPECT_TRUE(st.rpo_met);
    EXPECT_EQ(st.rpo_age, 800);
    ASSERT_EQ(de_backend_backup_status_get(&b.cfg, now + 3600, &st), DE_OK);
    EXPECT_TRUE(st.due);
    EXPECT_FALSE(st.rpo_met); /* 73 minutes: outside the 1 h RPO */
    EXPECT_EQ(st.rpo_age, 4400);
    ASSERT_EQ(de_backend_backup_status_get(&b.cfg, now + 2800, &st), DE_OK);
    EXPECT_TRUE(st.due);      /* 60 min old: past the 55-minute interval */
    EXPECT_TRUE(st.rpo_met);  /* but still inside the RPO */
    u32 removed = 0;
    ASSERT_EQ(de_backend_backup_prune(&b.cfg, now, &removed), DE_OK);
    ASSERT_EQ(de_backend_backup_status_get(&b.cfg, now, &st), DE_OK);
    /* 48 hours all (48 or 49 files), then one per day for the rest of 30 days. */
    EXPECT_EQ(removed, 961u - st.destinations[0].count);
    EXPECT_GE(st.destinations[0].count, 48u + 27u);
    EXPECT_LE(st.destinations[0].count, 49u + 29u);
    EXPECT_TRUE(exists(b.d1, "de_backend-20231224T220000Z.debk"));
    EXPECT_TRUE(exists(b.d1, "de_backend-20231222T230000Z.debk"));  /* inside 48 h */
    EXPECT_FALSE(exists(b.d1, "de_backend-20231222T120000Z.debk")); /* not first of its day */
    EXPECT_TRUE(exists(b.d1, "de_backend-20231201T000000Z.debk"));  /* first of its day */
    EXPECT_FALSE(exists(b.d1, "de_backend-20231201T010000Z.debk"));
    EXPECT_FALSE(exists(b.d1, "de_backend-20231124T000000Z.debk")); /* older than 30 days */
    EXPECT_TRUE(exists(b.d1, "notes.txt"));
    EXPECT_TRUE(exists(b.d1, "other-20231201T000000Z.debk"));
    EXPECT_TRUE(exists(b.d2, "de_backend-20231224T220000Z.debk"));
    /* A missing destination is reported, not fatal, and makes a backup due. */
    rm_dir(b.d2);
    ASSERT_EQ(de_backend_backup_status_get(&b.cfg, now, &st), DE_OK);
    EXPECT_FALSE(st.destinations[1].reachable);
    EXPECT_TRUE(st.due);
    EXPECT_FALSE(st.rpo_met);
    EXPECT_EQ(st.rpo_age, -1);
    bk_close(&b);
}

/* ---------- CLI ---------- */

typedef struct cli_out {
    char text[16384];
    size_t len;
} cli_out;

static void cap(void *user, const char *s) {
    cli_out *o = (cli_out *)user;
    const size_t n = strlen(s);
    if (o->len + n + 1 < sizeof o->text) {
        memcpy(o->text + o->len, s, n + 1);
        o->len += n;
    }
}

static de_result rd_file(void *user, const char *path, char **data, size_t *len) {
    (void)user;
    FILE *f = fopen(path, "rb");
    if (!f)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no file");
    char *p = (char *)malloc(65536);
    *len = fread(p, 1, 65535, f);
    fclose(f);
    *data = p;
    return DE_OK;
}

static void free_file(void *user, char *data, size_t len) {
    (void)user, (void)len;
    free(data);
}

static int cli(cli_out *o, const char *key_hex, int argc, const char **argv) {
    de_backend_admin_io io = {0};
    io.read_file = rd_file;
    io.free_file = free_file;
    io.out = cap;
    io.err = cap;
    io.user = o;
    o->len = 0;
    o->text[0] = '\0';
    return de_backend_backup_cli(argc, argv, &io, key_hex, T0);
}

TEST(backend_backup, cli_runs_status_verify_and_restore) {
    bk_env b;
    bk_open(&b, "cli");
    sqlite3 *h = db_open(b.db);
    exec_ok(h, "CREATE TABLE de_tenant(id TEXT PRIMARY KEY, created_at INTEGER);"
               "INSERT INTO de_tenant VALUES('alpha', 1), ('beta', 2);"
               "CREATE TABLE score(tenant TEXT, v INTEGER);"
               "INSERT INTO score VALUES('alpha', 1), ('beta', 2)");
    sqlite3_close(h);
    char cfg[1024];
    snprintf(cfg, sizeof cfg, "%s/backup.toml", b.root);
    FILE *f = fopen(cfg, "wb");
    ASSERT_TRUE(f != NULL);
    fprintf(f, "[backup]\ndatabase = \"%s\"\nwork_dir = \"%s\"\ndestinations = [\"%s\", \"%s\"]\n",
            b.db, b.work, b.d1, b.d2);
    fclose(f);
    cli_out o;
    const char *status[] = {"backup", "status", "--config", cfg};
    EXPECT_EQ(cli(&o, NULL, 4, status), 3); /* status needs no key; no backup misses the RPO */
    EXPECT_TRUE(strstr(o.text, "due: yes") != NULL);
    EXPECT_TRUE(strstr(o.text, "rpo: missed") != NULL);
    const char *run[] = {"backup", "tick", "--config", cfg};
    EXPECT_EQ(cli(&o, NULL, 4, run), 1); /* no key */
    EXPECT_EQ(cli(&o, k_key_hex, 4, run), 0);
    EXPECT_TRUE(strstr(o.text, "2 of 2 destinations") != NULL);
    EXPECT_TRUE(strstr(o.text, k_key_hex) == NULL);
    EXPECT_EQ(cli(&o, k_key_hex, 4, run), 0);
    EXPECT_TRUE(strstr(o.text, "not due") != NULL);
    EXPECT_EQ(cli(&o, NULL, 4, status), 0);
    EXPECT_TRUE(strstr(o.text, "due: no") != NULL);
    EXPECT_TRUE(strstr(o.text, "rpo: met") != NULL);
    char from[1024], to[1024];
    snprintf(from, sizeof from, "%s/de_backend-20231114T221500Z.debk", b.d1);
    snprintf(to, sizeof to, "%s/beta.db", b.root);
    const char *verify[] = {"backup", "verify", "--from", from};
    EXPECT_EQ(cli(&o, k_key_hex, 4, verify), 0);
    EXPECT_TRUE(strstr(o.text, "ok") != NULL);
    EXPECT_TRUE(strstr(o.text, "account reference") != NULL);
    const char *one[] = {"backup", "restore-tenant", "--from", from, "--tenant", "beta", "--to", to};
    EXPECT_EQ(cli(&o, k_key_hex, 8, one), 0);
    h = db_open(to);
    EXPECT_EQ(q_i64(h, "SELECT count(*) FROM score"), 1);
    EXPECT_EQ(q_i64(h, "SELECT v FROM score"), 2);
    sqlite3_close(h);
    const char *wrong[] = {"backup", "restore", "--from", from, "--to", to};
    EXPECT_EQ(cli(&o, k_key_hex, 6, wrong), 1); /* target exists */
    const char *bad[] = {"backup", "explode"};
    EXPECT_EQ(cli(&o, k_key_hex, 2, bad), 2);
    EXPECT_TRUE(strstr(o.text, k_key_hex) == NULL);
    remove(b.db);
    bk_close(&b);
}

#endif /* !_WIN32 */
