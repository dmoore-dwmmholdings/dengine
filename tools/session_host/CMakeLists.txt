# tools/session_host: `de-session-host`, the headless session host service (DENG-1089, Disegno
# DBE-R16). It reads a config file and runs de_session_service_run (src/backend/session_service.c,
# include/dengine/de_session_service.h). Built only when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-session-host main.c)
    target_link_libraries(de-session-host PRIVATE de_backend de_build_flags)
    set_target_properties(de-session-host PROPERTIES FOLDER "dengine/tools")
endif()

# DENG-1107: the install, reconfigure and uninstall commands. These checks only parse arguments
# and print the service command line (--dry-run). They never call the service manager.
if(TARGET de-session-host)
    set(_sh_cfg "${CMAKE_CURRENT_SOURCE_DIR}/examples/session-host.toml")
    set(_sh_exe "/opt/de_session_host/releases/1.0.0/de-session-host")
    add_test(NAME session_host_install_dry_run
        COMMAND de-session-host install --name de_session_host --exe ${_sh_exe} --dry-run
                -- --config ${_sh_cfg})
    set_tests_properties(session_host_install_dry_run PROPERTIES
        LABELS "unit;session_host"
        PASS_REGULAR_EXPRESSION "dry run: would install de_session_host: .*de-session-host\" run --config .*session-host.toml")
    add_test(NAME session_host_reconfigure_dry_run
        COMMAND de-session-host reconfigure --name de_session_host --exe ${_sh_exe} --dry-run
                -- --config ${_sh_cfg})
    set_tests_properties(session_host_reconfigure_dry_run PROPERTIES
        LABELS "unit;session_host"
        PASS_REGULAR_EXPRESSION "dry run: would reconfigure de_session_host")
    # A name that differs from the config, a relative path and an extra option exit with 2.
    add_test(NAME session_host_install_name_mismatch
        COMMAND de-session-host install --name other --exe ${_sh_exe} --dry-run -- --config ${_sh_cfg})
    add_test(NAME session_host_install_relative_config
        COMMAND de-session-host install --name de_session_host --exe ${_sh_exe} --dry-run
                -- --config session-host.toml)
    add_test(NAME session_host_install_extra_option
        COMMAND de-session-host install --name de_session_host --exe ${_sh_exe} --dry-run
                -- --config ${_sh_cfg} --port 1)
    add_test(NAME session_host_uninstall_usage COMMAND de-session-host uninstall)
    foreach(_t session_host_install_name_mismatch session_host_install_relative_config
               session_host_install_extra_option session_host_uninstall_usage)
        set_tests_properties(${_t} PROPERTIES LABELS "unit;session_host"
            PASS_REGULAR_EXPRESSION "usage:|differs from the config name|absolute")
    endforeach()
    add_test(NAME session_host_example_config_check
        COMMAND de-session-host check --config ${_sh_cfg})
    set_tests_properties(session_host_example_config_check PROPERTIES
        LABELS "unit;session_host" PASS_REGULAR_EXPRESSION "config ok \\(1 tenants\\)")
endif()
