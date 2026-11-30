# tools/lan_probe: `de-lan-probe`, the by-hand check of LAN discovery and join on a real network
# (DENG-1088, Disegno DBE-R16). It hosts a count21 session (the sample plug-in of
# tests/unit/session, linked in) and advertises it over the system DNS-SD backend, or browses and
# joins one. Never run by ctest: it sends real multicast. Steps: docs/testing/lan-discovery.md.
# Built only when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-lan-probe main.c "${PROJECT_SOURCE_DIR}/tests/unit/session/count21_plugin.c")
    target_link_libraries(de-lan-probe PRIVATE de_backend de_build_flags)
    set_target_properties(de-lan-probe PROPERTIES FOLDER "dengine/tools")
endif()
