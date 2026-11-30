#include "hs/http/static_support.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

namespace hs::http {

namespace {

std::optional<std::uint64_t> parseDigits(std::string_view s) {
    if (s.empty() || s.size() > 19) return std::nullopt;
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

bool parseFixed(std::string_view s, int& out) {
    if (s.empty() || !std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) {
        return false;
    }
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && end == s.data() + s.size();
}

}  // namespace

std::string_view mimeTypeFor(std::string_view fileName) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 31> kTypes = {{
        {"html", "text/html; charset=utf-8"},
        {"htm", "text/html; charset=utf-8"},
        {"css", "text/css; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"},
        {"json", "application/json"},
        {"map", "application/json"},
        {"txt", "text/plain; charset=utf-8"},
        {"md", "text/markdown; charset=utf-8"},
        {"csv", "text/csv; charset=utf-8"},
        {"xml", "application/xml"},
        {"svg", "image/svg+xml"},
        {"png", "image/png"},
        {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"gif", "image/gif"},
        {"webp", "image/webp"},
        {"avif", "image/avif"},
        {"ico", "image/x-icon"},
        {"woff", "font/woff"},
        {"woff2", "font/woff2"},
        {"ttf", "font/ttf"},
        {"otf", "font/otf"},
        {"pdf", "application/pdf"},
        {"zip", "application/zip"},
        {"gz", "application/gzip"},
        {"wasm", "application/wasm"},
        {"mp4", "video/mp4"},
        {"webm", "video/webm"},
        {"mp3", "audio/mpeg"},
        {"wav", "audio/wav"},
    }};
    const std::size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot + 1 == fileName.size())
        return "application/octet-stream";
    const std::string ext = utils::toLowerAscii(fileName.substr(dot + 1));
    for (const auto& [e, type] : kTypes) {
        if (e == ext) return type;
    }
    return "application/octet-stream";
}

RangeRequest parseRange(std::string_view header, std::uint64_t size) {
    RangeRequest none;
    const std::string_view value = utils::trimOws(header);
    if (value.size() < 6 || !utils::iequals(value.substr(0, 6), "bytes=")) return none;
    const std::string_view spec = utils::trimOws(value.substr(6));
    if (spec.find(',') != std::string_view::npos) return none;  // multiple ranges: send it all

    const std::size_t dash = spec.find('-');
    if (dash == std::string_view::npos) return none;
    const std::string_view firstText = spec.substr(0, dash);
    const std::string_view lastText = spec.substr(dash + 1);

    RangeRequest r;
    if (firstText.empty()) {  // suffix range: the last N bytes
        const auto n = parseDigits(lastText);
        if (!n) return none;
        if (*n == 0 || size == 0) {
            r.kind = RangeRequest::Kind::Unsatisfiable;
            return r;
        }
        r.kind = RangeRequest::Kind::Satisfiable;
        r.range = {*n >= size ? 0 : size - *n, size - 1};
        return r;
    }

    const auto first = parseDigits(firstText);
    if (!first) return none;
    std::uint64_t last = size == 0 ? 0 : size - 1;
    if (!lastText.empty()) {
        const auto parsedLast = parseDigits(lastText);
        if (!parsedLast || *parsedLast < *first) return none;  // invalid: ignore
        last = std::min(*parsedLast, last);
    }
    if (*first >= size) {
        r.kind = RangeRequest::Kind::Unsatisfiable;
        return r;
    }
    r.kind = RangeRequest::Kind::Satisfiable;
    r.range = {*first, last};
    return r;
}

std::optional<std::chrono::sys_seconds> parseHttpDate(std::string_view s) {
    // "Sun, 06 Nov 1994 08:49:37 GMT"
    //  0123456789012345678901234567 8
    using namespace std::chrono;
    if (s.size() != 29 || s.substr(3, 2) != ", " || s[7] != ' ' || s[11] != ' ' || s[16] != ' ' ||
        s[19] != ':' || s[22] != ':' || s.substr(25) != " GMT") {
        return std::nullopt;
    }
    static constexpr std::array<std::string_view, 7> kDays = {"Sun", "Mon", "Tue", "Wed",
                                                              "Thu", "Fri", "Sat"};
    static constexpr std::array<std::string_view, 12> kMonths = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (std::ranges::find(kDays, s.substr(0, 3)) == kDays.end()) return std::nullopt;
    // An iterator, not `auto*`: std::array iterators are plain pointers in libstdc++ and
    // libc++ but a class in MSVC's library, so `auto*` doesn't compile there.
    const auto monthIt =  // NOLINT(readability-qualified-auto): see above
        std::ranges::find(kMonths, s.substr(8, 3));
    if (monthIt == kMonths.end()) return std::nullopt;

    int dayNum = 0;
    int yearNum = 0;
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (!parseFixed(s.substr(5, 2), dayNum) || !parseFixed(s.substr(12, 4), yearNum) ||
        !parseFixed(s.substr(17, 2), hh) || !parseFixed(s.substr(20, 2), mm) ||
        !parseFixed(s.substr(23, 2), ss)) {
        return std::nullopt;
    }
    const auto monthNum = static_cast<unsigned>(monthIt - kMonths.begin()) + 1U;
    const year_month_day ymd{year{yearNum}, month{monthNum}, day{static_cast<unsigned>(dayNum)}};
    if (!ymd.ok() || hh > 23 || mm > 59 || ss > 60) return std::nullopt;  // 60: leap second
    return sys_days{ymd} + hours{hh} + minutes{mm} + seconds{std::min(ss, 59)};
}

std::string makeEtag(std::chrono::sys_time<std::chrono::nanoseconds> mtime, std::uint64_t size) {
    const auto appendHex = [](std::string& out, std::uint64_t v) {
        std::array<char, 16> buf{};  // 16 hex digits hold any 64-bit value
        const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v, 16);
        if (ec == std::errc{}) out.append(buf.data(), end);
    };
    std::string tag = "\"";
    appendHex(tag, static_cast<std::uint64_t>(mtime.time_since_epoch().count()));
    tag += '-';
    appendHex(tag, size);
    tag += '"';
    return tag;
}

bool etagMatchesAny(std::string_view ifNoneMatch, std::string_view etag) {
    const auto opaque = [](std::string_view t) {
        t = utils::trimOws(t);
        if (t.starts_with("W/")) t.remove_prefix(2);
        return t;
    };
    const std::string_view ours = opaque(etag);
    std::string_view list = ifNoneMatch;
    while (!list.empty()) {
        const std::size_t comma = list.find(',');
        const std::string_view item = utils::trimOws(list.substr(0, comma));
        if (item == "*" || (!item.empty() && opaque(item) == ours)) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

}  // namespace hs::http
