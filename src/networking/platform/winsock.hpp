#pragma once

// Private, Windows only: Winsock headers in the right order, plus process-wide
// initialisation.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <system_error>
#include <winsock2.h>  // must precede windows.h
#include <ws2tcpip.h>

namespace hs::net::detail {

/// Call WSAStartup exactly once per process (thread-safe, idempotent). Every entry
/// point that creates a socket calls this first; WSACleanup runs at process exit.
void ensureWinsock();

/// Error category for WSA* codes. Messages come from the OS, and the common codes
/// map to portable std::errc conditions, so callers can write
/// `e.code() == std::errc::address_in_use` on every platform. (MSVC's
/// system_category does this mapping; MinGW's libstdc++ doesn't.)
[[nodiscard]] const std::error_category& winsockCategory() noexcept;

/// std::system_error for the calling thread's last Winsock error.
[[nodiscard]] std::system_error lastSocketError(const char* what);

}  // namespace hs::net::detail
