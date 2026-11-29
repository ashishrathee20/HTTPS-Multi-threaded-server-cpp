#include "hs/security/password.hpp"

#include <gtest/gtest.h>

#include <set>
#include <stdexcept>
#include <string>

namespace hs::security {
namespace {

// The minimum count keeps the suite fast; production uses kDefaultIterations.
const PasswordHasher& hasher() {
    static const PasswordHasher h(PasswordHasher::kMinimumIterations);
    return h;
}

// Computed independently with Python's hashlib.pbkdf2_hmac (password "correct horse
// battery staple", salt 00..0f, 210000 iterations), in the format the legacy server
// wrote to users.txt. Verifying it proves existing accounts keep working.
constexpr const char* kLegacyHash =
    "pbkdf2-sha256$210000$000102030405060708090a0b0c0d0e0f$"
    "18465cade096c185b5f60765891fca3f74477e23fd9b6fc88faf7831a91753ac";

TEST(PasswordHasher, VerifiesAHashProducedByAnotherImplementation) {
    EXPECT_TRUE(hasher().verify("correct horse battery staple", kLegacyHash));
    EXPECT_FALSE(hasher().verify("correct horse battery stapl", kLegacyHash));
    EXPECT_FALSE(hasher().verify("", kLegacyHash));
}

TEST(PasswordHasher, HashThenVerifyWithFreshSalts) {
    const std::string a = hasher().hash("s3cret!");
    const std::string b = hasher().hash("s3cret!");
    EXPECT_NE(a, b) << "salts must differ";
    EXPECT_TRUE(PasswordHasher::isHash(a));
    EXPECT_TRUE(a.starts_with("pbkdf2-sha256$210000$"));
    EXPECT_TRUE(hasher().verify("s3cret!", a));
    EXPECT_TRUE(hasher().verify("s3cret!", b));
    EXPECT_FALSE(hasher().verify("S3cret!", a));
}

TEST(PasswordHasher, RejectsMalformedStoredValues) {
    for (const char* bad :
         {"", "plaintext", "pbkdf2-sha256$", "pbkdf2-sha256$abc$00$00", "pbkdf2-sha256$0$0011$0011",
          "pbkdf2-sha256$-5$0011$0011",
          "pbkdf2-sha256$99999999999$0011$0011",  // absurd cost: refuse, don't hang
          "pbkdf2-sha256$1000$zz$0011", "pbkdf2-sha256$1000$0011$abc", "sha1$1000$0011$0011"}) {
        EXPECT_FALSE(hasher().verify("anything", bad)) << bad;
    }
}

TEST(PasswordHasher, UnknownUsersCostAVerificationAndFail) {
    EXPECT_FALSE(hasher().verifyUnknownUser("whatever"));
    EXPECT_FALSE(hasher().verifyUnknownUser(""));
}

TEST(PasswordHasher, FlagsWeakerHashesForRehash) {
    const PasswordHasher strong;  // default iterations
    EXPECT_TRUE(strong.needsRehash(kLegacyHash));
    EXPECT_FALSE(hasher().needsRehash(kLegacyHash));
    EXPECT_TRUE(hasher().needsRehash("garbage"));
}

TEST(PasswordHasher, RefusesUnsafeIterationCounts) {
    EXPECT_THROW(PasswordHasher(1000), std::invalid_argument);
}

TEST(RandomToken, IsHexOfTheRequestedLengthAndUnique) {
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        const std::string t = randomToken(32);
        ASSERT_EQ(t.size(), 64U);
        ASSERT_EQ(t.find_first_not_of("0123456789abcdef"), std::string::npos);
        ASSERT_TRUE(seen.insert(t).second) << "repeated token";
    }
}

TEST(ConstantTimeEquals, ComparesContentAndLength) {
    EXPECT_TRUE(constantTimeEquals("abc", "abc"));
    EXPECT_FALSE(constantTimeEquals("abc", "abd"));
    EXPECT_FALSE(constantTimeEquals("abc", "abcd"));
    EXPECT_TRUE(constantTimeEquals("", ""));
}

}  // namespace
}  // namespace hs::security
