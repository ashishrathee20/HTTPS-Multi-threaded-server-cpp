# Runnable example programs. Each is built on the public hs:: API only.
add_library(hs_example_support INTERFACE)
target_include_directories(hs_example_support INTERFACE common)

foreach(example echo_server http_hello)
    add_executable(${example} ${example}/main.cpp)
    target_link_libraries(${example} PRIVATE hs::core hs_example_support)
    hs_set_warnings(${example})
endforeach()
