/* Tests for device haptics (de_haptics.h, DENG-983): argument checks, names and the stub backend
 * (every platform but iOS and iPadOS, so every host that runs these tests). Headless. The iOS
 * backend needs a device check. */
#include "de_test.h"

#include <dengine/de_haptics.h>

#include "platform/haptics_internal.h"

#include <math.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IOS) && TARGET_OS_IOS
#define TEST_HAPTICS_STUB 0
#else
#define TEST_HAPTICS_STUB 1
#endif

TEST(device_haptics, validate_accepts_good_impacts) {
    for (int s = DE_HAPTIC_IMPACT_LIGHT; s <= DE_HAPTIC_IMPACT_RIGID; s++) {
        EXPECT_EQ(de_haptics_validate_impact((de_haptic_impact_style)s, 0.0f), DE_OK);
        EXPECT_EQ(de_haptics_validate_impact((de_haptic_impact_style)s, 0.5f), DE_OK);
        EXPECT_EQ(de_haptics_validate_impact((de_haptic_impact_style)s, 1.0f), DE_OK);
    }
}

TEST(device_haptics, validate_rejects_bad_impacts) {
    EXPECT_EQ(de_haptics_validate_impact((de_haptic_impact_style)-1, 1.0f),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_validate_impact((de_haptic_impact_style)5, 1.0f),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_validate_impact(DE_HAPTIC_IMPACT_LIGHT, -0.01f),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_validate_impact(DE_HAPTIC_IMPACT_LIGHT, 1.01f),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_validate_impact(DE_HAPTIC_IMPACT_LIGHT, NAN), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_validate_impact(DE_HAPTIC_IMPACT_LIGHT, INFINITY),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(device_haptics, notify_type_checks) {
    EXPECT_EQ(de__haptics_check_notify(DE_HAPTIC_NOTIFY_SUCCESS), DE_OK);
    EXPECT_EQ(de__haptics_check_notify(DE_HAPTIC_NOTIFY_WARNING), DE_OK);
    EXPECT_EQ(de__haptics_check_notify(DE_HAPTIC_NOTIFY_ERROR), DE_OK);
    EXPECT_EQ(de__haptics_check_notify((de_haptic_notify_type)-1), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de__haptics_check_notify((de_haptic_notify_type)3), DE_ERR_INVALID_ARGUMENT);
}

TEST(device_haptics, names) {
    EXPECT_STREQ(de_haptic_impact_style_name(DE_HAPTIC_IMPACT_LIGHT), "light");
    EXPECT_STREQ(de_haptic_impact_style_name(DE_HAPTIC_IMPACT_MEDIUM), "medium");
    EXPECT_STREQ(de_haptic_impact_style_name(DE_HAPTIC_IMPACT_HEAVY), "heavy");
    EXPECT_STREQ(de_haptic_impact_style_name(DE_HAPTIC_IMPACT_SOFT), "soft");
    EXPECT_STREQ(de_haptic_impact_style_name(DE_HAPTIC_IMPACT_RIGID), "rigid");
    EXPECT_STREQ(de_haptic_impact_style_name((de_haptic_impact_style)99), "?");
    EXPECT_STREQ(de_haptic_notify_type_name(DE_HAPTIC_NOTIFY_SUCCESS), "success");
    EXPECT_STREQ(de_haptic_notify_type_name(DE_HAPTIC_NOTIFY_WARNING), "warning");
    EXPECT_STREQ(de_haptic_notify_type_name(DE_HAPTIC_NOTIFY_ERROR), "error");
    EXPECT_STREQ(de_haptic_notify_type_name((de_haptic_notify_type)99), "?");
}

#if TEST_HAPTICS_STUB
TEST(device_haptics, stub_reports_unsupported) {
    EXPECT_FALSE(de_haptics_is_supported());
    EXPECT_EQ(de_haptics_impact(DE_HAPTIC_IMPACT_HEAVY, 1.0f), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_haptics_notification(DE_HAPTIC_NOTIFY_ERROR), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_haptics_selection(), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_haptics_prepare(), DE_ERR_UNSUPPORTED);
}

TEST(device_haptics, stub_checks_arguments_first) {
    EXPECT_EQ(de_haptics_impact((de_haptic_impact_style)42, 1.0f), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_impact(DE_HAPTIC_IMPACT_SOFT, 2.0f), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_haptics_notification((de_haptic_notify_type)42), DE_ERR_INVALID_ARGUMENT);
}
#endif
