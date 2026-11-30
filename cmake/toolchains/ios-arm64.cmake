# ios-arm64.cmake: iOS and iPadOS devices, arm64 (DENG-885). SPEC §3.1, docs/building.md.
#
# Without DE_IOS_DEVELOPMENT_TEAM the bundle is linked but not signed (a device will not run it).
# With it (the ios-device-signed-* presets) it is signed for development: docs/ios/signing.md.
set(DE_IOS_SDK iphoneos)
include("${CMAKE_CURRENT_LIST_DIR}/ios-common.cmake")
