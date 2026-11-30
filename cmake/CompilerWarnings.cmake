# hs_set_warnings(<target>)
# Applies the project's warning set to one of *our* targets. Third-party code
# (GoogleTest, etc.) is deliberately not affected.
function(hs_set_warnings target)
    if(MSVC)
        # /Zc:preprocessor: MSVC's traditional preprocessor mis-lexes raw string
        # literals passed as macro arguments (e.g. EXPECT_EQ(x, R"(...)")).
        set(warnings /W4 /permissive- /Zc:preprocessor /utf-8 /w14242 /w14254 /w14263 /w14265 /w14287
                     /w14296 /w14311 /w14545 /w14546 /w14547 /w14549 /w14555 /w14619
                     /w14640 /w14826 /w14905 /w14906 /w14928)
        if(HS_WARNINGS_AS_ERRORS)
            list(APPEND warnings /WX)
        endif()
    else()
        set(warnings
            -Wall -Wextra -Wpedantic
            -Wshadow -Wconversion -Wsign-conversion
            -Wnon-virtual-dtor -Wold-style-cast -Wcast-align
            -Woverloaded-virtual -Wnull-dereference -Wdouble-promotion
            -Wformat=2 -Wimplicit-fallthrough)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            list(APPEND warnings -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast)
        endif()
        if(HS_WARNINGS_AS_ERRORS)
            list(APPEND warnings -Werror)
        endif()
    endif()
    target_compile_options(${target} PRIVATE ${warnings})
endfunction()
