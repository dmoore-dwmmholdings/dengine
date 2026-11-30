/* Fixture of check_backend_sql (must fail): SQL built from input. Not compiled. */
static void bad(de_backend_db *db, const char *name, char *buf) {
    snprintf(buf, 256, "SELECT * FROM account WHERE name = '%s'", name);
    de_backend_db_exec(db, buf);
}
