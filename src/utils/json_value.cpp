#include "hs/utils/json_value.hpp"

#include <charconv>
#include <cstdint>

namespace hs::utils {

const JsonValue* JsonValue::find(std::string_view key) const noexcept {
    const Object* obj = object();
    if (obj == nullptr) return nullptr;
    for (const auto& [k, v] : *obj) {
        if (k == key) return &v;
    }
    return nullptr;
}

namespace {

class Parser {
public:
    Parser(std::string_view text, const JsonLimits& limits) : s_(text), limits_(limits) {}

    std::optional<JsonValue> document() {
        if (s_.size() > limits_.maxBytes) return fail("document too large");
        skipWs();
        auto v = value(0);
        if (!v) return std::nullopt;
        skipWs();
        if (pos_ != s_.size()) return fail("trailing characters");
        return v;
    }

    [[nodiscard]] const std::string& error() const noexcept { return error_; }

private:
    std::nullopt_t fail(const char* why) {
        if (error_.empty()) error_ = std::string(why) + " at offset " + std::to_string(pos_);
        return std::nullopt;
    }

    [[nodiscard]] bool atEnd() const { return pos_ >= s_.size(); }
    [[nodiscard]] char peek() const { return s_[pos_]; }

    void skipWs() {
        while (!atEnd() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r'))
            ++pos_;
    }

    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }

    std::optional<JsonValue> value(std::size_t depth) {
        if (atEnd()) return fail("unexpected end");
        switch (peek()) {
            case '{':
                return object(depth + 1);
            case '[':
                return array(depth + 1);
            case '"': {
                auto str = string();
                if (!str) return std::nullopt;
                return JsonValue(std::move(*str));
            }
            case 't':
                return literal("true") ? std::optional(JsonValue(true)) : fail("invalid literal");
            case 'f':
                return literal("false") ? std::optional(JsonValue(false)) : fail("invalid literal");
            case 'n':
                return literal("null") ? std::optional(JsonValue()) : fail("invalid literal");
            default:
                return number();
        }
    }

    std::optional<JsonValue> object(std::size_t depth) {
        if (depth > limits_.maxDepth) return fail("nesting too deep");
        ++pos_;  // '{'
        JsonValue::Object members;
        skipWs();
        if (!atEnd() && peek() == '}') {
            ++pos_;
            return JsonValue(std::move(members));
        }
        for (;;) {
            skipWs();
            if (atEnd() || peek() != '"') return fail("expected object key");
            auto key = string();
            if (!key) return std::nullopt;
            for (const auto& [k, v] : members) {
                if (k == *key) return fail("duplicate object key");
            }
            skipWs();
            if (atEnd() || peek() != ':') return fail("expected ':'");
            ++pos_;
            skipWs();
            auto v = value(depth);
            if (!v) return std::nullopt;
            members.emplace_back(std::move(*key), std::move(*v));
            skipWs();
            if (atEnd()) return fail("unterminated object");
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return JsonValue(std::move(members));
            }
            return fail("expected ',' or '}'");
        }
    }

    std::optional<JsonValue> array(std::size_t depth) {
        if (depth > limits_.maxDepth) return fail("nesting too deep");
        ++pos_;  // '['
        JsonValue::Array items;
        skipWs();
        if (!atEnd() && peek() == ']') {
            ++pos_;
            return JsonValue(std::move(items));
        }
        for (;;) {
            skipWs();
            auto v = value(depth);
            if (!v) return std::nullopt;
            items.push_back(std::move(*v));
            skipWs();
            if (atEnd()) return fail("unterminated array");
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return JsonValue(std::move(items));
            }
            return fail("expected ',' or ']'");
        }
    }

