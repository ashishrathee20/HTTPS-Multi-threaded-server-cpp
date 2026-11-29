#pragma once

// Shared by the example programs: argument parsing and "wait for Ctrl+C".

#include <charconv>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <condition_variable>
#include <mutex>
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

namespace hs::examples {

template <typename T>
bool parseNumber(std::string_view text, T& out) {
    const auto* end = text.data() + text.size();
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): bounded by `end`
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc() && ptr == end;
}

#ifdef _WIN32
// A console control handler is a plain C callback: shared state has to be global.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
inline std::mutex gSignalMutex;
inline std::condition_variable gSignalled;
inline bool gStopRequested = false;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

inline BOOL WINAPI onConsoleEvent(DWORD /*type*/) {
    {
        const std::scoped_lock lock(gSignalMutex);
        gStopRequested = true;
    }
    gSignalled.notify_all();
    return TRUE;  // handled: don't terminate the process before we shut down cleanly
}

/// Call before starting any threads.
inline void prepareShutdownSignal() {
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
}

/// Blocks until Ctrl+C (or a console close event).
inline void waitForShutdownSignal() {
    std::unique_lock lock(gSignalMutex);
    gSignalled.wait(lock, [] { return gStopRequested; });
}
#else
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set once, before threads
inline sigset_t gSignals;

/// Call before starting any threads: blocks SIGINT/SIGTERM so every thread inherits
/// the mask and the signals are only delivered to sigwait() in the main thread.
inline void prepareShutdownSignal() {
    sigemptyset(&gSignals);
    sigaddset(&gSignals, SIGINT);
    sigaddset(&gSignals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &gSignals, nullptr);
}

/// Blocks until SIGINT or SIGTERM.
inline void waitForShutdownSignal() {
    int received = 0;
    sigwait(&gSignals, &received);
}
#endif

}  // namespace hs::examples
