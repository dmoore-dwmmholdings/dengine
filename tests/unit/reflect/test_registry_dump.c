/* test_registry_dump.c: the registry dump (DENG-875, docs/formats/registry_dump.md): a dump
 * loads into an empty registry with the same types, schema hashes and registry hash; the dump
 * is byte-stable; a wrong format, a newer version, an edited hash and bad TOML are refused. */
#include "de_test.h"
#include "test_types.h"

#include <stdio.h>
#include <string.h>

typedef struct dump_fx {
    de_type_registry *r;
    test_type_ids ids;
    de_mem_writer mw;
} dump_fx;

static void dump_fx_setup(dump_fx *f) {
    ASSERT_EQ(de_type_registry_create(NULL, &f->r), DE_OK);
    ASSERT_EQ(test_types_register(f->r, &f->ids), DE_OK);
    de_mem_writer_init(&f->mw, NULL);
    de_writer w = de_writer_from_mem(&f->mw);
    ASSERT_EQ(de_type_registry_dump(f->r, &w), DE_OK);
    ASSERT_GT(f->mw.size, 0u);
    /* A NUL after the text (not counted in size), so the tests can use strstr. */
    ASSERT_EQ(w.write(w.user, "", 1), DE_OK);
    f->mw.size -= 1u;
}

static void dump_fx_teardown(dump_fx *f) {
    de_mem_writer_free(&f->mw);
    de_type_registry_destroy(f->r);
}

/* Loads `text` into a new registry. The result; *out (when not NULL) gets the registry. */
static de_result load_text(const char *text, size_t len, de_registry_dump_info *info,
                           de_type_registry **out) {
    de_type_registry *r = NULL;
    if (de_type_registry_create(NULL, &r) != DE_OK)
        return DE_ERR_OUT_OF_MEMORY;
    de_error_clear();
    const de_result res = de_type_registry_load_dump(r, text, len, info);
    if (out != NULL)
        *out = r;
    else
        de_type_registry_destroy(r);
    return res;
}

/* A copy of the dump with the first `from` replaced by `to` (NUL-terminated, in `buf`). */
static size_t edit_dump(const dump_fx *f, const char *from, const char *to, char *buf, size_t cap) {
    const size_t n = f->mw.size;
    if (n + strlen(to) + 1 > cap)
        return 0;
    memcpy(buf, f->mw.data, n);
    buf[n] = 0;
    char *at = strstr(buf, from);
    if (at == NULL)
        return 0;
    const size_t fl = strlen(from), tl = strlen(to);
    memmove(at + tl, at + fl, n - (size_t)(at - buf) - fl + 1);
    memcpy(at, to, tl);
    return n - fl + tl;
}

TEST_F(regdump, round_trip_keeps_every_hash, dump_fx) {
    de_registry_dump_info info;
    memset(&info, 0, sizeof info);
    de_type_registry *back = NULL;
    ASSERT_EQ(load_text((const char *)f->mw.data, f->mw.size, &info, &back), DE_OK);
    EXPECT_EQ(info.format_version, DE_REGISTRY_DUMP_VERSION);
    EXPECT_EQ(info.type_count + info.enum_count, de_type_registry_count(f->r));
    EXPECT_EQ(info.registry_hash, de_type_registry_hash(f->r));
    EXPECT_EQ(de_type_registry_hash(back), de_type_registry_hash(f->r));
    EXPECT_EQ(de_type_registry_count(back), de_type_registry_count(f->r));
    for (u32 i = 0; i < de_type_registry_count(f->r); ++i) {
        const de_type_id id = de_type_registry_at(f->r, i);
        const de_type_desc *d = de_type_get(f->r, id);
        const de_enum_info *en = de_enum_get(f->r, id);
        const char *name = d != NULL ? d->name : en->name;
        const de_type_id other = de_type_find(back, name);
        ASSERT_NE(other.id, 0u);
        EXPECT_EQ(de_type_schema_hash(back, other), de_type_schema_hash(f->r, id));
        if (d != NULL) {
            const de_type_desc *o = de_type_get(back, other);
            EXPECT_EQ(o->size, d->size);
            EXPECT_EQ(o->field_count, d->field_count);
        }
    }
    /* Attributes that the schema hash leaves out come through too. */
    u32 n = 0;
    const de_field_info *fs = de_type_fields(back, de_type_find(back, "TAllKinds"), &n);
    ASSERT_TRUE(fs != NULL);
    bool saw_entity = false;
    for (u32 i = 0; i < n; ++i)
        saw_entity =
            saw_entity || (fs[i].kind == DE_FK_ENTITY && strcmp(fs[i].name, "entity") == 0);
    EXPECT_TRUE(saw_entity);

    /* The same registry gives the same bytes, also after a load. */
    de_mem_writer again;
    de_mem_writer_init(&again, NULL);
    de_writer w = de_writer_from_mem(&again);
    ASSERT_EQ(de_type_registry_dump(back, &w), DE_OK);
    ASSERT_EQ(again.size, f->mw.size);
    EXPECT_MEMEQ(again.data, f->mw.data, again.size);
    de_mem_writer_free(&again);
    de_type_registry_destroy(back);
}

