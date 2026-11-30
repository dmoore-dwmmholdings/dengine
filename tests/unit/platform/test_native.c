/* Tests for game native modules (de_native.h, DENG-988): registration and lookup, the generic
 * call, lifecycle and URL dispatch (driven through the internal dispatch functions that the iOS
 * backend and the event pump call), late-registration replay and DE_NATIVE_MODULE. Headless, on
 * every platform: the registry is the same everywhere. The iOS observers need a device check. */
#include "de_test.h"

#include <dengine/de_native.h>

#include "platform/native_internal.h"

#include <stdio.h>
#include <string.h>

/* ---- DE_NATIVE_MODULE: runs before main() ---- */

static de_result g_ctor_result = DE_ERR_INTERNAL;
static bool g_ctor_ran;

DE_NATIVE_MODULE(test_native_ctor_register) {
    g_ctor_ran = true;
    g_ctor_result = de_native_register(&(de_native_module_desc){.name = "ctor.module"});
}

TEST(native, module_macro_registers_before_main) {
    EXPECT_TRUE(g_ctor_ran);
    EXPECT_EQ(g_ctor_result, DE_OK);
}

/* ---- A recording module ---- */

typedef struct rec {
    char log[512];
    bool take_urls;
    const char *unregister_on_event; /* a module to remove from inside on_event */
    const char *register_on_event;   /* a module to add from inside on_event */
} rec;

static void rec_append(rec *r, const char *s) {
    size_t n = strlen(r->log);
    snprintf(r->log + n, sizeof r->log - n, "%s%s", n ? "," : "", s);
}

static void rec_event(de_native_event ev, void *user) {
    rec *r = (rec *)user;
    rec_append(r, de_native_event_name(ev));
    if (r->unregister_on_event) {
        (void)de_native_unregister(r->unregister_on_event);
        r->unregister_on_event = NULL;
    }
    if (r->register_on_event) {
        const char *n = r->register_on_event;
        r->register_on_event = NULL;
        (void)de_native_register(&(de_native_module_desc){.name = n, .on_event = rec_event,
                                                          .user = r});
    }
}

static bool rec_url(const char *url, void *user) {
    rec *r = (rec *)user;
    char buf[160];
    snprintf(buf, sizeof buf, "url:%s", url);
    rec_append(r, buf);
    return r->take_urls;
}

typedef struct echo_api {
    int (*answer)(void);
} echo_api;
static int echo_answer(void) {
    return 42;
}
static const echo_api k_echo = {echo_answer};

static de_result echo_call(const char *method, const char *args, char *out, size_t cap,
                           void *user) {
    (void)user;
    if (strcmp(method, "echo") == 0) {
        if (out)
            snprintf(out, cap, "%s", args);
        return DE_OK;
    }
    if (strcmp(method, "fill") == 0) { /* writes the whole buffer, no NUL */
        if (out)
            memset(out, 'x', cap);
        return DE_OK;
    }
    return DE_ERR_NOT_FOUND;
}

/* ---- Registry ---- */

TEST(native, register_and_look_up) {
    de__native_reset();
    EXPECT_EQ(de_native_count(), 0u);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "echo", .api = &k_echo}),
              DE_OK);
    EXPECT_TRUE(de_native_has("echo"));
    EXPECT_FALSE(de_native_has("Echo"));
    EXPECT_FALSE(de_native_has(NULL));
    const echo_api *api = (const echo_api *)de_native_api("echo");
    ASSERT_EQ(api, &k_echo);
    EXPECT_EQ(api->answer(), 42);
    EXPECT_EQ(de_native_api("missing"), NULL);
    EXPECT_EQ(de_native_api(NULL), NULL);
    EXPECT_EQ(de_native_count(), 1u);
    EXPECT_STREQ(de_native_name(0), "echo");
    EXPECT_EQ(de_native_name(1), NULL);
    de__native_reset();
}

