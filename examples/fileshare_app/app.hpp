#pragma once

// The legacy login / file browser / holiday app, rebuilt on the hs:: public API.
// main.cpp wraps it in an HTTPS server; the tests drive the same FileshareApp.

#include "hs/routing/router.hpp"
#include "hs/security/password.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace fileshare {

/// What a Festivo call produced. status 0: no HTTP answer (DNS, TLS, timeout).
struct UpstreamResult {
    int status = 0;
    std::string body;
};

struct AppConfig {
    /// Holds users.txt, user_data/<user>/ (served) and secrets/ (never served).
    std::filesystem::path dataDir{};
    int pbkdf2Iterations = hs::security::PasswordHasher::kDefaultIterations;
    std::chrono::seconds sessionLifetime{8 * 3600};  // absolute
    std::chrono::seconds sessionIdleTimeout{30 * 60};
    /// Fetches "/public-holidays/v3/list?..." from Festivo. Defaults to a verified
    /// HTTPS call to api.getfestivo.com; tests substitute a fake.
    std::function<UpstreamResult(const std::string& pathAndQuery)> festivoFetch{};
    bool logRequests = false;  // one logfmt line per request on stderr (no query strings)
};

class FileshareApp {
public:
    /// Loads users.txt, upgrading any plaintext passwords to PBKDF2 hashes (the file is
    /// rewritten atomically). Throws std::runtime_error if the data directory is unusable.
    explicit FileshareApp(AppConfig config);

    /// The configured router (middleware + routes). Must outlive the server using it.
    [[nodiscard]] const hs::routing::Router& router() const noexcept { return router_; }

    [[nodiscard]] std::size_t userCount() const;

private:
    struct Session {
        std::string user;
        std::string csrf;
        std::chrono::steady_clock::time_point created;
        std::chrono::steady_clock::time_point lastSeen;
    };

    void loadUsers();
    void saveUsersLocked() const;  // users_ mutex held
    void buildRoutes();

    // Session handling (all thread-safe).
    std::optional<Session> lookupSession(std::string_view token);
    std::string createSession(const std::string& user, std::string& csrfOut);
    void dropSession(std::string_view token);

    [[nodiscard]] std::filesystem::path userDir(const std::string& user) const;
    [[nodiscard]] std::filesystem::path keyFile(const std::string& user) const;

    AppConfig config_;
    hs::security::PasswordHasher hasher_;
    hs::routing::Router router_;

    mutable std::mutex usersMutex_;
    std::map<std::string, std::string> users_;  // name -> PBKDF2 hash

    std::mutex sessionsMutex_;
    std::unordered_map<std::string, Session> sessions_;  // token -> session
};

}  // namespace fileshare
