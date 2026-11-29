#pragma once

// A strict JSON reader (RFC 8259) for untrusted input, e.g. upstream API responses.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace hs::utils {

class JsonValue {
public:
    using Array = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;  // keeps input order

    JsonValue() = default;  // null
    explicit JsonValue(bool b) : v_(b) {}
    explicit JsonValue(double d) : v_(d) {}
    explicit JsonValue(std::string s) : v_(std::move(s)) {}
    explicit JsonValue(Array a) : v_(std::move(a)) {}
    explicit JsonValue(Object o) : v_(std::move(o)) {}

    [[nodiscard]] bool isNull() const noexcept {
        return std::holds_alternative<std::nullptr_t>(v_);
    }
    // Typed access: nullptr when the value has another type, so callers handle
    // unexpected shapes of untrusted data without exceptions.
    [[nodiscard]] const bool* boolean() const noexcept { return std::get_if<bool>(&v_); }
    [[nodiscard]] const double* number() const noexcept { return std::get_if<double>(&v_); }
    [[nodiscard]] const std::string* string() const noexcept {
        return std::get_if<std::string>(&v_);
    }
    [[nodiscard]] const Array* array() const noexcept { return std::get_if<Array>(&v_); }
    [[nodiscard]] const Object* object() const noexcept { return std::get_if<Object>(&v_); }

    /// Member lookup on an object; nullptr if not an object or the key is absent.
    [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept;

    friend bool operator==(const JsonValue&, const JsonValue&) = default;

private:
    std::variant<std::nullptr_t, bool, double, std::string, Array, Object> v_ = nullptr;
};

struct JsonLimits {
    std::size_t maxDepth = 64;  // nested arrays/objects
    std::size_t maxBytes = std::size_t{4} * 1024 * 1024;
};

/// Parses a complete JSON document. Strict: no comments, no trailing commas, no
/// leading zeros, no NaN/Infinity, no raw control characters in strings, no invalid
/// UTF-8, no unpaired surrogates in \u escapes, no duplicate object keys (a classic
/// source of parser disagreement), nothing after the value. Returns nullopt on any
/// error, with a short reason in `error` if given.
[[nodiscard]] std::optional<JsonValue> parseJson(std::string_view text,
                                                 const JsonLimits& limits = {},
                                                 std::string* error = nullptr);

}  // namespace hs::utils
