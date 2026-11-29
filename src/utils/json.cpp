#include "hs/utils/json.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace hs::utils {

namespace {

constexpr std::string_view kReplacement = "\xEF\xBF\xBD";  // U+FFFD

void appendUnicodeEscape(std::string& out, unsigned code) {
    constexpr std::string_view kHex = "0123456789abcdef";
    out += "\\u";
    out += kHex[(code >> 12) & 0xF];
    out += kHex[(code >> 8) & 0xF];
    out += kHex[(code >> 4) & 0xF];
    out += kHex[code & 0xF];
}

// Length of the valid UTF-8 sequence starting at s[i], or 0 if it's invalid
// (overlong forms, surrogates and code points above U+10FFFF are invalid).
std::size_t validUtf8Length(std::string_view s, std::size_t i) {
    const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned b0 = byte(i);
    const auto cont = [&](std::size_t k) { return k < s.size() && (byte(k) & 0xC0) == 0x80; };
    if (b0 < 0x80) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) return cont(i + 1) ? 2 : 0;
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (!cont(i + 1) || !cont(i + 2)) return 0;
        const unsigned b1 = byte(i + 1);
        if (b0 == 0xE0 && b1 < 0xA0) return 0;  // overlong
        if (b0 == 0xED && b1 > 0x9F) return 0;  // UTF-16 surrogate
        return 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3)) return 0;
        const unsigned b1 = byte(i + 1);
        if (b0 == 0xF0 && b1 < 0x90) return 0;  // overlong
        if (b0 == 0xF4 && b1 > 0x8F) return 0;  // above U+10FFFF
        return 4;
    }
    return 0;
}

void escapeInto(std::string& out, std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80) {
            const std::size_t len = validUtf8Length(s, i);
            if (len == 0) {
                out += kReplacement;
                ++i;
                continue;
            }
            // U+2028 / U+2029 (E2 80 A8 / E2 80 A9) are line terminators in JavaScript.
            if (len == 3 && c == 0xE2 && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
                 static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
                appendUnicodeEscape(
                    out, static_cast<unsigned char>(s[i + 2]) == 0xA8 ? 0x2028U : 0x2029U);
            } else {
                out.append(s.substr(i, len));
            }
            i += len;
            continue;
        }
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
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
            case '<':
            case '>':
            case '&':
                appendUnicodeEscape(out, c);
                break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    appendUnicodeEscape(out, c);
                } else {
                    out += static_cast<char>(c);
                }
        }
        ++i;
    }
}

}  // namespace

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    escapeInto(out, s);
    return out;
}

void JsonWriter::beforeValue() {
    if (done_) throw std::logic_error("JsonWriter: document is already complete");
    if (stack_.empty()) return;  // top-level value
    if (stack_.back() == Frame::Object) {
        if (!expectingValueForKey_)
            throw std::logic_error("JsonWriter: object value without a key");
        expectingValueForKey_ = false;
        return;
    }
    if (hasItems_.back()) out_ += ',';
    hasItems_.back() = true;
}

JsonWriter& JsonWriter::beginObject() {
    beforeValue();
    out_ += '{';
    stack_.push_back(Frame::Object);
    hasItems_.push_back(false);
    return *this;
}

JsonWriter& JsonWriter::endObject() {
    if (stack_.empty() || stack_.back() != Frame::Object || expectingValueForKey_) {
        throw std::logic_error("JsonWriter: endObject without a matching beginObject");
    }
    out_ += '}';
    stack_.pop_back();
    hasItems_.pop_back();
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::beginArray() {
    beforeValue();
    out_ += '[';
    stack_.push_back(Frame::Array);
    hasItems_.push_back(false);
    return *this;
}

JsonWriter& JsonWriter::endArray() {
    if (stack_.empty() || stack_.back() != Frame::Array) {
        throw std::logic_error("JsonWriter: endArray without a matching beginArray");
    }
    out_ += ']';
    stack_.pop_back();
    hasItems_.pop_back();
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view name) {
    if (stack_.empty() || stack_.back() != Frame::Object || expectingValueForKey_) {
        throw std::logic_error("JsonWriter: key outside an object, or two keys in a row");
    }
    if (hasItems_.back()) out_ += ',';
    hasItems_.back() = true;
    writeString(name);
    out_ += ':';
    expectingValueForKey_ = true;
    return *this;
}

void JsonWriter::writeString(std::string_view s) {
    out_ += '"';
    escapeInto(out_, s);
    out_ += '"';
}

JsonWriter& JsonWriter::value(std::string_view s) {
    beforeValue();
    writeString(s);
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::value(bool b) {
    beforeValue();
    out_ += b ? "true" : "false";
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::value(std::int64_t n) {
    beforeValue();
    out_ += std::to_string(n);
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::value(std::uint64_t n) {
    beforeValue();
    out_ += std::to_string(n);
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::value(double d) {
    if (!std::isfinite(d)) throw std::invalid_argument("JsonWriter: NaN/infinity is not JSON");
    beforeValue();
    std::array<char, 32> buf{};
    const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), d);
    if (ec != std::errc{}) throw std::runtime_error("JsonWriter: cannot format number");
    out_.append(buf.data(), end);
    if (stack_.empty()) done_ = true;
    return *this;
}

JsonWriter& JsonWriter::null() {
    beforeValue();
    out_ += "null";
    if (stack_.empty()) done_ = true;
    return *this;
}

const std::string& JsonWriter::str() const {
    if (!done_) throw std::logic_error("JsonWriter: document is incomplete");
    return out_;
}

}  // namespace hs::utils
