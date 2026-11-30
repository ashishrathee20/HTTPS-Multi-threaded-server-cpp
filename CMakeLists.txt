cmake_minimum_required(VERSION 3.25)

project(hs
    VERSION 0.1.0
    DESCRIPTION "Multithreaded HTTP/HTTPS server in modern C++"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(HS_BUILD_TESTS          "Build the unit/integration tests"           ON)
option(HS_WARNINGS_AS_ERRORS   "Treat compiler warnings as errors"          OFF)
option(HS_BUILD_LEGACY         "Build the original Windows server (legacy/)" ON)
option(HS_BUILD_FUZZERS        "Build libFuzzer targets (Clang only)"        OFF)
option(HS_BUILD_EXAMPLES       "Build the example programs"                  ON)
option(HS_ENABLE_TLS           "Build HTTPS support (needs OpenSSL 3)"       ON)
option(HS_BUILD_BENCHMARKS     "Build benchmarks (use the bench preset)"     OFF)
option(HS_BUILD_SERVER         "Build hs_server, the packaged binary"        ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)

# ---- Networking backend --------------------------------------------------------
# One readiness backend per platform: epoll on Linux, WSAPoll on Windows.
# Other systems (macOS/BSD kqueue) aren't supported yet and build without networking.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(HS_NETWORKING_BACKEND "epoll")
elseif(WIN32)
    set(HS_NETWORKING_BACKEND "wsapoll")
else()
    set(HS_NETWORKING_BACKEND "none")
    message(WARNING "No networking backend for ${CMAKE_SYSTEM_NAME} yet; "
                    "building utilities and the legacy server only (see docs/ROADMAP.md).")
endif()
message(STATUS "hs networking backend: ${HS_NETWORKING_BACKEND}")

# ---- Library ---------------------------------------------------------------
# ---- TLS -------------------------------------------------------------------
set(HS_HAS_TLS FALSE)
if(HS_ENABLE_TLS AND NOT HS_NETWORKING_BACKEND STREQUAL "none")
    find_package(Threads REQUIRED)  # a static OpenSSL links against Threads::Threads
    if(OPENSSL_USE_STATIC_LIBS AND NOT WIN32)
        find_package(ZLIB QUIET)  # FindOpenSSL references ZLIB::ZLIB for static builds
    endif()
    find_package(OpenSSL 3.0)
    if(OpenSSL_FOUND)
        set(HS_HAS_TLS TRUE)
        message(STATUS "TLS: OpenSSL ${OPENSSL_VERSION}")
    else()
        message(WARNING "OpenSSL 3 not found: building without TLS (HS_ENABLE_TLS=OFF to silence)")
    endif()
endif()

add_subdirectory(src)

# ---- Legacy server ---------------------------------------------------------
# The original single-file Windows server, kept building unchanged until the
# new stack reaches feature parity (see docs/ROADMAP.md, Phase 6).
if(HS_BUILD_LEGACY AND WIN32)
    find_package(OpenSSL 3.0 REQUIRED)
    add_executable(legacy_server
        legacy/main.cpp
        legacy/server.cpp
        legacy/pages_login.cpp
        legacy/pages_dashboard.cpp
        legacy/pages_holiday.cpp)
    target_compile_features(legacy_server PRIVATE cxx_std_17)
    target_link_libraries(legacy_server PRIVATE OpenSSL::SSL OpenSSL::Crypto ws2_32 winhttp)
    if(MSVC)
        target_compile_options(legacy_server PRIVATE /utf-8)
    endif()
endif()

# ---- Examples --------------------------------------------------------------
if(HS_BUILD_EXAMPLES AND NOT HS_NETWORKING_BACKEND STREQUAL "none")
    add_subdirectory(examples)
endif()

# ---- hs_server (the shipped binary) ------------------------------------------
if(HS_BUILD_SERVER AND NOT HS_NETWORKING_BACKEND STREQUAL "none")
    add_subdirectory(apps)
endif()

# ---- Tests -----------------------------------------------------------------
if(HS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(HS_BUILD_FUZZERS)
    add_subdirectory(fuzz)
endif()

if(HS_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
