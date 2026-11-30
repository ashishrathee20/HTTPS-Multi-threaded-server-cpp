# hs_core: the server library. Modules are added here as each roadmap phase lands.
add_library(hs_core
    utils/strings.cpp
    concurrency/thread_pool.cpp
    http/status.cpp
    http/headers.cpp
    http/request.cpp
    http/parser.cpp
    http/response.cpp
    utils/json.cpp
    utils/json_value.cpp
    routing/router.cpp
    middleware/middleware.cpp
    http/static_support.cpp
    security/path_guard.cpp
    security/rate_limiter.cpp
    monitoring/metrics.cpp
    monitoring/logger.cpp
    filesystem/static_files.cpp)
add_library(hs::core ALIAS hs_core)

find_package(Threads REQUIRED)
target_link_libraries(hs_core PUBLIC Threads::Threads)

target_include_directories(hs_core
    PUBLIC  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})  # private headers, e.g. "networking/poller.hpp"
target_compile_features(hs_core PUBLIC cxx_std_20)
hs_set_warnings(hs_core)

# ---- networking ----------------------------------------------------------------
# One readiness backend per platform, chosen at configure time (see root CMakeLists).
if(NOT HS_NETWORKING_BACKEND STREQUAL "none")
    target_sources(hs_core PRIVATE
        networking/endpoint.cpp
        networking/event_loop.cpp
        networking/connection.cpp
        networking/tcp_server.cpp
        http/server.cpp  # HttpServer needs TcpServer
        monitoring/server_metrics.cpp)
endif()

# ---- TLS (OpenSSL) ------------------------------------------------------------------
# Optional: without OpenSSL the server builds and serves plain HTTP.
if(HS_HAS_TLS)  # found in the top-level CMakeLists
    target_sources(hs_core PRIVATE security/tls.cpp security/password.cpp client/https_client.cpp)
    # PUBLIC: the tests drive a real OpenSSL client against the server.
    target_link_libraries(hs_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    # The OpenSSL API this code targets and is tested against: 3.0. Newer OpenSSL
    # releases (4.x deprecates SSL_set1_host, for example) still build and run, without
    # their deprecations failing -Werror builds.
    target_compile_definitions(hs_core PUBLIC HS_HAS_TLS=1 OPENSSL_API_COMPAT=30000)
    if(WIN32)  # static OpenSSL needs these system libraries
        target_link_libraries(hs_core PUBLIC crypt32 ws2_32 user32 advapi32)
    endif()
endif()

if(HS_NETWORKING_BACKEND STREQUAL "epoll")
    target_sources(hs_core PRIVATE
        networking/platform/socket_posix.cpp
        networking/platform/epoll_poller.cpp)
elseif(HS_NETWORKING_BACKEND STREQUAL "wsapoll")
    target_sources(hs_core PRIVATE
        networking/platform/socket_win32.cpp
        networking/platform/wsapoll_poller.cpp)
    target_link_libraries(hs_core PUBLIC ws2_32)
    # Windows 10+ APIs (WSAPoll needs Vista+, WSA_FLAG_NO_HANDLE_INHERIT needs 7 SP1+).
    target_compile_definitions(hs_core PUBLIC _WIN32_WINNT=0x0A00)
endif()

# <windows.h>, which OpenSSL's headers also pull in on Windows, defines min and max as
# macros that break std::min / std::max. Turn them off for everything built on hs_core.
if(WIN32)
    target_compile_definitions(hs_core PUBLIC NOMINMAX)
endif()