    std::optional<JsonValue> number() {
        // -? (0 | [1-9][0-9]*) (. [0-9]+)? ([eE] [+-]? [0-9]+)?   checked before converting,
        // because from_chars alone would accept forms JSON doesn't ("1.", ".5", "+1").
        const std::size_t start = pos_;
        const auto digits = [&] {
            const std::size_t from = pos_;
            while (!atEnd() && peek() >= '0' && peek() <= '9') ++pos_;
            return pos_ - from;
        };
        if (!atEnd() && peek() == '-') ++pos_;
        if (atEnd()) return fail("invalid number");
        if (peek() == '0') {
            ++pos_;
        } else if (digits() == 0) {
            return fail("invalid value");
        }
        if (!atEnd() && peek() == '.') {
            ++pos_;
            if (digits() == 0) return fail("invalid number");
        }
        if (!atEnd() && (peek() == 'e' || peek() == 'E')) {
            ++pos_;
            if (!atEnd() && (peek() == '+' || peek() == '-')) ++pos_;
            if (digits() == 0) return fail("invalid number");
        }
        double d = 0;
        const char* first = s_.data() + start;
        const char* last = s_.data() + pos_;
        const auto [end, ec] = std::from_chars(first, last, d);
        if (ec != std::errc{} || end != last) return fail("number out of range");
        return JsonValue(d);
    }

    static void appendUtf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    std::optional<std::uint32_t> hex4() {
        if (s_.size() - pos_ < 4) return std::nullopt;
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4U;
            if (c >= '0' && c <= '9') {
                v |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return std::nullopt;
            }
        }
        return v;
    }

    // Length of a valid UTF-8 sequence at pos_, or 0.
    [[nodiscard]] std::size_t utf8Length() const {
        const auto b = [&](std::size_t k) { return static_cast<unsigned char>(s_[pos_ + k]); };
        const auto cont = [&](std::size_t k) {
            return pos_ + k < s_.size() && (b(k) & 0xC0) == 0x80;
        };
        const unsigned b0 = b(0);
        if (b0 >= 0xC2 && b0 <= 0xDF) return cont(1) ? 2 : 0;
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (!cont(1) || !cont(2)) return 0;
            if ((b0 == 0xE0 && b(1) < 0xA0) || (b0 == 0xED && b(1) > 0x9F)) return 0;
            return 3;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (!cont(1) || !cont(2) || !cont(3)) return 0;
            if ((b0 == 0xF0 && b(1) < 0x90) || (b0 == 0xF4 && b(1) > 0x8F)) return 0;
            return 4;
        }
        return 0;
    }

    std::optional<std::string> string() {
        ++pos_;  // opening quote
        std::string out;
        for (;;) {
            if (atEnd()) return fail("unterminated string");
            const auto c = static_cast<unsigned char>(peek());
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (c < 0x20) return fail("control character in string");
            if (c >= 0x80) {
                const std::size_t len = utf8Length();
                if (len == 0) return fail("invalid UTF-8");
                out.append(s_.substr(pos_, len));
                pos_ += len;
                continue;
            }
            if (c != '\\') {
                out += static_cast<char>(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (atEnd()) return fail("unterminated escape");
            const char e = s_[pos_++];
            switch (e) {
                case '"':
                    out += '"';
                    break;
                case '\\':
                    out += '\\';
                    break;
                case '/':
                    out += '/';
                    break;
                case 'b':
                    out += '\b';
                    break;
                case 'f':
                    out += '\f';
                    break;
                case 'n':
                    out += '\n';
                    break;
                case 'r':
                    out += '\r';
                    break;
                case 't':
                    out += '\t';
                    break;
                case 'u': {
                    auto cp = hex4();
                    if (!cp) return fail("invalid \\u escape");
                    if (*cp >= 0xDC00 && *cp <= 0xDFFF) return fail("unpaired surrogate");
                    if (*cp >= 0xD800 && *cp <= 0xDBFF) {
                        if (s_.substr(pos_, 2) != "\\u") return fail("unpaired surrogate");
                        pos_ += 2;
                        auto low = hex4();
                        if (!low || *low < 0xDC00 || *low > 0xDFFF)
                            return fail("unpaired surrogate");
                        *cp = 0x10000 + ((*cp - 0xD800) << 10U) + (*low - 0xDC00);
                    }
                    appendUtf8(out, *cp);
                    break;
                }
                default:
                    return fail("invalid escape");
            }
        }
    }

    std::string_view s_;
    JsonLimits limits_;  // a copy: the parser never outlives the call, but this keeps it simple
    std::size_t pos_ = 0;
    std::string error_;
};

}  // namespace

std::optional<JsonValue> parseJson(std::string_view text, const JsonLimits& limits,
                                   std::string* error) {
    Parser p(text, limits);
    auto v = p.document();
    if (!v && error != nullptr) *error = p.error();
    return v;
}

}  // namespace hs::utils
