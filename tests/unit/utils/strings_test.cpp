#include "hs/utils/strings.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

using namespace std::string_literals;
using namespace std::string_view_literals;

namespace hs::utils {
namespace {

// ---- case handling ---------------------------------------------------------

TEST(AsciiLower, OnlyChangesAsciiUppercase) {
    EXPECT_EQ(asciiLower('A'), 'a');
    EXPECT_EQ(asciiLower('Z'), 'z');
    EXPECT_EQ(asciiLower('a'), 'a');
    EXPECT_EQ(asciiLower('0'), '0');
    EXPECT_EQ(asciiLower('['), '[');        // byte after 'Z'
    EXPECT_EQ(asciiLower('@'), '@');        // byte before 'A'
    EXPECT_EQ(asciiLower('\xC3'), '\xC3');  // non-ASCII byte untouched
}

TEST(ToLowerAscii, LowercasesWholeString) {
    EXPECT_EQ(toLowerAscii("Content-Length"), "content-length");
    EXPECT_EQ(toLowerAscii(""), "");
}

TEST(Iequals, MatchesHeaderNamesCaseInsensitively) {
    EXPECT_TRUE(iequals("Content-Length", "content-length"));
    EXPECT_TRUE(iequals("TRANSFER-ENCODING", "transfer-encoding"));
    EXPECT_TRUE(iequals("", ""));
}

TEST(Iequals, RejectsDifferentLengthsAndNearMisses) {
    EXPECT_FALSE(iequals("Content-Length", "Content-Lengt"));
    EXPECT_FALSE(iequals("Content-Length", "Content_Length"));
    // '[' (0x5B) and '{' (0x7B) differ by 0x20 like case pairs; must not compare equal.
    EXPECT_FALSE(iequals("[", "{"));
}

// ---- whitespace ------------------------------------------------------------

TEST(TrimOws, StripsSpacesAndTabs) {
    EXPECT_EQ(trimOws("  value\t "), "value");
    EXPECT_EQ(trimOws("\t\t"), "");
    EXPECT_EQ(trimOws(""), "");
    EXPECT_EQ(trimOws("a b"), "a b");  // interior whitespace kept
}

TEST(TrimOws, DoesNotStripCrOrLf) {
    // CR/LF are framing bytes; trimming them would hide malformed input.
    EXPECT_EQ(trimOws("value\r"), "value\r");
    EXPECT_EQ(trimOws("\nvalue"), "\nvalue");
}

// ---- tokens ----------------------------------------------------------------

TEST(IsToken, AcceptsMethodsAndFieldNames) {
    EXPECT_TRUE(isToken("GET"));
    EXPECT_TRUE(isToken("Content-Type"));
    EXPECT_TRUE(isToken("X-Custom_Header.v2"));
    EXPECT_TRUE(isToken("!#$%&'*+-.^_`|~"));
}

TEST(IsToken, RejectsSeparatorsWhitespaceAndControls) {
    EXPECT_FALSE(isToken(""));
    EXPECT_FALSE(isToken("Content Length"));  // space (smuggling vector: "Content-Length :")
    EXPECT_FALSE(isToken("Host:"));
    EXPECT_FALSE(isToken("a\tb"));
    EXPECT_FALSE(isToken("a\rb"));
    EXPECT_FALSE(isToken("\"quoted\""));
    EXPECT_FALSE(isToken("a(b)"));
    EXPECT_FALSE(isToken("caf\xC3\xA9"));  // non-ASCII
    EXPECT_FALSE(isToken("a\0b"sv));       // embedded NUL
}

// ---- percent decoding ------------------------------------------------------

TEST(PercentDecode, DecodesValidEscapes) {
    EXPECT_EQ(percentDecode("hello%20world"), "hello world");
    EXPECT_EQ(percentDecode("%2F%2f"), "//");  // both hex cases
    EXPECT_EQ(percentDecode("%C3%A9"), "\xC3\xA9");
    EXPECT_EQ(percentDecode(""), "");
    EXPECT_EQ(percentDecode("plain"), "plain");
}

TEST(PercentDecode, LeavesPlusAlone) {
    EXPECT_EQ(percentDecode("a+b"), "a+b");
}

TEST(PercentDecode, RejectsMalformedEscapes) {
    EXPECT_FALSE(percentDecode("%").has_value());
    EXPECT_FALSE(percentDecode("%4").has_value());
    EXPECT_FALSE(percentDecode("abc%").has_value());
    EXPECT_FALSE(percentDecode("%G0").has_value());
    EXPECT_FALSE(percentDecode("%0G").has_value());
    EXPECT_FALSE(percentDecode("%%20").has_value());
}

TEST(PercentDecode, RejectsNulEncodedOrLiteral) {
    EXPECT_FALSE(percentDecode("file.txt%00.png").has_value());
    EXPECT_FALSE(percentDecode("a\0b"sv).has_value());
}

TEST(PercentDecode, DecodesTraversalSequencesWithoutJudgingThem) {
    // Decoding is not validation: path safety is PathGuard's job (Phase 7).
    EXPECT_EQ(percentDecode("%2e%2e%2fetc"), "../etc");
}

TEST(FormDecode, TreatsPlusAsSpace) {
    EXPECT_EQ(formDecode("a+b%2Bc"), "a b+c");
    EXPECT_FALSE(formDecode("bad%zz").has_value());
}

}  // namespace
}  // namespace hs::utils
