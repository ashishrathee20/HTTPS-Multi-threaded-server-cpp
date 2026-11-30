# Shipped applications. hs_server is the packaged binary (install rules below).

include(FetchContent)
include(GNUInstallDirs)

# Pinned toml++ release (header-only TOML parser), fetched at configure time.
FetchContent_Declare(tomlplusplus
    URL https://github.com/marzer/tomlplusplus/archive/refs/tags/v3.4.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM)
set(TOMLPLUSPLUS_INSTALL OFF CACHE BOOL "" FORCE)  # don't install its headers with us
FetchContent_MakeAvailable(tomlplusplus)

# Configuration and assembly, shared by the executable and the tests.
add_library(hs_server_app STATIC hs_server/config.cpp hs_server/server_app.cpp)
target_include_directories(hs_server_app PUBLIC hs_server)
target_link_libraries(hs_server_app PUBLIC hs::core PRIVATE tomlplusplus::tomlplusplus)
hs_set_warnings(hs_server_app)

add_executable(hs_server hs_server/main.cpp)
target_include_directories(hs_server PRIVATE ${PROJECT_SOURCE_DIR}/examples/common)
target_link_libraries(hs_server PRIVATE hs_server_app)
target_compile_definitions(hs_server PRIVATE HS_VERSION="${PROJECT_VERSION}")
hs_set_warnings(hs_server)

install(TARGETS hs_server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${PROJECT_SOURCE_DIR}/config/server.example.toml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/hs-server)
install(FILES ${PROJECT_SOURCE_DIR}/LICENSE ${PROJECT_SOURCE_DIR}/README.md
              ${PROJECT_SOURCE_DIR}/docs/CLI.md
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/hs-server)

include(${PROJECT_SOURCE_DIR}/cmake/packaging.cmake)  # cpack: .tar.gz, .deb, .zip
