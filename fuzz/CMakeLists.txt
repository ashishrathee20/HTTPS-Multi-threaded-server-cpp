# Fuzz targets (Clang + libFuzzer). Built only with -DHS_BUILD_FUZZERS=ON.
#
#   CXX=clang++ cmake -S . -B build/fuzz -G Ninja -DHS_BUILD_FUZZERS=ON -DHS_BUILD_TESTS=OFF
#   cmake --build build/fuzz
#   ./build/fuzz/fuzz/http_parser_fuzzer -max_total_time=60 fuzz/corpus/http_parser
#
# The parser sources are compiled straight into the target so they get coverage
# instrumentation; the rest of hs_core isn't needed.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "HS_BUILD_FUZZERS needs Clang (libFuzzer)")
endif()

add_executable(http_parser_fuzzer
    http_parser_fuzzer.cpp
    ${PROJECT_SOURCE_DIR}/src/http/parser.cpp
    ${PROJECT_SOURCE_DIR}/src/http/request.cpp
    ${PROJECT_SOURCE_DIR}/src/http/headers.cpp
    ${PROJECT_SOURCE_DIR}/src/http/status.cpp
    ${PROJECT_SOURCE_DIR}/src/utils/strings.cpp)
target_include_directories(http_parser_fuzzer PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(http_parser_fuzzer PRIVATE cxx_std_20)
target_compile_options(http_parser_fuzzer PRIVATE -g -O1 -fsanitize=fuzzer,address,undefined
                                                  -fno-sanitize-recover=all)
target_link_options(http_parser_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
hs_set_warnings(http_parser_fuzzer)

add_executable(json_fuzzer
    json_fuzzer.cpp
    ${PROJECT_SOURCE_DIR}/src/utils/json.cpp
    ${PROJECT_SOURCE_DIR}/src/utils/json_value.cpp)
target_include_directories(json_fuzzer PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(json_fuzzer PRIVATE cxx_std_20)
target_compile_options(json_fuzzer PRIVATE -g -O1 -fsanitize=fuzzer,address,undefined
                                           -fno-sanitize-recover=all)
target_link_options(json_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
hs_set_warnings(json_fuzzer)
