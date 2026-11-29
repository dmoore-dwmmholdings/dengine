# ios-arm64.cmake: iOS and iPadOS devices, arm64 (DENG-885). SPEC §3.1, docs/building.md.
#
# The build is unsigned: pass nothing, and the bundle is linked but not signed (a device will
# not run it). Signing with a development team and TestFlight upload are DENG-890.
set(DE_IOS_SDK iphoneos)
include("${CMAKE_CURRENT_LIST_DIR}/ios-common.cmake")
