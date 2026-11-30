# third_party/sqlite: SQLite amalgamation (public domain, "blessing"), pinned in
# third_party/vendor.toml. Storage of the backend service core (DENG-938, DBE-R1): src/backend/db.c
# is its only engine user. Public include: `#include <sqlite3.h>`.
#
# Build options: FTS5 for the catalog search (DBE-R7), no extension loading, no double-quoted
# string literals, foreign keys on by default, and no deprecated APIs.
if(NOT DE_WITH_BACKEND)
    return()
endif()
add_library(de_tp_sqlite STATIC sqlite3.c)
target_include_directories(de_tp_sqlite SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(de_tp_sqlite PRIVATE
    SQLITE_ENABLE_FTS5
    SQLITE_THREADSAFE=1
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DQS=0
    SQLITE_DEFAULT_FOREIGN_KEYS=1
    SQLITE_OMIT_DEPRECATED
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_LIKE_DOESNT_MATCH_BLOBS)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(de_tp_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(de_tp_sqlite PUBLIC m)
    endif()
endif()
# Vendored code: no engine warning flags, and its own warnings are off (CONVENTIONS §6).
target_compile_options(de_tp_sqlite
    PRIVATE $<IF:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>,/w,-w>)
set_target_properties(de_tp_sqlite PROPERTIES
    POSITION_INDEPENDENT_CODE ${DE_BUILD_SHARED}
    FOLDER "dengine/third_party")

# Smoke test, built with the engine's strict flags: the header compiles cleanly in engine code,
# and the options above are compiled in. CTest entries: de_tp_smoke_sqlite.<test>.
de_add_test(NAME de_tp_smoke_sqlite
    SOURCES smoke/smoke_sqlite.c
    LIBS de_tp_sqlite
    LABELS unit third_party)
