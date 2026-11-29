add_executable(echo_server echo_server/main.cpp)
target_link_libraries(echo_server PRIVATE hs::core)
hs_set_warnings(echo_server)
