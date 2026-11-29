# Runnable example programs. Each is built on the public hs:: API only.
add_library(hs_example_support INTERFACE)
target_include_directories(hs_example_support INTERFACE common)

foreach(example echo_server http_hello)
    add_executable(${example} ${example}/main.cpp)
    target_link_libraries(${example} PRIVATE hs::core hs_example_support)
    hs_set_warnings(${example})
endforeach()

# The legacy login / file browser / holiday app on the new engine (needs TLS).
# Split into a library so the integration tests exercise the real routes.
if(HS_HAS_TLS)
    add_library(fileshare_core STATIC fileshare_app/app.cpp fileshare_app/pages.cpp)
    target_include_directories(fileshare_core PUBLIC fileshare_app)
    target_link_libraries(fileshare_core PUBLIC hs::core)
    hs_set_warnings(fileshare_core)

    add_executable(fileshare_app fileshare_app/main.cpp)
    target_link_libraries(fileshare_app PRIVATE fileshare_core hs_example_support)
    hs_set_warnings(fileshare_app)
endif()
