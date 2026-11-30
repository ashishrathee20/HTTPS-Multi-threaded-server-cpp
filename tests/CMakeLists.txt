include(FetchContent)

# Pinned GoogleTest release. Fetched at configure time so no system package is needed.
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM)  # third-party headers: don't apply our warnings to them
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)  # match MSVC's default /MD runtime
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# hs_add_test(<name> LABEL <label> SOURCES <files...> [LIBS <libs...>])
function(hs_add_test name)
    cmake_parse_arguments(ARG "" "LABEL" "SOURCES;LIBS" ${ARGN})
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE hs::core GTest::gtest_main ${ARG_LIBS})
    hs_set_warnings(${name})
    gtest_discover_tests(${name}
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS ${ARG_LABEL} TIMEOUT 120)
endfunction()

# Header-only helpers (eventually(), Gate) usable by every test, networking or not.
add_library(hs_test_sync INTERFACE)
target_include_directories(hs_test_sync INTERFACE support)

set(HAS_NETWORKING FALSE)
if(NOT HS_NETWORKING_BACKEND STREQUAL "none")
    set(HAS_NETWORKING TRUE)

    # Blocking test client / socket pair, written against the raw OS API.
    add_library(hs_test_support STATIC support/test_client.cpp)
    target_include_directories(hs_test_support PUBLIC support)
    target_link_libraries(hs_test_support PUBLIC hs::core hs_test_sync)
    if(HS_HAS_TLS)
        target_sources(hs_test_support PRIVATE support/tls_test_support.cpp)
    endif()
    hs_set_warnings(hs_test_support)
endif()

# ---- unit: fast, no TCP beyond local loopback pairs -----------------------------
set(UNIT_SOURCES
    unit/utils/strings_test.cpp
    unit/concurrency/bounded_queue_test.cpp
    unit/concurrency/thread_pool_test.cpp
    unit/http/parser_test.cpp
    unit/http/response_test.cpp
    unit/utils/json_test.cpp
    unit/routing/router_test.cpp
    unit/utils/json_value_test.cpp
    unit/http/static_support_test.cpp
    unit/security/rate_limiter_test.cpp
    unit/cache/lru_cache_test.cpp
    unit/monitoring/metrics_test.cpp
    unit/monitoring/logger_test.cpp
    unit/security/path_guard_test.cpp
    unit/filesystem/static_files_test.cpp)
if(HAS_NETWORKING)
    hs_add_test(hs_unit_tests LABEL unit
        SOURCES ${UNIT_SOURCES} unit/networking/event_loop_test.cpp
        LIBS hs_test_support)
else()
    hs_add_test(hs_unit_tests LABEL unit SOURCES ${UNIT_SOURCES} LIBS hs_test_sync)
endif()

# ---- integration / stress: real loopback TCP --------------------------------------
if(HAS_NETWORKING)
    hs_add_test(hs_integration_tests LABEL integration
        SOURCES integration/networking/socket_test.cpp
                integration/networking/tcp_server_test.cpp
                integration/concurrency/offload_test.cpp
                integration/http/http_server_test.cpp
                integration/http/routing_test.cpp
                integration/http/streaming_test.cpp
                integration/http/static_files_test.cpp
                security/attacks_test.cpp
                integration/http/observability_test.cpp
        LIBS hs_test_support)

    if(HS_HAS_TLS)
        hs_add_test(hs_tls_tests LABEL integration
            SOURCES integration/tls/tls_test.cpp
                    integration/tls/https_client_test.cpp
                    unit/security/password_test.cpp
            LIBS hs_test_support)

        if(TARGET fileshare_core)
            hs_add_test(hs_fileshare_tests LABEL integration
                SOURCES integration/fileshare/fileshare_test.cpp
                LIBS hs_test_support fileshare_core)
        endif()
    endif()

    if(TARGET hs_server_app)
        hs_add_test(hs_server_tests LABEL integration
            SOURCES unit/app/config_test.cpp
                    integration/app/hs_server_test.cpp
            LIBS hs_test_support hs_server_app)
        # The example config is embedded at build time (re-run when it changes), so
        # the test also works where the source tree isn't reachable (Windows .exe).
        set(example_config ${PROJECT_SOURCE_DIR}/config/server.example.toml)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${example_config})
        file(READ ${example_config} HS_EXAMPLE_CONFIG)
        configure_file(support/example_config.hpp.in
                       ${CMAKE_CURRENT_BINARY_DIR}/generated/example_config.hpp @ONLY)
        target_include_directories(hs_server_tests PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    endif()

    hs_add_test(hs_stress_tests LABEL stress
        SOURCES stress/tcp_server_stress_test.cpp
                stress/thread_pool_stress_test.cpp
        LIBS hs_test_support)
else()
    hs_add_test(hs_stress_tests LABEL stress
        SOURCES stress/thread_pool_stress_test.cpp
        LIBS hs_test_sync)
endif()
