# CPack: distributable packages of hs_server (what `cmake --install` installs).
#
#   cmake --preset release && cmake --build --preset release
#   cd build/release && cpack            # Linux: .tar.gz and .deb; Windows: .zip

set(HS_PACKAGE_CONTACT "Ashish Rathee" CACHE STRING
    "Package maintainer, e.g. \"Name <email>\" (Debian Maintainer field)")

set(CPACK_PACKAGE_NAME "hs-server")
set(CPACK_PACKAGE_VENDOR "Ashish Rathee")
set(CPACK_PACKAGE_CONTACT "${HS_PACKAGE_CONTACT}")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Multithreaded HTTP/HTTPS static file server in modern C++")
set(CPACK_PACKAGE_DESCRIPTION
    "hs_server serves a directory over HTTP or HTTPS: event-loop I/O, strict HTTP/1.1 parsing, "
    "path-traversal protection, security headers, optional TLS, rate limiting and Prometheus metrics.")
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")
set(CPACK_STRIP_FILES ON)

string(TOLOWER "${CMAKE_SYSTEM_NAME}" hs_os)
set(hs_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(hs_arch MATCHES "^(x86_64|AMD64|amd64)$")
    set(hs_arch "x86_64")
endif()
set(CPACK_PACKAGE_FILE_NAME "hs-server-${PROJECT_VERSION}-${hs_os}-${hs_arch}")

if(WIN32)
    set(CPACK_GENERATOR "ZIP")
else()
    set(CPACK_GENERATOR "TGZ")
    find_program(HS_DPKG_DEB dpkg-deb)
    if(HS_DPKG_DEB)
        list(APPEND CPACK_GENERATOR "DEB")
    endif()
endif()

# .deb: installs under /usr; shared-library dependencies (libc, libstdc++, libssl)
# are computed by dpkg-shlibdeps from the binary itself, not hand-written.
set(CPACK_DEBIAN_PACKAGE_SECTION "web")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_FILE_NAME "DEB-DEFAULT")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "")

include(CPack)
