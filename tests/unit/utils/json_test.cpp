#include "hs/utils/json.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace hs::utils {
namespace {

TEST(JsonWriter, WritesNestedStructuresWithCorrectCommas) {
    JsonWriter w;
    w.beginObject()
        .key("id")
        .value(42)
        .key("name")
        .value("Ada")
        .key("tags")
        .beginArray()
        .value("a")
        .value("b")
        .beginArray()
        .endArray()
        .endArray()
        .key("empty")
        .beginObject()
        .endObject()
        .key("ok")
        .value(true)
        .key("none")
        .null()
        .endObject();
    EXPECT_EQ(w.str(),
              R"({"id":42,"name":"Ada","tags":["a","b",[]],"empty":{},"ok":true,"none":null})");
}

TEST(JsonWriter, TopLevelScalarsAreDocumentsToo) {
    JsonWriter s;
    s.value("x");
    EXPECT_EQ(s.str(), "\"x\"");
    JsonWriter n;
    n.null();
    EXPECT_EQ(n.str(), "null");
}

TEST(JsonWriter, IntegersCoverTheFullRange) {
    JsonWriter w;
    w.beginArray()
        .value(std::numeric_limits<std::int64_t>::min())
        .value(std::numeric_limits<std::uint64_t>::max())
        .value(0)
        .endArray();
    EXPECT_EQ(w.str(), "[-9223372036854775808,18446744073709551615,0]");
}

TEST(JsonWriter, DoublesUseTheShortestRoundTripForm) {
    JsonWriter w;
    w.beginArray().value(0.1).value(-0.0).value(3.0).value(1e300).value(2.5e-8).endArray();
    EXPECT_EQ(w.str(), "[0.1,-0,3,1e+300,2.5e-08]");
}

TEST(JsonWriter, NonFiniteNumbersAreRejected) {
    JsonWriter w;
    w.beginArray();
    EXPECT_THROW(w.value(std::numeric_limits<double>::quiet_NaN()), std::invalid_argument);
    EXPECT_THROW(w.value(std::numeric_limits<double>::infinity()), std::invalid_argument);
}

TEST(JsonWriter, MisuseIsAnError) {
    {
        JsonWriter w;
        w.beginObject();
        EXPECT_THROW(w.value(1), std::logic_error) << "value without a key";
    }
    {
        JsonWriter w;
        w.beginArray();
        EXPECT_THROW(w.key("k"), std::logic_error) << "key inside an array";
        EXPECT_THROW(w.endObject(), std::logic_error) << "mismatched end";
        EXPECT_THROW((void)w.str(), std::logic_error) << "incomplete document";
    }
    {
        JsonWriter w;
        w.beginObject().key("a");
        EXPECT_THROW(w.key("b"), std::logic_error) << "two keys in a row";
        EXPECT_THROW(w.endObject(), std::logic_error) << "dangling key";
    }
    {
        JsonWriter w;
        w.value(1);
        EXPECT_THROW(w.value(2), std::logic_error) << "second top-level value";
    }
    EXPECT_THROW((void)JsonWriter().str(), std::logic_error);
}

TEST(JsonEscape, EscapesQuotesBackslashesAndControls) {
    EXPECT_EQ(jsonEscape("a\"b\\c"), R"(a\"b\\c)");
    EXPECT_EQ(jsonEscape("\n\r\t\b\f"), R"(\n\r\t\b\f)");
    EXPECT_EQ(jsonEscape(std::string("\x01\x1f\x7f\0", 4)), "\\u0001\\u001f\\u007f\\u0000");
}

TEST(JsonEscape, IsSafeInsideAnHtmlScriptBlock) {
    EXPECT_EQ(jsonEscape("</script><b>&"), "\\u003c/script\\u003e\\u003cb\\u003e\\u0026");
    EXPECT_EQ(jsonEscape("a\xE2\x80\xA8z\xE2\x80\xA9"), "a\\u2028z\\u2029");
}

TEST(JsonEscape, KeepsValidUtf8AndReplacesInvalidBytes) {
    EXPECT_EQ(jsonEscape("caf\xC3\xA9 \xE2\x82\xB9 \xF0\x9F\x98\x80"),
              "caf\xC3\xA9 \xE2\x82\xB9 \xF0\x9F\x98\x80");
    const std::string fffd = "\xEF\xBF\xBD";
    EXPECT_EQ(jsonEscape("a\xFFz"), "a" + fffd + "z");                     // never valid
    EXPECT_EQ(jsonEscape("\xC3"), fffd);                                   // truncated
    EXPECT_EQ(jsonEscape("\xC0\xAF"), fffd + fffd);                        // overlong '/'
    EXPECT_EQ(jsonEscape("\xED\xA0\x80"), fffd + fffd + fffd);             // UTF-16 surrogate
    EXPECT_EQ(jsonEscape("\xF4\x90\x80\x80"), fffd + fffd + fffd + fffd);  // > U+10FFFF
}

}  // namespace
}  // namespace hs::utils
