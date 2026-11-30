# tools/session_host: `de-session-host`, the headless session host service (DENG-1089, Disegno
# DBE-R16). It reads a config file and runs de_session_service_run (src/backend/session_service.c,
# include/dengine/de_session_service.h). Built only when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-session-host main.c)
    target_link_libraries(de-session-host PRIVATE de_backend de_build_flags)
    set_target_properties(de-session-host PROPERTIES FOLDER "dengine/tools")
endif()
