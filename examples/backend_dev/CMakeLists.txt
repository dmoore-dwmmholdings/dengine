# examples/backend_dev (DENG-1045, Disegno DBE-R26.AC1): the code of the dev mode walkthrough
# (docs/backend/dev-walkthrough.md). One console program: `serve` runs dev mode from game.toml
# [backend], `client` signs in and uploads, `export` writes the tenant config. Built only when
# the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(backend_dev main.c)
    target_link_libraries(backend_dev PRIVATE de_backend de_build_flags)
    set_target_properties(backend_dev PROPERTIES FOLDER "dengine/examples")
endif()