TEST(native, register_rejects_bad_input) {
    de__native_reset();
    EXPECT_EQ(de_native_register(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){0}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = ""}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "has space"}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "slash/no"}),
              DE_ERR_INVALID_ARGUMENT);
    char longest[DE_NATIVE_NAME_MAX + 2];
    memset(longest, 'a', sizeof longest);
    longest[DE_NATIVE_NAME_MAX + 1] = '\0'; /* one byte too long */
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = longest}),
              DE_ERR_INVALID_ARGUMENT);
    longest[DE_NATIVE_NAME_MAX] = '\0'; /* exactly the limit */
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = longest}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "com.studio.ads-v2_x"}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "com.studio.ads-v2_x"}),
              DE_ERR_ALREADY_EXISTS);
    EXPECT_EQ(de_native_count(), 2u);
    de__native_reset();
}

TEST(native, name_is_copied) {
    de__native_reset();
    char name[16] = "copied";
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = name}), DE_OK);
    memcpy(name, "changed", sizeof "changed");
    EXPECT_TRUE(de_native_has("copied"));
    EXPECT_FALSE(de_native_has("changed"));
    de__native_reset();
}

TEST(native, capacity_is_bounded) {
    de__native_reset();
    char name[16];
    for (u32 i = 0; i < DE_NATIVE_MAX_MODULES; i++) {
        snprintf(name, sizeof name, "m%u", (unsigned)i);
        EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = name}), DE_OK);
    }
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "one.more"}), DE_ERR_BUSY);
    EXPECT_EQ(de_native_unregister("m0"), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "one.more"}), DE_OK);
    de__native_reset();
}

TEST(native, unregister_keeps_order_and_names) {
    de__native_reset();
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "a"}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "b", .api = &k_echo}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "c"}), DE_OK);
    EXPECT_EQ(de_native_unregister("a"), DE_OK);
    EXPECT_EQ(de_native_unregister("a"), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_native_unregister(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_count(), 2u);
    EXPECT_STREQ(de_native_name(0), "b");
    EXPECT_STREQ(de_native_name(1), "c");
    EXPECT_EQ(de_native_api("b"), &k_echo);
    de__native_reset();
}

/* ---- Generic call ---- */

TEST(native, generic_call) {
    de__native_reset();
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "echo", .call = echo_call}),
              DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "mute"}), DE_OK);
    char out[8];
    EXPECT_EQ(de_native_call("echo", "echo", "hi", out, sizeof out), DE_OK);
    EXPECT_STREQ(out, "hi");
    EXPECT_EQ(de_native_call("echo", "echo", NULL, out, sizeof out), DE_OK);
    EXPECT_STREQ(out, "");
    EXPECT_EQ(de_native_call("echo", "fill", "", out, sizeof out), DE_OK);
    EXPECT_EQ(strlen(out), sizeof out - 1); /* still a string */
    EXPECT_EQ(de_native_call("echo", "echo", "x", NULL, 0), DE_OK);
    EXPECT_EQ(de_native_call("echo", "nope", "", out, sizeof out), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_native_call("mute", "echo", "", out, sizeof out), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_native_call("gone", "echo", "", out, sizeof out), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_native_call(NULL, "echo", "", out, sizeof out), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_call("echo", NULL, "", out, sizeof out), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_native_call("echo", "echo", "", NULL, 4), DE_ERR_INVALID_ARGUMENT);
    de__native_reset();
}

/* ---- Lifecycle ---- */

TEST(native, events_reach_every_module_in_order) {
    de__native_reset();
    rec r1 = {0}, r2 = {0};
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "one", .on_event = rec_event,
                                                          .user = &r1}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "silent"}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "two", .on_event = rec_event,
                                                          .user = &r2}), DE_OK);
    EXPECT_STREQ(r1.log, ""); /* not launched yet: nothing replayed */
    de__native_dispatch_event(DE_NATIVE_DID_FINISH_LAUNCHING);
    de__native_dispatch_event(DE_NATIVE_DID_FINISH_LAUNCHING); /* sent once */
    de__native_dispatch_event(DE_NATIVE_DID_BECOME_ACTIVE);
    de__native_dispatch_event(DE_NATIVE_WILL_RESIGN_ACTIVE);
    de__native_dispatch_event(DE_NATIVE_DID_ENTER_BACKGROUND);
    de__native_dispatch_event(DE_NATIVE_WILL_ENTER_FOREGROUND);
    de__native_dispatch_event(DE_NATIVE_LOW_MEMORY);
    de__native_dispatch_event(DE_NATIVE_WILL_TERMINATE);
    de__native_dispatch_event(DE_NATIVE_EVENT_COUNT); /* out of range: ignored */
    const char *want = "did_finish_launching,did_become_active,will_resign_active,"
                       "did_enter_background,will_enter_foreground,low_memory,will_terminate";
    EXPECT_STREQ(r1.log, want);
    EXPECT_STREQ(r2.log, want);
    EXPECT_STREQ(de_native_event_name(DE_NATIVE_EVENT_COUNT), "?");
    de__native_reset();
}

