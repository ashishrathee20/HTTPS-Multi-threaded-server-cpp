#pragma once

// A structured logger: one logfmt line per event, written asynchronously.
//
//   ts=2026-11-29T05:34:49.123Z level=info msg="request" method=GET status=200
//
// - Never blocks the caller beyond a short enqueue: lines go through a bounded queue
//   to a writer thread. If the queue is full the line is dropped and counted
//   (dropped()); an I/O thread must never stall because a disk or pipe is slow.
// - Injection-proof: values containing spaces, quotes, '=' or control characters are
//   quoted and escaped, so data can't forge an extra log line or field.
// - Redaction by field name: values of fields named like secrets (password, token,
//   secret, cookie, authorization, api_key, session, csrf, ...) are replaced with
//   [REDACTED], however a caller passes them.

#include "hs/concurrency/bounded_queue.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>

namespace hs::monitoring {

enum class LogLevel { Debug, Info, Warn, Error };

struct LogField {
    std::string_view key;
    std::string value;
};

class Logger {
public:
    using Sink = std::function<void(std::string_view line)>;  // one line, without '\n'

    struct Options {
        LogLevel minLevel = LogLevel::Info;
        std::size_t queueCapacity = 8192;
        Sink sink{};                                                     // empty: write to stderr
        std::function<std::chrono::system_clock::time_point()> clock{};  // empty: system_clock::now
    };

    explicit Logger(Options options);
    ~Logger();  // writes everything still queued, then stops the writer thread
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;
    Logger(Logger&&) = delete;
    Logger& operator=(Logger&&) = delete;

    void log(LogLevel level, std::string_view message, std::initializer_list<LogField> fields = {});
    void debug(std::string_view m, std::initializer_list<LogField> f = {}) {
        log(LogLevel::Debug, m, f);
    }
    void info(std::string_view m, std::initializer_list<LogField> f = {}) {
        log(LogLevel::Info, m, f);
    }
    void warn(std::string_view m, std::initializer_list<LogField> f = {}) {
        log(LogLevel::Warn, m, f);
    }
    void error(std::string_view m, std::initializer_list<LogField> f = {}) {
        log(LogLevel::Error, m, f);
    }

    [[nodiscard]] bool enabled(LogLevel level) const noexcept { return level >= options_.minLevel; }
    [[nodiscard]] std::uint64_t dropped() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t written() const noexcept {
        return written_.load(std::memory_order_relaxed);
    }

    /// Formats a line without writing it (also what the writer receives).
    [[nodiscard]] std::string format(LogLevel level, std::string_view message,
                                     std::initializer_list<LogField> fields) const;

private:
    Options options_;
    concurrency::BoundedQueue<std::string> queue_;
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> written_{0};
    std::thread writer_;
};

/// True for field names whose values must never be logged.
[[nodiscard]] bool isSensitiveField(std::string_view key) noexcept;

}  // namespace hs::monitoring
