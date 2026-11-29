#include "hs/utils/json_value.hpp"

#include "hs/utils/json.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

namespace hs::utils {
namespace {

JsonValue parseOk(std::string_view text) {
    std::string error;
    auto v = parseJson(text, {}, &error);
    EXPECT_TRUE(v.has_value()) << text << " -> " << error;
    return v.value_or(JsonValue());
}

// Dereferences a typed accessor, failing the test (by throwing) instead of crashing
// on nullptr if the parser ever returned an unexpected shape.
template <class T>
const T& must(const T* p) {
    if (p == nullptr) throw std::runtime_error("unexpected JSON shape");
    return *p;
}

TEST(JsonParse, ReadsEveryValueType) {
    const JsonValue v = parseOk(R"( {"n":null,"t":true,"f":false,"i":-12,"d":3.5e2,
                                      "s":"x","a":[1,[2],{}],"o":{"k":"v"}} )");
    ASSERT_NE(v.object(), nullptr);
    EXPECT_TRUE(must(v.find("n")).isNull());
    EXPECT_EQ(must(must(v.find("t")).boolean()), true);
    EXPECT_EQ(must(must(v.find("f")).boolean()), false);
    EXPECT_EQ(must(must(v.find("i")).number()), -12.0);
    EXPECT_EQ(must(must(v.find("d")).number()), 350.0);
    EXPECT_EQ(must(must(v.find("s")).string()), "x");
    EXPECT_EQ(must(must(v.find("a")).array()).size(), 3U);
    EXPECT_EQ(must(must(must(v.find("o")).find("k")).string()), "v");
    EXPECT_EQ(v.find("missing"), nullptr);
    EXPECT_EQ(must(v.find("s")).number(), nullptr) << "wrong-type access is nullptr, not UB";
}

TEST(JsonParse, DecodesEscapesIncludingSurrogatePairs) {
    EXPECT_EQ(must(parseOk(R"("a\"b\\c\/d\b\f\n\r\t")").string()), "a\"b\\c/d\b\f\n\r\t");
    EXPECT_EQ(must(parseOk(R"("\u00e9\u20b9")").string()), "\xC3\xA9\xE2\x82\xB9");
    EXPECT_EQ(must(parseOk(R"("\ud83d\ude00")").string()), "\xF0\x9F\x98\x80");  // U+1F600
    EXPECT_EQ(must(parseOk("\"caf\xC3\xA9\"").string()), "caf\xC3\xA9");         // raw UTF-8
}

// Escaped literals on purpose: each byte of these inputs matters.
// NOLINTBEGIN(modernize-raw-string-literal)
TEST(JsonParse, RejectsWhatRfc8259Forbids) {
    for (const char* bad : {"",
                            " ",
                            "{",
                            "[1,]",
                            "{\"a\":1,}",
                            "[01]",
                            "[1.]",
                            "[.5]",
                            "[+1]",
                            "[1e]",
                            "[NaN]",
                            "[Infinity]",
                            "[1e400]",
                            "{a:1}",
                            "{'a':1}",
                            "{\"a\" 1}",
                            "[1 2]",
                            "true false",
                            "nul",
                            "[\"unterminated]",
                            "\"\\x\"",
                            "\"\\u12\"",
                            "\"\\ud800\"",         // lone high surrogate
                            "\"\\udc00\"",         // lone low surrogate
                            "\"\\ud800\\u0041\"",  // high surrogate + non-surrogate
                            "// comment\n1",
                            "[1] trailing"}) {
        EXPECT_FALSE(parseJson(bad).has_value()) << bad;
    }
    EXPECT_FALSE(parseJson(std::string("\"a\x01"
                                       "b\""))
                     .has_value())
        << "raw control char";
    EXPECT_FALSE(parseJson("\"\xFF\"").has_value()) << "invalid UTF-8";
    EXPECT_FALSE(parseJson("\"\xC0\xAF\"").has_value()) << "overlong UTF-8";
}

// NOLINTEND(modernize-raw-string-literal)

TEST(JsonParse, RejectsDuplicateKeys) {
    // Two parsers can disagree about which duplicate wins; refusing removes the ambiguity.
    std::string error;
    EXPECT_FALSE(parseJson(R"({"role":"user","role":"admin"})", {}, &error).has_value());
    EXPECT_NE(error.find("duplicate"), std::string::npos) << error;
}

TEST(JsonParse, EnforcesDepthAndSizeLimits) {
    const std::string deep = std::string(100, '[') + std::string(100, ']');
    EXPECT_FALSE(parseJson(deep).has_value());
    EXPECT_TRUE(parseJson(deep, {.maxDepth = 128}).has_value());
    const std::string big = "\"" + std::string(2000, 'x') + "\"";
    EXPECT_FALSE(parseJson(big, {.maxBytes = 1000}).has_value());
}

TEST(JsonParse, RoundTripsThroughTheWriter) {
    const std::string original =
        R"({"name":"Diwali \u2014 \"lights\"","when":"2024-11-01","n":[1,2.5,-3e-7],"ok":true,"x":null})";
    const JsonValue first = parseOk(original);
    JsonWriter w;
    w.beginObject()
        .key("name")
        .value(must(must(first.find("name")).string()))
        .key("when")
        .value(must(must(first.find("when")).string()))
        .key("n")
        .beginArray();
    for (const auto& n : must(must(first.find("n")).array())) w.value(must(n.number()));
    w.endArray()
        .key("ok")
        .value(must(must(first.find("ok")).boolean()))
        .key("x")
        .null()
        .endObject();
    EXPECT_EQ(parseOk(w.str()), first);
}

}  // namespace
}  // namespace hs::utils
