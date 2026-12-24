cmake_minimum_required(VERSION 3.16)
project(mako LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)

# Zero external dependencies: only standard OS/threading/socket libraries
if(NOT WIN32)
    find_package(Threads REQUIRED)
endif()

add_library(mako_compile_opts INTERFACE)
target_include_directories(mako_compile_opts INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_features(mako_compile_opts INTERFACE cxx_std_20)

if(MSVC)
    target_compile_options(mako_compile_opts INTERFACE /W4 /utf-8 /permissive-)
    target_compile_definitions(mako_compile_opts INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(mako_compile_opts INTERFACE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
endif()

if(WIN32)
    target_link_libraries(mako_compile_opts INTERFACE ws2_32)
    if(MINGW)
        find_package(Threads REQUIRED)
        target_link_libraries(mako_compile_opts INTERFACE Threads::Threads)
    endif()
else()
    target_link_libraries(mako_compile_opts INTERFACE Threads::Threads)
endif()

file(GLOB MAKO_CORE_SRCS       CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp")
file(GLOB MAKO_TUI_SRCS        CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/tui/*.cpp")
list(REMOVE_ITEM MAKO_TUI_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/tui/libvterm_backend.cpp")
file(GLOB MAKO_RUNTIME_SRCS    CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/*.cpp")
list(REMOVE_ITEM MAKO_RUNTIME_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/pty_shell.cpp")
file(GLOB MAKO_CLI_SRCS        CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cpp")
file(GLOB MAKO_STORAGE_SRCS    CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/storage/*.cpp")
file(GLOB MAKO_WARPGRID_SRCS   CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/warpgrid/*.cpp")
file(GLOB MAKO_SUPERVISOR_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/supervisor/*.cpp")
file(GLOB MAKO_ECOSYSTEM_SRCS  CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ecosystem/*.cpp")
file(GLOB LIBVTERM_C_SRCS      CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libvterm/src/*.c")

# Harness comparison depends on AgentEngine and belongs to the runtime archive.
list(REMOVE_ITEM MAKO_CORE_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/harness_compare.cpp")
list(APPEND MAKO_RUNTIME_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/harness_compare.cpp")

add_library(mako_core STATIC ${MAKO_CORE_SRCS})
target_link_libraries(mako_core PUBLIC mako_compile_opts)

list(APPEND MAKO_RUNTIME_SRCS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/provider_failover.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/speculative_reads.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/policy_rules.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/goal_runner.cpp")
list(REMOVE_DUPLICATES MAKO_RUNTIME_SRCS)
add_library(mako_runtime STATIC ${MAKO_RUNTIME_SRCS})
target_link_libraries(mako_runtime PUBLIC mako_supervisor mako_core PRIVATE mako_storage)

add_library(mako_tui STATIC ${MAKO_TUI_SRCS})
target_link_libraries(mako_tui PUBLIC mako_core mako_runtime)

add_library(mako_sqlite STATIC third_party/sqlite/sqlite3.c)
target_compile_definitions(mako_sqlite PRIVATE SQLITE_ENABLE_FTS5 SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION)
target_include_directories(mako_sqlite PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite")

add_library(mako_storage STATIC ${MAKO_STORAGE_SRCS})
target_link_libraries(mako_storage PUBLIC mako_core mako_sqlite)

add_library(mako_warpgrid STATIC ${MAKO_WARPGRID_SRCS})
target_link_libraries(mako_warpgrid PUBLIC mako_core)

add_library(mako_vterm STATIC ${LIBVTERM_C_SRCS} src/tui/libvterm_backend.cpp)
target_include_directories(mako_vterm PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libvterm/include")
target_link_libraries(mako_vterm PUBLIC mako_tui mako_core)

add_library(mako_supervisor STATIC ${MAKO_SUPERVISOR_SRCS})
target_link_libraries(mako_supervisor PUBLIC mako_warpgrid mako_core)

add_library(mako_ecosystem STATIC ${MAKO_ECOSYSTEM_SRCS})
target_link_libraries(mako_ecosystem PUBLIC mako_storage mako_runtime mako_core)

# Persistent daemon & on-demand watchdog (POSIX/Linux)
if(UNIX AND NOT APPLE)
    add_library(mako_daemon_lib STATIC
        src/daemon/ipc_protocol.cpp
        src/daemon/daemon_rss.cpp
        src/daemon/pty_manager.cpp
        src/daemon/mako_daemon.cpp
        src/daemon/daemon_client.cpp
        src/runtime/pty_shell.cpp
    )
    target_link_libraries(mako_daemon_lib PUBLIC mako_vterm mako_tui mako_storage mako_core)

    add_executable(mako-daemon src/daemon/daemon_main.cpp)
    target_link_libraries(mako-daemon PRIVATE mako_daemon_lib mako_vterm mako_tui mako_storage mako_runtime mako_core)

    add_library(mako_watchdog_lib STATIC
        src/watchdog/tabular_baseline.cpp
        src/watchdog/watchdog_worker.cpp
    )
    target_link_libraries(mako_watchdog_lib PUBLIC mako_supervisor mako_warpgrid mako_core)

    add_executable(mako-watchdog src/watchdog/watchdog_main.cpp)
    target_link_libraries(mako-watchdog PRIVATE mako_watchdog_lib mako_supervisor mako_warpgrid mako_core)
endif()

# Main executable (mako) — NEVER links GTK4 (zero external .so deps)
add_executable(mako ${MAKO_CLI_SRCS})
if(UNIX AND NOT APPLE)
    target_link_libraries(mako PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
else()
    target_link_libraries(mako PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
endif()

# Optional ultra-light native GTK4 desktop dashboard (`mako-dash`)
if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GTK4 QUIET IMPORTED_TARGET gtk4)
    endif()
    if(GTK4_FOUND)
        add_executable(mako-dash src/dash/mako_dash_gtk.cpp)
        target_link_libraries(mako-dash PRIVATE mako_warpgrid mako_core PkgConfig::GTK4)
    else()
        message(STATUS "GTK4 not found: skipping optional mako-dash binary (use 'mako dashboard' TUI)")
    endif()
endif()

# Tests
enable_testing()

function(wh_add_test_target target_name source_relpath)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source_relpath}")
        add_executable(${target_name} "${source_relpath}")
        target_link_libraries(${target_name} PRIVATE mako_tui mako_runtime mako_core)
        add_test(NAME ${target_name} COMMAND ${target_name})
    endif()
endfunction()

wh_add_test_target(test_b1_core                tests/test_b1_core.cpp)
wh_add_test_target(test_b2_compaction          tests/test_b2_compaction.cpp)
wh_add_test_target(test_b3_runtime             tests/test_b3_runtime.cpp)
wh_add_test_target(test_b4_tui                 tests/test_b4_tui.cpp)
wh_add_test_target(test_w1_spaces              tests/test_w1_spaces.cpp)
wh_add_test_target(test_w2_agentcenter         tests/test_w2_agentcenter.cpp)
wh_add_test_target(test_w3_collie              tests/test_w3_collie.cpp)
wh_add_test_target(test_p1_platform            tests/test_p1_platform.cpp)
wh_add_test_target(test_p2_profiles_providers  tests/test_p2_profiles_providers.cpp)
wh_add_test_target(test_p3_insights            tests/test_p3_insights.cpp)
wh_add_test_target(test_u1_catalog_discover    tests/test_u1_catalog_discover.cpp)
wh_add_test_target(test_u2_providers_seamless  tests/test_u2_providers_seamless.cpp)
wh_add_test_target(test_r1_clipboard_drop      tests/test_r1_clipboard_drop.cpp)
wh_add_test_target(test_r2_skills_context_mode tests/test_r2_skills_context_mode.cpp)
wh_add_test_target(test_r3_bus_governance      tests/test_r3_bus_governance.cpp)
wh_add_test_target(test_m1_collie_mobile       tests/test_m1_collie_mobile.cpp)
wh_add_test_target(test_a1_agenfk              tests/test_a1_agenfk.cpp)
wh_add_test_target(test_v28_multimodal         tests/test_v28_multimodal.cpp)
wh_add_test_target(test_v29_memory             tests/test_v29_memory.cpp)
wh_add_test_target(test_v30_protocols          tests/test_v30_protocols.cpp)
wh_add_test_target(test_v31_vision_guard       tests/test_v31_vision_guard.cpp)
wh_add_test_target(test_e2e_harness            tests/test_e2e_harness.cpp)
wh_add_test_target(test_w3_native_providers    tests/test_w3_native_providers.cpp)
wh_add_test_target(test_w3_zeroworry_hashline  tests/test_w3_zeroworry_hashline.cpp)
wh_add_test_target(test_f3b_security_sandbox   tests/test_f3b_security_sandbox.cpp)
wh_add_test_target(test_p0_cloud_http          tests/test_p0_cloud_http.cpp)
wh_add_test_target(test_p0_disk_tools          tests/test_p0_disk_tools.cpp)
wh_add_test_target(test_p1_mcp_runtime         tests/test_p1_mcp_runtime.cpp)
wh_add_test_target(test_p1_tls_pool            tests/test_p1_tls_pool.cpp)
wh_add_test_target(test_p2_lsp_client          tests/test_p2_lsp_client.cpp)

add_executable(bench_tui_frame tests/bench_tui_frame.cpp)
target_link_libraries(bench_tui_frame PRIVATE mako_tui mako_core)
add_test(NAME bench_tui_frame COMMAND bench_tui_frame)

add_executable(test_f2a_storage_shadowgit tests/test_f2a_storage_shadowgit.cpp)
target_link_libraries(test_f2a_storage_shadowgit PRIVATE mako_storage mako_core)
add_test(NAME test_f2a_storage_shadowgit COMMAND test_f2a_storage_shadowgit)

add_executable(test_f2b_warpgrid_vt tests/test_f2b_warpgrid_vt.cpp)
target_link_libraries(test_f2b_warpgrid_vt PRIVATE mako_warpgrid mako_vterm mako_tui mako_core)
add_test(NAME test_f2b_warpgrid_vt COMMAND test_f2b_warpgrid_vt)

add_executable(test_f3a_supervisor_suite2 tests/test_f3a_supervisor_suite2.cpp)
target_link_libraries(test_f3a_supervisor_suite2 PRIVATE mako_supervisor mako_warpgrid mako_core)
add_test(NAME test_f3a_supervisor_suite2 COMMAND test_f3a_supervisor_suite2)

add_executable(test_f5_ecosystem_gamification tests/test_f5_ecosystem_gamification.cpp)
target_link_libraries(test_f5_ecosystem_gamification PRIVATE mako_ecosystem mako_runtime mako_core)
add_test(NAME test_f5_ecosystem_gamification COMMAND test_f5_ecosystem_gamification)

add_executable(test_w6_interactive_tools tests/test_w6_interactive_tools.cpp)
target_link_libraries(test_w6_interactive_tools PRIVATE mako_warpgrid mako_runtime mako_core)
add_test(NAME test_w6_interactive_tools COMMAND test_w6_interactive_tools)

set(MAKO_CLI_LIB_SRCS ${MAKO_CLI_SRCS})
list(REMOVE_ITEM MAKO_CLI_LIB_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/main.cpp")
add_executable(test_w6_live_wiring tests/test_w6_live_wiring.cpp ${MAKO_CLI_LIB_SRCS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_w6_live_wiring PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
else()
    target_link_libraries(test_w6_live_wiring PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
endif()
add_test(NAME test_w6_live_wiring COMMAND test_w6_live_wiring)

add_executable(test_p0_tui_clean tests/test_p0_tui_clean.cpp ${MAKO_CLI_LIB_SRCS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_p0_tui_clean PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
else()
    target_link_libraries(test_p0_tui_clean PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
endif()
add_test(NAME test_p0_tui_clean COMMAND test_p0_tui_clean)

add_executable(test_p1_multiline_tui tests/test_p1_multiline_tui.cpp ${MAKO_CLI_LIB_SRCS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_p1_multiline_tui PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
else()
    target_link_libraries(test_p1_multiline_tui PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
endif()
add_test(NAME test_p1_multiline_tui COMMAND test_p1_multiline_tui)

if(UNIX)
    wh_add_test_target(test_collie_compact_tui tests/test_collie_compact_tui.cpp)
    add_dependencies(test_collie_compact_tui mako)

    add_executable(test_w7_collie_integration tests/test_w7_collie_integration.cpp ${MAKO_CLI_LIB_SRCS})
    if(NOT APPLE)
        target_link_libraries(test_w7_collie_integration PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
    else()
        target_link_libraries(test_w7_collie_integration PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
    endif()
    add_test(NAME test_w7_collie_integration COMMAND test_w7_collie_integration)

    add_executable(test_collie_serve tests/test_collie_serve.cpp ${MAKO_CLI_LIB_SRCS})
    if(NOT APPLE)
        target_link_libraries(test_collie_serve PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
    else()
        target_link_libraries(test_collie_serve PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
    endif()
    add_dependencies(test_collie_serve mako)
    add_test(NAME test_collie_serve COMMAND test_collie_serve)

    add_executable(test_p0_cli_session tests/test_p0_cli_session.cpp ${MAKO_CLI_LIB_SRCS})
    if(NOT APPLE)
        target_link_libraries(test_p0_cli_session PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
    else()
        target_link_libraries(test_p0_cli_session PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_supervisor mako_ecosystem mako_runtime mako_core)
    endif()
    add_dependencies(test_p0_cli_session mako)
    add_test(NAME test_p0_cli_session COMMAND test_p0_cli_session)
    add_executable(test_p0_e2e_disk_persistence tests/test_p0_e2e_disk_persistence.cpp)
    target_link_libraries(test_p0_e2e_disk_persistence PRIVATE mako_runtime mako_core)
    add_dependencies(test_p0_e2e_disk_persistence mako)
    add_test(NAME test_p0_e2e_disk_persistence COMMAND test_p0_e2e_disk_persistence)

    add_executable(test_p2_sandbox_default tests/test_p2_sandbox_default.cpp)
    target_link_libraries(test_p2_sandbox_default PRIVATE mako_runtime mako_core)
    add_dependencies(test_p2_sandbox_default mako)
    add_test(NAME test_p2_sandbox_default COMMAND test_p2_sandbox_default)
endif()

if(UNIX AND NOT APPLE)
    add_executable(test_v45_wave3 tests/test_v45_wave3.cpp)
    target_link_libraries(test_v45_wave3 PRIVATE mako_runtime mako_storage mako_core)
    add_dependencies(test_v45_wave3 mako)
    add_test(NAME test_v45_wave3 COMMAND test_v45_wave3)

    add_executable(test_v45_wave2 tests/test_v45_wave2.cpp)
    target_link_libraries(test_v45_wave2 PRIVATE mako_runtime mako_storage mako_core)
    add_dependencies(test_v45_wave2 mako)
    add_test(NAME test_v45_wave2 COMMAND test_v45_wave2)

    add_executable(test_v45_wave1 tests/test_v45_wave1.cpp)
    target_link_libraries(test_v45_wave1 PRIVATE mako_ecosystem mako_daemon_lib mako_vterm mako_tui mako_storage mako_runtime mako_core)
    add_dependencies(test_v45_wave1 mako mako-daemon)
    add_test(NAME test_v45_wave1 COMMAND test_v45_wave1)

    add_executable(test_f1_daemon_detach tests/test_f1_daemon_detach.cpp)
    target_link_libraries(test_f1_daemon_detach PRIVATE mako_daemon_lib mako_vterm mako_tui mako_storage mako_runtime mako_core)
    add_test(NAME test_f1_daemon_detach COMMAND test_f1_daemon_detach)

    add_executable(test_f3c_live_wiring_e2e tests/test_f3c_live_wiring_e2e.cpp)
    target_link_libraries(test_f3c_live_wiring_e2e PRIVATE mako_tui mako_vterm mako_warpgrid mako_storage mako_daemon_lib mako_supervisor mako_watchdog_lib mako_ecosystem mako_runtime mako_core)
    add_test(NAME test_f3c_live_wiring_e2e COMMAND test_f3c_live_wiring_e2e)

    add_executable(test_f4_watchdog_baseline tests/test_f4_watchdog_baseline.cpp)
    target_link_libraries(test_f4_watchdog_baseline PRIVATE mako_watchdog_lib mako_supervisor mako_warpgrid mako_core)
    add_test(NAME test_f4_watchdog_baseline COMMAND test_f4_watchdog_baseline)

    add_executable(test_w7_dashboard tests/test_w7_dashboard.cpp src/cli/dashboard_tui.cpp)
    target_link_libraries(test_w7_dashboard PRIVATE mako_warpgrid mako_core)
    add_test(NAME test_w7_dashboard COMMAND test_w7_dashboard)

    add_executable(test_p1_search_pty_subagent tests/test_p1_search_pty_subagent.cpp)
    target_link_libraries(test_p1_search_pty_subagent PRIVATE mako_daemon_lib mako_vterm mako_tui mako_storage mako_runtime mako_core)
    add_test(NAME test_p1_search_pty_subagent COMMAND test_p1_search_pty_subagent)
endif()
