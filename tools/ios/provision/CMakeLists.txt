# tools/ios/provision: a one-file Xcode project that exists only so that Xcode's automatic
# signing (CODE_SIGN_STYLE Automatic, DEVELOPMENT_TEAM) creates the development certificate and
# provisioning profile for a bundle ID (DENG-890). tools/ios/provision.sh generates it with the
# Xcode generator, builds it with `xcodebuild -allowProvisioningUpdates`, and copies the profile,
# the entitlements and the signing certificate's SHA-1 out of the signed stub app. The engine
# itself builds with Ninja (docs/building.md, "iOS and iPadOS"); this project is never part of
# that build. Nothing secret is written: the profile and certificate stay in Xcode's own store.
cmake_minimum_required(VERSION 3.24)
project(de_provision LANGUAGES C)

if(NOT DE_TEAM OR NOT DE_BUNDLE_ID)
    message(FATAL_ERROR "tools/ios/provision: pass -DDE_TEAM=<Team ID> -DDE_BUNDLE_ID=<id>")
endif()

add_executable(de_provision_stub MACOSX_BUNDLE main.c)
set_target_properties(de_provision_stub PROPERTIES
    MACOSX_BUNDLE_GUI_IDENTIFIER "${DE_BUNDLE_ID}"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${DE_BUNDLE_ID}"
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic"
    XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${DE_TEAM}"
    XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "Apple Development")