TEST_F(regdump, header_and_order, dump_fx) {
    const char *text = (const char *)f->mw.data;
    char buf[64];
    EXPECT_TRUE(strstr(text, "format = \"dengine-registry\"\n") != NULL);
    (void)snprintf(buf, sizeof buf, "format_version = %u\n", (unsigned)DE_REGISTRY_DUMP_VERSION);
    EXPECT_TRUE(strstr(text, buf) != NULL);
    /* Dependency order: TItem before TInventory, TInventory before TEntityData. */
    const char *item = strstr(text, "name = \"TItem\"");
    const char *inv = strstr(text, "name = \"TInventory\"");
    const char *ent = strstr(text, "name = \"TEntityData\"");
    ASSERT_TRUE(item != NULL && inv != NULL && ent != NULL);
    EXPECT_TRUE(item < inv);
    EXPECT_TRUE(inv < ent);
    EXPECT_TRUE(strstr(text, "kind = \"entity\"") != NULL);
}

TEST(regdump, empty_registry) {
    de_type_registry *r = NULL;
    ASSERT_EQ(de_type_registry_create(NULL, &r), DE_OK);
    EXPECT_EQ(de_type_registry_count(r), 0u);
    EXPECT_EQ(de_type_registry_hash(r), 0u);
    de_mem_writer mw;
    de_mem_writer_init(&mw, NULL);
    de_writer w = de_writer_from_mem(&mw);
    ASSERT_EQ(de_type_registry_dump(r, &w), DE_OK);
    de_registry_dump_info info;
    EXPECT_EQ(load_text((const char *)mw.data, mw.size, &info, NULL), DE_OK);
    EXPECT_EQ(info.type_count, 0u);
    EXPECT_EQ(info.enum_count, 0u);
    de_mem_writer_free(&mw);
    de_type_registry_destroy(r);
}

TEST_F(regdump, other_format_is_unsupported, dump_fx) {
    static char buf[65536];
    size_t n = edit_dump(f, "\"dengine-registry\"", "\"something-else\"", buf, sizeof buf);
    ASSERT_GT(n, 0u);
    EXPECT_EQ(load_text(buf, n, NULL, NULL), DE_ERR_UNSUPPORTED);
    n = edit_dump(f, "format_version = 1\n", "format_version = 2\n", buf, sizeof buf);
    ASSERT_GT(n, 0u);
    EXPECT_EQ(load_text(buf, n, NULL, NULL), DE_ERR_UNSUPPORTED);
    const de_error *e = de_error_last();
    ASSERT_TRUE(e != NULL);
    EXPECT_TRUE(strstr(e->message, "regenerate") != NULL);
}

TEST_F(regdump, edited_registry_hash_is_a_mismatch, dump_fx) {
    static char buf[65536];
    size_t n = 0;
    /* Every type is fine, the whole is not. */
    char *rh = strstr((char *)f->mw.data, "registry_hash = \"0x");
    ASSERT_TRUE(rh != NULL);
    char want[40], swap[40];
    memcpy(want, rh, 36);
    want[36] = 0;
    memcpy(swap, want, sizeof swap);
    swap[34] = swap[34] == '0' ? '1' : '0'; /* the last hex digit */
    n = edit_dump(f, want, swap, buf, sizeof buf);
    ASSERT_GT(n, 0u);
    EXPECT_EQ(load_text(buf, n, NULL, NULL), DE_ERR_VERSION_MISMATCH);
}

TEST_F(regdump, edited_type_hash_is_a_mismatch, dump_fx) {
    static char buf[65536];
    const char *at = strstr((const char *)f->mw.data, "name = \"TVec\"\nhash = \"0x");
    ASSERT_TRUE(at != NULL);
    char want[64], swap[64];
    const size_t len = strlen("name = \"TVec\"\nhash = \"0x") + 16u;
    memcpy(want, at, len);
    want[len] = 0;
    memcpy(swap, want, len + 1u);
    swap[len - 1u] = swap[len - 1u] == '0' ? '1' : '0';
    const size_t n = edit_dump(f, want, swap, buf, sizeof buf);
    ASSERT_GT(n, 0u);
    EXPECT_EQ(load_text(buf, n, NULL, NULL), DE_ERR_VERSION_MISMATCH);
}

TEST(regdump, bad_toml_is_a_parse_error) {
    static const char bad[] = "format = \"dengine-registry\"\nformat_version = \n";
    EXPECT_EQ(load_text(bad, sizeof bad - 1u, NULL, NULL), DE_ERR_PARSE);
    static const char missing[] = "format = \"dengine-registry\"\nformat_version = 1\n";
    EXPECT_EQ(load_text(missing, sizeof missing - 1u, NULL, NULL), DE_ERR_PARSE);
}
