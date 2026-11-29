#include "hs/monitoring/logger.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iostream>
#include <utility>

namespace hs::monitoring {

namespace {

std::string_view levelName(LogLevel l) {
    switch (l) {
        case LogLevel::Debug:
            return "debug";
        case LogLevel::Info:
            return "info";
        case LogLevel::Warn:
            return "warn";
        case LogLevel::Error:
            return "error";
    }
    return "info";
}

// logfmt value: bare if it's a simple token, otherwise quoted with escapes.
void appendValue(std::string& out, std::string_view v) {
    const bool bare = !v.empty() && v.find_first_of(" =\"\\") == std::string_view::npos &&
                      std::ranges::all_of(v, [](char ch) {
                          const auto c = static_cast<unsigned char>(ch);
                          return c > 0x20 && c != 0x7F;
                      });
    if (bare) {
        out += v;
        return;
    }
    out += '"';
    for (const char ch : v) {
        const auto c = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    constexpr std::string_view kHex = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(c >> 4U) & 0xFU];
                    out += kHex[c & 0xFU];
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
}

// Keys come from code, but sanitize anyway: a key can't break the line either.
void appendKey(std::string& out, std::string_view k) {
    if (k.empty()) {
        out += "_";
        return;
    }
    for (const char c : k) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        out += ok ? c : '_';
    }
}

std::string timestamp(std::chrono::system_clock::time_point t) {
    using namespace std::chrono;
    const auto ms = floor<milliseconds>(t);
    const auto day = floor<days>(ms);
    const year_month_day ymd{day};
    const hh_mm_ss hms{ms - day};
    std::array<char, 32> buf{};
    const int n = std::snprintf(
        buf.data(), buf.size(), "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ", static_cast<int>(ymd.year()),
        static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()),
        static_cast<int>(hms.hours().count()), static_cast<int>(hms.minutes().count()),
        static_cast<int>(hms.seconds().count()), static_cast<int>(hms.subseconds().count()));
    if (n <= 0) return "-";  // cannot happen for valid times; never emit garbage
    return {buf.data(), std::min(static_cast<std::size_t>(n), buf.size() - 1)};
}

}  // namespace

bool isSensitiveField(std::string_view key) noexcept {
    const std::string k = utils::toLowerAscii(key);
    constexpr std::array kMarkers = {"password", "passwd",  "secret", "token",   "authorization",
                                     "cookie",   "api_key", "apikey", "session", "csrf"};
    return std::ranges::any_of(kMarkers,
                               [&](const char* m) { return k.find(m) != std::string::npos; });
}

Logger::Logger(Options options) : options_(std::move(options)), queue_(options_.queueCapacity) {
    if (!options_.sink) {
        options_.sink = [](std::string_view line) { std::clog << line << '\n'; };
    }
    if (!options_.clock) options_.clock = [] { return std::chrono::system_clock::now(); };
    writer_ = std::thread([this] {
        while (auto line = queue_.pop()) {
            try {
                options_.sink(*line);
                written_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                dropped_.fetch_add(
                    1, std::memory_order_relaxed);  // a failing sink must not kill logging
            }
        }
    });
}

Logger::~Logger() {
    queue_.close();  // the writer drains what's queued, then pop() returns nullopt
    if (writer_.joinable()) writer_.join();
}

std::string Logger::format(LogLevel level, std::string_view message,
                           std::initializer_list<LogField> fields) const {
    std::string line = "ts=" + timestamp(options_.clock()) + " level=";
    line += levelName(level);
    line += " msg=";
    appendValue(line, message);
    for (const LogField& f : fields) {
        line += ' ';
        appendKey(line, f.key);
        line += '=';
        appendValue(line, isSensitiveField(f.key) ? std::string_view("[REDACTED]")
                                                  : std::string_view(f.value));
    }
    return line;
}

void Logger::log(LogLevel level, std::string_view message, std::initializer_list<LogField> fields) {
    if (!enabled(level)) return;
    if (queue_.tryPush(format(level, message, fields)) != concurrency::PushResult::Ok) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace hs::monitoring
