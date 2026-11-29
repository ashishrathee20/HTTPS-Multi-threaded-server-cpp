#pragma once

// Password hashing and secure random tokens (OpenSSL; built with HS_HAS_TLS).

#include <cstddef>
#include <string>
#include <string_view>

namespace hs::security {

// PBKDF2-HMAC-SHA256 with a random 16-byte salt. Stored as
//     pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>
// which is the format the legacy server already wrote to users.txt, so existing
// accounts keep working.
class PasswordHasher {
public:
    /// OWASP's 2023 recommendation for PBKDF2-HMAC-SHA256.
    static constexpr int kDefaultIterations = 600'000;
    /// The legacy server's count; hashes at or above this still verify.
    static constexpr int kMinimumIterations = 210'000;

    explicit PasswordHasher(int iterations = kDefaultIterations);

    /// A fresh salted hash. Throws std::runtime_error if the CSPRNG fails.
    [[nodiscard]] std::string hash(std::string_view password) const;

    /// Constant-time comparison. False for malformed or unknown hash formats.
    [[nodiscard]] static bool verify(std::string_view password, std::string_view stored);

    /// Spends the same work as verify() against a fixed dummy hash and returns false.
    /// Call it for unknown usernames, so response time doesn't reveal which accounts
    /// exist (legacy finding S7).
    [[nodiscard]] bool verifyUnknownUser(std::string_view password) const;

    /// True if `stored` uses fewer iterations than this hasher (re-hash after login).
    [[nodiscard]] bool needsRehash(std::string_view stored) const;

    [[nodiscard]] static bool isHash(std::string_view stored) noexcept;
    [[nodiscard]] int iterations() const noexcept { return iterations_; }

private:
    int iterations_;
    std::string dummy_;  // a real hash of a random password, for verifyUnknownUser
};

/// `bytes` random bytes from the OpenSSL CSPRNG, hex-encoded (2 * bytes characters).
/// Throws std::runtime_error if the CSPRNG fails.
[[nodiscard]] std::string randomToken(std::size_t bytes = 32);

/// Constant-time equality for secrets (tokens, MACs). Length is not secret.
[[nodiscard]] bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;

}  // namespace hs::security
