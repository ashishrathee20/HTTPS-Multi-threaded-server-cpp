#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hs::utils {

// A small streaming JSON writer that always produces valid, compact JSON.
//
//     JsonWriter w;
//     w.beginObject().key("id").value(42).key("tags").beginArray().value("a").endArray().endObject();
//     w.str();  // {"id":42,"tags":["a"]}
//
// Guarantees:
//   - strings are escaped per RFC 8259; control characters become \u00XX;
//   - '<', '>', '&', U+2028 and U+2029 are escaped too, so the output is safe to embed
//     in an HTML <script> block (no "</script>" breakout, no JS line terminators);
//   - invalid UTF-8 is replaced with U+FFFD instead of producing invalid JSON;
//   - NaN and infinity throw std::invalid_argument (JSON has no representation);
//   - structural misuse (a value where a key is required, unbalanced end*, reading
//     str() before the document is complete) throws std::logic_error.
//
// Doubles use the shortest representation that round-trips (std::to_chars).
class JsonWriter {
public:
    JsonWriter& beginObject();
    JsonWriter& endObject();
    JsonWriter& beginArray();
    JsonWriter& endArray();
    JsonWriter& key(std::string_view name);

    JsonWriter& value(std::string_view s);
    JsonWriter& value(const char* s) { return value(std::string_view(s)); }
    JsonWriter& value(bool b);
    JsonWriter& value(std::int64_t n);
    JsonWriter& value(std::uint64_t n);
    JsonWriter& value(int n) { return value(static_cast<std::int64_t>(n)); }
    JsonWriter& value(double d);
    JsonWriter& null();

    /// The finished document. Throws if a container is still open or nothing was written.
    [[nodiscard]] const std::string& str() const;

private:
    enum class Frame { Object, Array };

    void beforeValue();
    void writeString(std::string_view s);

    std::string out_;
    std::vector<Frame> stack_;
    std::vector<bool> hasItems_;  // parallel to stack_
    bool expectingValueForKey_ = false;
    bool done_ = false;
};

/// Escapes `s` as the contents of a JSON string (without the surrounding quotes).
[[nodiscard]] std::string jsonEscape(std::string_view s);

}  // namespace hs::utils
