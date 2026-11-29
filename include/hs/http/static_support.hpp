#pragma once

// Pure helpers behind static file serving: content types, byte ranges, HTTP dates,
// entity tags. No filesystem access, so each is unit-tested in isolation.

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hs::http {

/// Content-Type for a file name by extension (case-insensitive); text types get
/// "; charset=utf-8". Unknown extensions: "application/octet-stream".
[[nodiscard]] std::string_view mimeTypeFor(std::string_view fileName);

struct ByteRange {
    std::uint64_t first = 0;  // inclusive
    std::uint64_t last = 0;   // inclusive
    [[nodiscard]] std::uint64_t length() const noexcept { return last - first + 1; }
};

struct RangeRequest {
    enum class Kind {
        None,           // no usable Range: send the whole representation (200)
        Satisfiable,    // send `range` (206)
        Unsatisfiable,  // 416 with "Content-Range: bytes */<size>"
    };
    Kind kind = Kind::None;
    ByteRange range;
};

/// Interprets a Range header against a representation of `size` bytes (RFC 9110 §14).
/// Supported: one "bytes=" range ("a-b", "a-", "-n"). Multiple ranges, other units and
/// malformed values are ignored (Kind::None), which the RFC permits; the client gets
/// the full body. "a-b" past the end is clipped to the last byte.
[[nodiscard]] RangeRequest parseRange(std::string_view header, std::uint64_t size);

/// Parses an IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT"), the form every modern
/// client sends. The obsolete RFC 850 and asctime forms are not accepted: such a
/// conditional header is ignored, which only costs a full response.
[[nodiscard]] std::optional<std::chrono::sys_seconds> parseHttpDate(std::string_view s);

/// A strong validator built from size and modification time, nginx-style:
/// "<mtime-hex>-<size-hex>".
[[nodiscard]] std::string makeEtag(std::chrono::sys_time<std::chrono::nanoseconds> mtime,
                                   std::uint64_t size);

/// If-None-Match evaluation (weak comparison, "*" matches anything): true -> 304.
[[nodiscard]] bool etagMatchesAny(std::string_view ifNoneMatch, std::string_view etag);

}  // namespace hs::http
