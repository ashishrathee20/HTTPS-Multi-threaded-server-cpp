# Cross-compile for 64-bit Windows from Linux with MinGW-w64 (posix threading model).
#
#   sudo apt install g++-mingw-w64-x86-64-posix
#   cmake --preset mingw-cross && cmake --build --preset mingw-cross
#
# On WSL the resulting .exe files run natively on the Windows host, so
# `ctest --preset mingw-cross` executes the test suite on real Windows.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(CMAKE_C_COMPILER   x86_64-w64-mingw32-gcc-posix)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++-posix)
set(CMAKE_RC_COMPILER  x86_64-w64-mingw32-windres)

set(CMAKE_FIND_ROOT_PATH /usr/x86_64-w64-mingw32)
# OpenSSL cross-built for MinGW (see docs/ROADMAP.md, Phase 8), if present.
list(APPEND CMAKE_FIND_ROOT_PATH "$ENV{HOME}/opt/openssl-mingw")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# Self-contained executables: no libstdc++/libgcc/winpthread DLLs needed at runtime.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
