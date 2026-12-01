/* DENG-1223: the mixer asset (*.mixer.toml, DIDE's format): what it accepts, the order of its
 * buses, and the first problem it refuses with (DIDE's wording). */
#include "de_test.h"
#include "audio/audio_mixer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char STARTER[] =
    "[mixer]\n"
    "ducking = [\n"
    "  { target = \"music\", key = \"dialogue\", depth_db = -12.0, attack_ms = 10.0, release_ms "
    "= 250.0 },\n"
    "]\n\n"
    "[buses.master]\nvolume_db = 0.0\n\n"
    "[buses.music]\nparent = \"master\"\nvolume_db = -6.0\neffects = [\n"
    "  { kind = \"reverb\", decay = 1.5, wet = 0.2 },\n]\n\n"
    "[buses.sfx]\nparent = \"master\"\n\n"
    "[buses.dialogue]\nparent = \"master\"\n\n"
    "[snapshots.pause]\nmusic = { volume_db = -18.0 }\nsfx = { mute = true }\n";

static de__mixer_desc *parse(const char *text, de_result want, char *err) {
    static de__mixer_desc d;
    EXPECT_EQ(de__mixer_parse(text, strlen(text), &d, err, 256), want);
    return &d;
}

TEST(audio_mixer_asset, the_starter_file_reads) {
    char err[256];
    const de__mixer_desc *d = parse(STARTER, DE_OK, err);
    ASSERT_EQ(d->bus_count, 4u);
    EXPECT_STREQ(d->buses[0].name, "master");
    EXPECT_STREQ(d->buses[1].name, "dialogue"); /* siblings by name */
    EXPECT_STREQ(d->buses[2].name, "music");
    EXPECT_STREQ(d->buses[3].name, "sfx");
    EXPECT_EQ(d->buses[2].parent, 0u);
    EXPECT_FLOAT_EQ(d->buses[2].volume_db, -6.0f, 1e-6);
    EXPECT_EQ(d->effect_total, 1u);
    ASSERT_EQ(d->buses[2].effect_count, 1u);
    EXPECT_EQ(d->buses[2].effects[0].kind, DE_FX_REVERB);
    EXPECT_FLOAT_EQ(d->buses[2].effects[0].params[0], 1.5f, 1e-6);  /* decay */
    EXPECT_FLOAT_EQ(d->buses[2].effects[0].params[1], 20.0f, 1e-6); /* pre_delay_ms default */
    EXPECT_FLOAT_EQ(d->buses[2].effects[0].params[3], 0.2f, 1e-6);  /* wet */
    ASSERT_EQ(d->duck_count, 1u);
    EXPECT_EQ(d->ducks[0].target, 2u);
    EXPECT_EQ(d->ducks[0].key, 1u);
    ASSERT_EQ(d->snapshot_count, 1u);
    EXPECT_STREQ(d->snapshots[0].name, "pause");
    EXPECT_EQ(d->snapshots[0].count, 2u);
}

TEST(audio_mixer_asset, parents_come_first) {
    char err[256];
    const de__mixer_desc *d = parse("[buses.a]\nparent = \"z\"\n[buses.z]\nparent = \"master\"\n"
                                    "[buses.master]\n[buses.b]\nparent = \"a\"\n",
                                    DE_OK, err);
    ASSERT_EQ(d->bus_count, 4u);
    EXPECT_STREQ(d->buses[1].name, "z");
    EXPECT_STREQ(d->buses[2].name, "a");
    EXPECT_STREQ(d->buses[3].name, "b");
    EXPECT_EQ(d->buses[3].parent, 2u);
}

typedef struct refusal {
    const char *text, *message;
} refusal;

TEST(audio_mixer_asset, refusals_name_the_first_problem) {
    static const refusal cases[] = {
        {"[buses", "the file isn't valid TOML"},
        {"[buses.music]\nparent = \"master\"\n", "no master bus"},
        {"[buses.master]\n[buses.music]\nparent = \"nope\"\n", "bus music: no parent bus \"nope\""},
        {"[buses.master]\n[buses.music]\n", "bus music: no parent (only master has none)"},
        {"[buses.master]\nparent = \"x\"\n[buses.x]\nparent = \"master\"\n",
         "bus master: has a parent"},
        {"[buses.master]\n[buses.a]\nparent = \"b\"\n[buses.b]\nparent = \"a\"\n",
         "bus a: its parents form a cycle"},
        {"[buses.master]\n[buses.Music]\nparent = \"master\"\n", "bus \"Music\": names are"},
        {"[buses.master]\nvolume_db = 20\n", "bus master: volume_db 20 is outside -80 to 12"},
        {"[buses.master]\neffects = [{ kind = \"flanger\" }]\n",
         "bus master effect 1: unknown kind \"flanger\""},
        {"[buses.master]\neffects = [{ kind = \"reverb\", size = 1 }]\n",
         "bus master effect 1: reverb has no parameter \"size\""},
        {"[buses.master]\neffects = [{ kind = \"delay\", feedback = 1.5 }]\n",
         "bus master effect 1: feedback 1.5 is outside 0 to 0.95"},
        {"[buses.master]\neffects = [{kind=\"eq\"},{kind=\"eq\"},{kind=\"eq\"},{kind=\"eq\"},"
         "{kind=\"eq\"},{kind=\"eq\"},{kind=\"eq\"},{kind=\"eq\"},{kind=\"eq\"}]\n",
         "bus master: more than 8 effects"},
        {"[mixer]\nducking = [{ target = \"master\", key = \"x\" }]\n[buses.master]\n",
         "ducking 1: no key bus \"x\""},
        {"[mixer]\nducking = [{ target = \"master\", key = \"master\" }]\n[buses.master]\n",
         "ducking 1: a bus can't duck itself"},
        {"[buses.master]\n[snapshots.pause]\nmusic = { mute = true }\n",
         "snapshot pause: no bus \"music\""},
        {"[buses.master]\n[snapshots.pause]\nmaster = { volume_db = -99 }\n",
         "snapshot pause: master volume_db -99 is out of range"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        char err[256];
        (void)parse(cases[i].text, DE_ERR_PARSE, err);
        EXPECT_TRUE(strstr(err, cases[i].message) != NULL);
        if (strstr(err, cases[i].message) == NULL)
            fprintf(stderr, "case %zu: got \"%s\", want \"%s\"\n", i, err, cases[i].message);
    }
}

TEST(audio_mixer_asset, db_to_gain) {
    EXPECT_FLOAT_EQ(de__mixer_db_to_gain(0), 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__mixer_db_to_gain(-6.0206f), 0.5f, 1e-4);
    EXPECT_FLOAT_EQ(de__mixer_db_to_gain(-80), 0.0f, 1e-9);
}
