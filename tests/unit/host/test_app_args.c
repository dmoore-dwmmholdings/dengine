/*
 * test_app_args.c: de_app_argc / de_app_argv (DENG-1233). The host copies the command line it is
 * given; the tests call the setter that de_host_run uses.
 */
#include "de_test.h"

#include "host/host_internal.h"

#include <dengine/de_game.h>

TEST(app_args, empty_before_set) {
    de__app_args_set(0, NULL);
    EXPECT_EQ(de_app_argc(), 0);
    EXPECT_TRUE(de_app_argv(0) == NULL);
}

TEST(app_args, copy_and_bounds) {
    char a0[] = "game", a1[] = "+x", a2[] = "1";
    char *argv[] = {a0, a1, NULL, a2};
    de__app_args_set(4, argv);
    a1[0] = '-'; /* the copy does not follow the caller's strings */
    EXPECT_EQ(de_app_argc(), 4);
    EXPECT_STREQ(de_app_argv(0), "game");
    EXPECT_STREQ(de_app_argv(1), "+x");
    EXPECT_TRUE(de_app_argv(2) == NULL);
    EXPECT_STREQ(de_app_argv(3), "1");
    EXPECT_TRUE(de_app_argv(-1) == NULL);
    EXPECT_TRUE(de_app_argv(4) == NULL);

    de__app_args_set(0, NULL); /* replaced and freed */
    EXPECT_EQ(de_app_argc(), 0);
    EXPECT_TRUE(de_app_argv(0) == NULL);
}
