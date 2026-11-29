#include "hs/security/password.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <charconv>
#include <optional>
#include <stdexcept>
#include <vector>

namespace hs::security {

namespace {

constexpr std::string_view kPrefix = "pbkdf2-sha256$";
constexpr std::size_t kSaltBytes = 16;
constexpr std::size_t kHashBytes = 32;
constexpr int kMaxIterations = 10'000'000;  // refuse absurd values from a tampered file

std::string toHex(const unsigned char* data, std::size_t len) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        out += kDigits[data[i] >> 4U];   // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        out += kDigits[data[i] & 0xFU];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
    return out;
}

std::optional<std::vector<unsigned char>> fromHex(std::string_view hex) {
    if (hex.empty() || hex.size() % 2 != 0) return std::nullopt;
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<unsigned char> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return out;
}

struct Parsed {
    int iterations = 0;
    std::vector<unsigned char> salt;
    std::vector<unsigned char> hash;
};

std::optional<Parsed> parse(std::string_view stored) {
    if (!stored.starts_with(kPrefix)) return std::nullopt;
    stored.remove_prefix(kPrefix.size());
    const std::size_t d1 = stored.find('$');
    if (d1 == std::string_view::npos) return std::nullopt;
    const std::size_t d2 = stored.find('$', d1 + 1);
    if (d2 == std::string_view::npos) return std::nullopt;

    Parsed p;
    const std::string_view iter = stored.substr(0, d1);
    const auto [end, ec] = std::from_chars(iter.data(), iter.data() + iter.size(), p.iterations);
    if (ec != std::errc{} || end != iter.data() + iter.size() || p.iterations <= 0 ||
        p.iterations > kMaxIterations) {
        return std::nullopt;
    }
    auto salt = fromHex(stored.substr(d1 + 1, d2 - d1 - 1));
    auto hash = fromHex(stored.substr(d2 + 1));
    if (!salt || !hash || hash->size() > 64) return std::nullopt;
    p.salt = std::move(*salt);
    p.hash = std::move(*hash);
    return p;
}

bool pbkdf2(std::string_view password, const std::vector<unsigned char>& salt, int iterations,
            unsigned char* out, std::size_t outLen) {
    return PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(),
                             static_cast<int>(salt.size()), iterations, EVP_sha256(),
                             static_cast<int>(outLen), out) == 1;
}

void randomBytes(unsigned char* out, std::size_t len) {
    if (RAND_bytes(out, static_cast<int>(len)) != 1) throw std::runtime_error("CSPRNG failure");
}

}  // namespace

PasswordHasher::PasswordHasher(int iterations) : iterations_(iterations) {
    if (iterations < kMinimumIterations || iterations > kMaxIterations) {
        throw std::invalid_argument("PBKDF2 iteration count out of range");
    }
    dummy_ = hash(randomToken(16));
}

std::string PasswordHasher::hash(std::string_view password) const {
    std::vector<unsigned char> salt(kSaltBytes);
    randomBytes(salt.data(), salt.size());
    std::array<unsigned char, kHashBytes> out{};
    if (!pbkdf2(password, salt, iterations_, out.data(), out.size())) {
        throw std::runtime_error("PBKDF2 failed");
    }
    return std::string(kPrefix) + std::to_string(iterations_) + "$" +
           toHex(salt.data(), salt.size()) + "$" + toHex(out.data(), out.size());
}

bool PasswordHasher::verify(std::string_view password, std::string_view stored) {
    const auto p = parse(stored);
    if (!p) return false;
    std::array<unsigned char, 64> actual{};
    if (!pbkdf2(password, p->salt, p->iterations, actual.data(), p->hash.size())) return false;
    return CRYPTO_memcmp(actual.data(), p->hash.data(), p->hash.size()) == 0;
}

bool PasswordHasher::verifyUnknownUser(std::string_view password) const {
    (void)verify(password, dummy_);  // same cost as a real check; the result is irrelevant
    return false;
}

bool PasswordHasher::needsRehash(std::string_view stored) const {
    const auto p = parse(stored);
    return !p || p->iterations < iterations_;
}

bool PasswordHasher::isHash(std::string_view stored) noexcept {
    return stored.starts_with(kPrefix);
}

std::string randomToken(std::size_t bytes) {
    std::vector<unsigned char> buf(bytes);
    randomBytes(buf.data(), buf.size());
    return toHex(buf.data(), buf.size());
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

}  // namespace hs::security