TEST(native, late_registration_replays_launch_and_active) {
    de__native_reset();
    de__native_dispatch_event(DE_NATIVE_DID_FINISH_LAUNCHING);
    rec r = {0};
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "late1", .on_event = rec_event,
                                                          .user = &r}), DE_OK);
    EXPECT_STREQ(r.log, "did_finish_launching");
    de__native_dispatch_event(DE_NATIVE_DID_BECOME_ACTIVE);
    rec r2 = {0};
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "late2", .on_event = rec_event,
                                                          .user = &r2}), DE_OK);
    EXPECT_STREQ(r2.log, "did_finish_launching,did_become_active");
    de__native_dispatch_event(DE_NATIVE_DID_ENTER_BACKGROUND);
    rec r3 = {0};
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "late3", .on_event = rec_event,
                                                          .user = &r3}), DE_OK);
    EXPECT_STREQ(r3.log, "did_finish_launching"); /* in the background: not active */
    de__native_reset();
}

TEST(native, callbacks_may_change_the_registry) {
    de__native_reset();
    rec r1 = {0}, r2 = {0};
    r1.unregister_on_event = "two"; /* removed before its turn: skipped */
    r1.register_on_event = "three"; /* added during the dispatch: gets the next one */
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "one", .on_event = rec_event,
                                                          .user = &r1}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "two", .on_event = rec_event,
                                                          .user = &r2}), DE_OK);
    de__native_dispatch_event(DE_NATIVE_LOW_MEMORY);
    EXPECT_STREQ(r1.log, "low_memory");
    EXPECT_STREQ(r2.log, "");
    EXPECT_FALSE(de_native_has("two"));
    EXPECT_TRUE(de_native_has("three"));
    de__native_dispatch_event(DE_NATIVE_LOW_MEMORY);
    EXPECT_STREQ(r1.log, "low_memory,low_memory,low_memory"); /* "three" logs into r1 too */
    de__native_reset();
}

/* ---- URLs ---- */

TEST(native, first_module_that_takes_a_url_wins) {
    de__native_reset();
    rec r1 = {0}, r2 = {0}, r3 = {0};
    r2.take_urls = true;
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "one", .on_open_url = rec_url,
                                                          .user = &r1}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "none"}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "two", .on_open_url = rec_url,
                                                          .user = &r2}), DE_OK);
    EXPECT_EQ(de_native_register(&(de_native_module_desc){.name = "three", .on_open_url = rec_url,
                                                          .user = &r3}), DE_OK);
    EXPECT_TRUE(de__native_dispatch_open_url("myapp://reward?id=3"));
    EXPECT_STREQ(r1.log, "url:myapp://reward?id=3");
    EXPECT_STREQ(r2.log, "url:myapp://reward?id=3");
    EXPECT_STREQ(r3.log, ""); /* taken before its turn */
    EXPECT_FALSE(de__native_dispatch_open_url(NULL));
    EXPECT_EQ(de_native_unregister("two"), DE_OK);
    EXPECT_FALSE(de__native_dispatch_open_url("/var/mobile/doc.txt")); /* nobody takes it */
    EXPECT_STREQ(r3.log, "url:/var/mobile/doc.txt");
    de__native_reset();
}

TEST(native, no_modules_take_nothing) {
    de__native_reset();
    EXPECT_FALSE(de__native_dispatch_open_url("myapp://x"));
    de__native_dispatch_event(DE_NATIVE_DID_BECOME_ACTIVE); /* no crash, no module */
    EXPECT_EQ(de_native_count(), 0u);
    de__native_reset();
}
