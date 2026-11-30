# tools/backend_service: `de-backend-service`, the reference host that runs de_backend as a Windows
# service (or under systemd) with the health route on (DENG-995, Disegno DBE-R46). The service loop
# is src/backend/service.c; README.md is the install, upgrade and rollback runbook. Built only
# when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-backend-service main.c)
    target_link_libraries(de-backend-service PRIVATE de_backend de_build_flags)
    set_target_properties(de-backend-service PROPERTIES FOLDER "dengine/tools")
endif()
