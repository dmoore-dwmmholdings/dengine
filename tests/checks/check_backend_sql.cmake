# check_backend_sql.cmake (DENG-941, Disegno DBE-R34): every SQL statement of the backend is a
# string literal with `?` parameters, never text built from input.
#
#   cmake -DDE_SCAN_DIR=<dir> -P check_backend_sql.cmake
#
# Scans <dir>/*.c. Fails when the SQL argument of de_backend_db_prepare, de_backend_db_exec,
# sqlite3_exec, sqlite3_prepare*, de_backend_tenant_prepare, de_backend_request_prepare, q(),
# tq() or tstmt() is not a string literal (the wrappers' own `sql` parameter, the migration steps,
# the pragma block, content.c's literal ITEM_SELECT and ITEM_COLUMNS prefixes and its static
# table_dump literals (t->sql) are allowed), or when a snprintf or de_strbuf_appendf format holds
# an SQL keyword (SQL put together from parts). backup.c (DENG-992) copies tables named by a backup's
# own schema: its ident_sql() fills literal templates with names that pass ident_ok().
if(NOT DE_SCAN_DIR)
    message(FATAL_ERROR "check_backend_sql: DE_SCAN_DIR is not set")
endif()
file(GLOB files "${DE_SCAN_DIR}/*.c")
if(NOT files)
    message(FATAL_ERROR "check_backend_sql: no .c files in ${DE_SCAN_DIR}")
endif()
set(allowed "sql" "const char \\*sql" "steps\\[v - 1\\]\\.sql" "pragmas" "ITEM_SELECT \".*" "ITEM_COLUMNS \".*"
    "t->sql")
set(problems 0)
set(calls 0)
foreach(f IN LISTS files)
    file(READ "${f}" text)
    get_filename_component(name "${f}" NAME)
    string(REPLACE ";" "," text "${text}") # CMake lists split on ';'
    string(REGEX REPLACE "[\r\n\t ]+" " " text "${text}")
    string(REGEX MATCHALL
        "[^A-Za-z0-9_](q|tq|tstmt|de_backend_db_prepare|de_backend_tenant_prepare|de_backend_request_prepare|de_backend_db_exec|sqlite3_exec|sqlite3_prepare[_v23]*)\\( ?[^,()]*(\\([^()]*\\))?[^,()]*, ?[^,)]+"
        found "${text}")
    foreach(m IN LISTS found)
        math(EXPR calls "${calls} + 1")
        string(REGEX REPLACE "^.[A-Za-z0-9_]+\\( ?[^,()]*(\\([^()]*\\))?[^,()]*, ?" "" arg "${m}")
        string(STRIP "${arg}" arg)
        if(arg MATCHES "^\"")
            continue()
        endif()
        set(ok FALSE)
        foreach(a IN LISTS allowed)
            if(arg MATCHES "^${a}$")
                set(ok TRUE)
            endif()
        endforeach()
        if(NOT ok)
            message(SEND_ERROR "check_backend_sql: ${name}: SQL that is not a literal: ${m}")
            math(EXPR problems "${problems} + 1")
        endif()
    endforeach()
    string(REGEX MATCHALL "(snprintf|appendf) ?\\([^)]*\\)" fmts "${text}")
    foreach(m IN LISTS fmts)
        if(m MATCHES "\"[^\"]*(SELECT|INSERT|UPDATE|DELETE|CREATE|DROP|PRAGMA|WHERE) ")
            message(SEND_ERROR "check_backend_sql: ${name}: SQL built with a format: ${m}")
            math(EXPR problems "${problems} + 1")
        endif()
    endforeach()
endforeach()
if(calls EQUAL 0)
    message(FATAL_ERROR "check_backend_sql: no SQL calls found in ${DE_SCAN_DIR}")
endif()
if(problems GREATER 0)
    message(FATAL_ERROR "check_backend_sql: ${problems} problem(s) in ${calls} SQL call(s)")
endif()
message(STATUS "check_backend_sql: ${calls} SQL call(s), all literal")
