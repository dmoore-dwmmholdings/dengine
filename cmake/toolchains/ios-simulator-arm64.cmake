# ios-simulator-arm64.cmake: the iOS and iPadOS simulator on Apple Silicon, arm64 (DENG-885).
# SPEC §3.1, docs/building.md. Simulator bundles need no signing identity: the build signs them
# ad hoc.
set(DE_IOS_SDK iphonesimulator)
include("${CMAKE_CURRENT_LIST_DIR}/ios-common.cmake")
