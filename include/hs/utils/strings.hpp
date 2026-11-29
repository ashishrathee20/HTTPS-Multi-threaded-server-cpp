#pragma once

// ASCII / HTTP string helpers.
//
// HTTP syntax (RFC 9110 / 9112) is defined over ASCII octets, so everything here is
// deliberately locale-independent: std::tolower/std::isalpha depend on the C locale,
// are slower, and have undefined behaviour for negative char values.

#include <optional>
#include <string>
#include <string_view>

namespace hs::utils {

/// Lowercase one ASCII letter; any other byte is returned unchanged.
[[nodiscard]] constexpr char asciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

/// Copy of `s` with ASCII letters lowercased.
[[nodiscard]] std::string toLowerAscii(std::string_view s);

/// Case-insensitive ASCII comparison (HTTP field names are case-insensitive).
[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept;

/// Remove leading/trailing optional whitespace (SP and HTAB only, RFC 9110 "OWS").
/// CR and LF are *not* stripped: they are framing characters, and a parser that
/// silently trims them hides malformed input.
[[nodiscard]] std::string_view trimOws(std::string_view s) noexcept;

/// RFC 9110 "tchar": the characters allowed in a token (methods, field names).
[[nodiscard]] constexpr bool isTokenChar(char c) noexcept {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

/// True if `s` is a non-empty RFC 9110 token.
[[nodiscard]] bool isToken(std::string_view s) noexcept;

/// Decode %XX escapes in a URI path or query component (RFC 3986).
///
/// Strict on purpose; returns std::nullopt for:
///   - a '%' not followed by two hex digits,
///   - a decoded or literal NUL byte (NUL in a path is a classic filesystem bypass).
/// '+' is left unchanged: it only means "space" in form encoding, see formDecode().
[[nodiscard]] std::optional<std::string> percentDecode(std::string_view s);

/// Decode an application/x-www-form-urlencoded name or value:
/// '+' becomes a space, then the same rules as percentDecode() apply.
[[nodiscard]] std::optional<std::string> formDecode(std::string_view s);

/// Percent-encodes everything except RFC 3986 unreserved characters (A-Z a-z 0-9 - . _ ~),
/// so the result is safe as a single path segment or query value.
[[nodiscard]] std::string percentEncode(std::string_view s);

/// Escapes & < > " ' for HTML text and attribute values.
[[nodiscard]] std::string htmlEscape(std::string_view s);

}  // namespace hs::utils
