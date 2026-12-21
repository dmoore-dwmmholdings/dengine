/* DENG-1398: the UI record hash table must not accumulate tombstones under entity churn. */
#include "ui_test_util.h"
#include <stdlib.h>

enum { CAP = 64, HASH_CAP = 128 };
typedef struct hash_fx {
    de_ui ui;
    de_ui_record records[CAP];
    u32 hash[HASH_CAP];
    u32 free_list[CAP], free_count;
    u64 key[CAP]; /* 0 = slot unused */
} hash_fx;
static void fx_init(hash_fx *f) {
    memset(f, 0, sizeof *f);
    f->ui.records = f->records;
    f->ui.hash = f->hash;
    f->ui.capacity = CAP;
    f->ui.hash_capacity = HASH_CAP;
    for (u32 i = 0; i < CAP; ++i)
        f->free_list[f->free_count++] = CAP - 1 - i;
}
static void fx_add(hash_fx *f, u64 bits) {
    u32 index = f->free_list[--f->free_count];
    f->records[index].entity.bits = bits;
    f->records[index].alive = true;
    f->key[index] = bits;
    de_ui__hash_insert(&f->ui, index);
}
static void fx_remove(hash_fx *f, u32 index) {
    de_ui__hash_remove(&f->ui, index);
    f->records[index].alive = false;
    f->key[index] = 0;
    f->free_list[f->free_count++] = index;
}
static u64 next_bits(u64 *state) {
    *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (*state >> 8) | 1u;
}
static void check_all(hash_fx *f) {
    u32 live = 0, used = 0;
    for (u32 i = 0; i < CAP; ++i)
        if (f->key[i]) {
            ++live;
            ASSERT_EQ(de_ui__find(&f->ui, f->records[i].entity), i);
        }
    for (u32 s = 0; s < HASH_CAP; ++s)
        used += f->hash[s] != 0;
    EXPECT_EQ(used, live); /* no tombstones: occupied slots are exactly the live records */
}
TEST(ui_record_hash, churn_keeps_probe_length_bounded_and_lookups_correct) {
    hash_fx *f = malloc(sizeof *f);
    ASSERT_TRUE(f != NULL);
    fx_init(f);
    u64 state = 12345;
    for (u32 i = 0; i < CAP / 2; ++i)
        fx_add(f, next_bits(&state));
    u32 worst = 0;
    /* 10x capacity insert/remove cycles over keys that are never reused. */
    for (u32 cycle = 0; cycle < CAP * 10; ++cycle) {
        u32 victim = (u32)(next_bits(&state) % CAP);
        while (!f->key[victim])
            victim = (victim + 1) % CAP;
        fx_remove(f, victim);
        fx_add(f, next_bits(&state));
        if (cycle % 16 == 0)
            check_all(f);
        u32 miss = de_ui__probe_length(&f->ui, (de_entity){.bits = next_bits(&state)});
        if (miss > worst)
            worst = miss;
    }
    check_all(f);
    /* 50% load: a miss must stop at the first empty slot, far below a full-table scan. */
    EXPECT_LT(worst, HASH_CAP / 4);
    EXPECT_EQ(f->ui.hash_capacity, (u32)HASH_CAP); /* capacity never grows */
    for (int i = 0; i < 100; ++i)
        EXPECT_EQ(de_ui__find(&f->ui, (de_entity){.bits = next_bits(&state)}), DE_UI_NONE_INDEX);
    free(f);
}
TEST(ui_record_hash, colliding_keys_survive_removal_in_any_order) {
    hash_fx *f = malloc(sizeof *f);
    ASSERT_TRUE(f != NULL);
    fx_init(f);
    u64 state = 99;
    /* Fill to 75% so clusters are long, then remove in varied order and verify every lookup. */
    for (u32 i = 0; i < 48; ++i)
        fx_add(f, next_bits(&state));
    check_all(f);
    for (u32 round = 0; round < 48; ++round) {
        u32 victim = (round * 7) % CAP;
        while (!f->key[victim])
            victim = (victim + 1) % CAP;
        fx_remove(f, victim);
        check_all(f);
    }
    free(f);
}
