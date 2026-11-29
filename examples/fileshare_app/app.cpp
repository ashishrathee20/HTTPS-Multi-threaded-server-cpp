#include "app.hpp"

#include "hs/client/https_client.hpp"
#include "hs/filesystem/static_files.hpp"
#include "hs/http/request.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/security/path_guard.hpp"
#include "hs/utils/json.hpp"
#include "hs/utils/json_value.hpp"
#include "hs/utils/strings.hpp"

#include "pages.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace fileshare {

namespace fs = std::filesystem;
using hs::http::Request;
using hs::http::Response;
using hs::http::StatusCode;

namespace {

constexpr std::string_view kSessionCookie = "__Host-session";
constexpr std::string_view kLoginCsrfCookie = "__Host-login_csrf";
constexpr std::array kArchivalYears = {2025, 2024, 2023, 2022, 2021};

// [A-Za-z0-9_-], 1..32: safe as a directory name on every platform, never a dotfile.
bool isValidUsername(std::string_view name) {
    return !name.empty() && name.size() <= 32 && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

bool isSafeToken(std::string_view value, std::size_t maxLen) {
    return !value.empty() && value.size() <= maxLen && std::ranges::all_of(value, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

std::optional<std::string> cookie(const Request& req, std::string_view name) {
    for (const std::string_view header : req.headers.getAll("cookie")) {
        std::string_view rest = header;
        while (!rest.empty()) {
            const std::size_t semi = rest.find(';');
            const std::string_view pair = hs::utils::trimOws(rest.substr(0, semi));
            const std::size_t eq = pair.find('=');
            if (eq != std::string_view::npos && pair.substr(0, eq) == name) {
                return std::string(pair.substr(eq + 1));
            }
            if (semi == std::string_view::npos) break;
            rest.remove_prefix(semi + 1);
        }
    }
    return std::nullopt;
}

std::map<std::string, std::string> formFields(std::string_view body) {
    std::map<std::string, std::string> out;
    if (auto pairs = hs::http::parseQuery(body)) {
        for (auto& [k, v] : *pairs) out.emplace(std::move(k), std::move(v));
    }
    return out;
}

void json(Response& res, StatusCode status, const std::string& body) {
    res.setStatus(status);
    res.setJson(body);
    res.setHeader("Cache-Control", "no-store");  // per-user data
}

void jsonError(Response& res, StatusCode status, std::string_view message) {
    hs::utils::JsonWriter w;
    w.beginObject().key("error").value(message).endObject();
    json(res, status, w.str());
}

void redirect(Response& res, std::string_view location) {
    res = Response(StatusCode::SeeOther, "redirecting\n", "text/plain; charset=utf-8");
    res.setHeader("Location", location);
}

void html(Response& res, std::string body) {
    res.setHeader("Content-Type", "text/html; charset=utf-8");
    res.setHeader("Cache-Control", "no-store");
    res.setBody(std::move(body));
}

std::string sessionCookie(std::string_view token, std::chrono::seconds maxAge) {
    return std::string(kSessionCookie) + "=" + std::string(token) +
           "; Path=/; Secure; HttpOnly; SameSite=Lax; Max-Age=" + std::to_string(maxAge.count());
}

// A browser always sends Origin on a cross-site POST; if present it must be us.
bool sameOrigin(const Request& req) {
    const auto origin = req.headers.get("origin");
    if (!origin) return true;
    const auto host = req.headers.get("host");
    if (!host) return false;
    std::string_view o = *origin;
    if (o.starts_with("https://")) {
        o.remove_prefix(8);
    } else if (o.starts_with("http://")) {
        o.remove_prefix(7);
    } else {
        return false;
    }
    return o == *host;
}

void writeSecretFile(const fs::path& path, std::string_view content) {
    fs::create_directories(path.parent_path());
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << content;
        if (!out) throw std::runtime_error("cannot write " + tmp.string());
    }
    std::error_code ec;
    fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, ec);  // POSIX: 0600
    fs::rename(tmp, path, ec);
    if (ec) {  // some platforms won't replace an existing file
        fs::remove(path, ec);
        fs::rename(tmp, path);
    }
}

UpstreamResult defaultFestivoFetch(const std::string& pathAndQuery) {
    hs::client::HttpsRequest r;
    r.host = "api.getfestivo.com";
    r.pathAndQuery = pathAndQuery;
    r.headers = {{"Accept", "application/json"}};
    try {
        auto response = hs::client::httpsGet(r);
        return {response.status, std::move(response.body)};
    } catch (const hs::client::ClientError& e) {
        // The message names the host and the TLS/connection failure, never the URL (key).
        std::cerr << "[fileshare] Festivo request failed: " << e.what() << '\n';
        return {};
    }
}

}  // namespace

FileshareApp::FileshareApp(AppConfig config)
    : config_(std::move(config)), hasher_(config_.pbkdf2Iterations) {
    if (!config_.festivoFetch) config_.festivoFetch = defaultFestivoFetch;
    if (!config_.clock) config_.clock = [] { return std::chrono::steady_clock::now(); };
    loginByAddress_ =
        std::make_unique<hs::security::RateLimiter>(config_.loginPerAddress, config_.clock);
    loginByAccount_ =
        std::make_unique<hs::security::RateLimiter>(config_.loginPerAccount, config_.clock);
    fs::create_directories(config_.dataDir / "user_data");
    loadUsers();
    buildRoutes();
}

std::size_t FileshareApp::userCount() const {
    const std::scoped_lock lock(usersMutex_);
    return users_.size();
}

fs::path FileshareApp::userDir(const std::string& user) const {
    return config_.dataDir / "user_data" / user;
}
fs::path FileshareApp::keyFile(const std::string& user) const {
    return config_.dataDir / "secrets" / (user + ".festivo");  // never under user_data
}

// ---- users.txt --------------------------------------------------------------------------

void FileshareApp::loadUsers() {
    const fs::path file = config_.dataDir / "users.txt";
    std::ifstream in(file);
    if (!in) throw std::runtime_error("cannot read " + file.string());
    bool upgraded = false;
    std::string line;
    const std::scoped_lock lock(usersMutex_);
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t colon = line.find(':');
        const std::string name = line.substr(0, colon);
        if (colon == std::string::npos || !isValidUsername(name)) {
            std::cerr << "[fileshare] skipping malformed users.txt line\n";  // no content: may hold
                                                                             // a password
            continue;
        }
        std::string secret = line.substr(colon + 1);
        if (!hs::security::PasswordHasher::isHash(secret)) {
            secret = hasher_.hash(secret);  // plaintext from the admin: hash it now
            upgraded = true;
        }
        users_[name] = secret;
    }
    in.close();
    if (upgraded) saveUsersLocked();
}

void FileshareApp::saveUsersLocked() const {
    std::ostringstream out;
    out << "# username:pbkdf2-sha256 hash. Add `name:password` lines; they are hashed on start.\n";
    for (const auto& [name, hash] : users_) out << name << ':' << hash << '\n';
    writeSecretFile(config_.dataDir / "users.txt", out.str());
}

// ---- sessions ---------------------------------------------------------------------------

std::optional<FileshareApp::Session> FileshareApp::lookupSession(std::string_view token) {
    if (token.empty()) return std::nullopt;
    const auto now = std::chrono::steady_clock::now();
    const std::scoped_lock lock(sessionsMutex_);
    const auto it = sessions_.find(std::string(token));
    if (it == sessions_.end()) return std::nullopt;
    Session& s = it->second;
    if (now - s.created > config_.sessionLifetime ||
        now - s.lastSeen > config_.sessionIdleTimeout) {
        sessions_.erase(it);
        return std::nullopt;
    }
    s.lastSeen = now;
    return s;
}

std::string FileshareApp::createSession(const std::string& user, std::string& csrfOut) {
    const auto now = std::chrono::steady_clock::now();
    std::string token = hs::security::randomToken(32);
    csrfOut = hs::security::randomToken(32);
    const std::scoped_lock lock(sessionsMutex_);
    std::erase_if(sessions_, [&](const auto& kv) {  // purge expired sessions
        return now - kv.second.created > config_.sessionLifetime ||
               now - kv.second.lastSeen > config_.sessionIdleTimeout;
    });
    sessions_[token] = Session{user, csrfOut, now, now};
    return token;
}

void FileshareApp::dropSession(std::string_view token) {
    const std::scoped_lock lock(sessionsMutex_);
    sessions_.erase(std::string(token));
}

// ---- routes -----------------------------------------------------------------------------

void FileshareApp::buildRoutes() {
    hs::routing::Router& r = router_;
    if (config_.logRequests) r.use(hs::middleware::requestLogger());
    r.use(hs::middleware::securityHeaders({.hstsMaxAge = std::chrono::hours(24 * 180)}));

    // Session middleware: resolves the cookie into request attributes.
    r.use([this](Request& req, Response& /*res*/, const hs::routing::Next& next) {
        if (const auto token = cookie(req, kSessionCookie)) {
            if (const auto s = lookupSession(*token)) {
                req.setAttribute("user", s->user);
                req.setAttribute("csrf", s->csrf);
                req.setAttribute("session", *token);
            }
        }
        next();
    });

    // A state-changing request must come from our own pages: same origin, plus the
    // session's CSRF token in a header (fetch) or form field.
    const auto csrfOk = [](const Request& req) {
        if (!sameOrigin(req)) return false;
        const auto expected = req.attribute("csrf");
        if (!expected) return false;
        std::string presented(req.headers.get("x-csrf-token").value_or(""));
        if (presented.empty()) {
            const auto form = formFields(req.body);
            if (const auto it = form.find("csrf"); it != form.end()) presented = it->second;
        }
        return hs::security::constantTimeEquals(presented, *expected);
    };

    // -- pages and assets --
    const auto loginPageHandler = [](Request& req, Response& res) {
        if (req.attribute("user")) {
            redirect(res, "/dashboard");
            return;
        }
        const std::string token = hs::security::randomToken(16);
        res.addHeader("Set-Cookie",
                      std::string(kLoginCsrfCookie) + "=" + token +
                          "; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=3600");
        html(res, loginPage(token));
    };
    r.get("/", loginPageHandler);
    r.get("/login", loginPageHandler);

    r.get("/dashboard", [](Request& req, Response& res) {
        if (!req.attribute("user")) {
            redirect(res, "/login");
            return;
        }
        html(res, dashboardPage());
    });
    r.get("/holiday", [](Request& req, Response& res) {
        if (!req.attribute("user")) {
            redirect(res, "/login");
            return;
        }
        html(res, holidayPage());
    });
    r.get("/assets/:name", [](Request& req, Response& res) {
        const auto a = asset(req.param("name").value_or(""));
        if (!a) {
            res = Response(StatusCode::NotFound, "not found\n", "text/plain; charset=utf-8");
            return;
        }
        res.setHeader("Content-Type", a->contentType);
        res.setHeader("Cache-Control", "no-cache");
        res.setBody(std::string(a->content));
    });

    // -- login / logout --
    r.post("/login", [this](Request& req, Response& res) {
        auto form = formFields(req.body);
        const auto cookieToken = cookie(req, kLoginCsrfCookie);
        // Say exactly which check failed (none of these reveals a secret), so a
        // browser/certificate problem is diagnosable instead of a vague "expired".
        std::string_view why;
        if (!sameOrigin(req)) {
            why = "the form was submitted from another site";
        } else if (!cookieToken) {
            why =
                "your browser did not send the login cookie. If the address bar shows a "
                "certificate "
                "warning, trust the certificate first (see the README), then reload the login page";
        } else if (form["csrf"].empty()) {
            why = "the form token is missing; reload the login page";
        } else if (!hs::security::constantTimeEquals(*cookieToken, form["csrf"])) {
            why =
                "the form token does not match (the login page was opened again in another tab?); "
                "reload the login page";
        }
        if (!why.empty()) {
            std::cerr << "[fileshare] login form rejected: " << why
                      << " (origin=" << req.headers.get("origin").value_or("-")
                      << ", host=" << req.headers.get("host").value_or("-") << ", login cookie "
                      << (cookieToken ? "present" : "absent") << ")\n";
            res = Response(StatusCode::Forbidden, "Sign-in refused: " + std::string(why) + "\n",
                           "text/plain; charset=utf-8");
            return;
        }
        const std::string& user = form["username"];
        const std::string& password = form["password"];

        // Throttle before hashing: a refused attempt costs no PBKDF2 work. The address
        // bucket is checked first so a flood doesn't also drain the account's budget.
        auto decision =
            loginByAddress_->take(req.remoteAddress.empty() ? "unknown" : req.remoteAddress);
        if (decision.allowed) decision = loginByAccount_->take("account:" + user);
        if (!decision.allowed) {
            res = Response(StatusCode::TooManyRequests,
                           "Too many sign-in attempts. Try again in " +
                               std::to_string(decision.retryAfter.count()) + " seconds.\n",
                           "text/plain; charset=utf-8");
            res.setHeader("Retry-After", std::to_string(decision.retryAfter.count()));
            return;
        }

        bool ok = false;
        if (isValidUsername(user) && !password.empty()) {
            std::optional<std::string> stored;
            {
                const std::scoped_lock lock(usersMutex_);
                if (const auto it = users_.find(user); it != users_.end()) stored = it->second;
            }
            // Unknown users cost the same PBKDF2 work, so timing doesn't reveal accounts.
            ok = stored ? hs::security::PasswordHasher::verify(password, *stored)
                        : hasher_.verifyUnknownUser(password);
            if (ok && hasher_.needsRehash(*stored)) {
                const std::scoped_lock lock(usersMutex_);
                users_[user] = hasher_.hash(password);  // upgrade old iteration counts
                saveUsersLocked();
            }
        } else {
            (void)hasher_.verifyUnknownUser(password);
        }
        if (!ok) {
            redirect(res, "/login?error=invalid");
            return;
        }

        loginByAccount_->reset("account:" +
                               user);  // a correct password clears the account's budget
        if (const auto old = req.attribute("session")) dropSession(*old);  // no session fixation
        std::string csrf;
        const std::string token = createSession(user, csrf);
        redirect(res, "/dashboard");
        res.addHeader("Set-Cookie", sessionCookie(token, config_.sessionLifetime));
        res.addHeader("Set-Cookie",
                      std::string(kLoginCsrfCookie) + "=; Path=/; Secure; HttpOnly; Max-Age=0");
    });

    r.post("/logout", [this, csrfOk](Request& req, Response& res) {
        if (!req.attribute("user")) {
            redirect(res, "/login");
            return;
        }
        if (!csrfOk(req)) {
            jsonError(res, StatusCode::Forbidden, "invalid CSRF token");
            return;
        }
        dropSession(*req.attribute("session"));
        redirect(res, "/login");
        res.addHeader("Set-Cookie",
                      std::string(kSessionCookie) + "=; Path=/; Secure; HttpOnly; Max-Age=0");
    });

    // -- the user's files --
    r.get("/api/session", [this](Request& req, Response& res) {
        const auto user = req.attribute("user");
        if (!user) {
            jsonError(res, StatusCode::Unauthorized, "not signed in");
            return;
        }
        const fs::path dir = userDir(std::string(*user));
        std::error_code ec;
        fs::create_directories(dir, ec);

        struct Entry {
            std::string name;
            bool folder;
            std::uint64_t size;
        };
        std::vector<Entry> entries;
        for (const auto& item : fs::directory_iterator(dir, ec)) {
            const std::string name = hs::security::utf8FromPath(item.path().filename());
            if (hs::security::segmentRejectReason(name, false)) continue;  // unreachable anyway
            std::error_code e2;
            if (item.is_symlink(e2)) continue;
            const bool folder = item.is_directory(e2);
            entries.push_back({name, folder, folder ? std::uintmax_t{0} : item.file_size(e2)});
        }
        std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
            return a.folder != b.folder ? a.folder : a.name < b.name;
        });

        hs::utils::JsonWriter w;
        w.beginObject()
            .key("user")
            .value(*user)
            .key("csrf")
            .value(*req.attribute("csrf"))
            .key("entries")
            .beginArray();
        for (const Entry& e : entries) {
            w.beginObject()
                .key("name")
                .value(e.name)
                .key("folder")
                .value(e.folder)
                .key("size")
                .value(e.size)
                .endObject();
        }
        w.endArray().endObject();
        json(res, StatusCode::Ok, w.str());
    });

    const auto serveUserFile = [this](Request& req, Response& res, bool download) {
        const auto user = req.attribute("user");
        if (!user) {
            res =
                Response(StatusCode::Unauthorized, "sign in first\n", "text/plain; charset=utf-8");
            return;
        }
        const fs::path dir = userDir(std::string(*user));
        std::error_code ec;
        fs::create_directories(dir, ec);
        // One PathGuard per request, rooted at this user's folder: no request can
        // name another user's files, and dotfiles, symlinks and traversal are refused.
        const auto handler = hs::filesystem::staticFiles({.root = dir, .indexFile = ""});
        handler(req, res);
        const int status = hs::http::toInt(res.status());
        if (status != 200 && status != 206) return;
        if (download) {
            const std::string rel(req.param("path").value_or(""));
            const std::string name = rel.substr(rel.rfind('/') + 1);
            std::string ascii;
            for (const char c : name) {
                if ((static_cast<unsigned char>(c) & 0xC0U) == 0x80U)
                    continue;  // one _ per UTF-8 character
                const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                  (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
                ascii += safe ? c : '_';
            }
            // RFC 6266: a plain fallback plus the exact UTF-8 name, percent-encoded.
            res.setHeader("Content-Disposition", "attachment; filename=\"" + ascii +
                                                     "\"; filename*=UTF-8''" +
                                                     hs::utils::percentEncode(name));
        } else {
            // Viewing inline: a user's .html or .svg must not run script on our origin.
            res.setHeader("Content-Security-Policy",
                          "sandbox; default-src 'none'; img-src 'self'; style-src 'unsafe-inline'");
        }
    };
    r.get("/files/*path",
          [serveUserFile](Request& req, Response& res) { serveUserFile(req, res, false); });
    r.get("/download/*path",
          [serveUserFile](Request& req, Response& res) { serveUserFile(req, res, true); });

    // -- holidays (Festivo) --
    r.get("/api/holiday/key", [this](Request& req, Response& res) {
        const auto user = req.attribute("user");
        if (!user) {
            jsonError(res, StatusCode::Unauthorized, "not signed in");
            return;
        }
        std::ifstream in(keyFile(std::string(*user)));
        std::string key;
        std::getline(in, key);
        hs::utils::JsonWriter w;
        w.beginObject().key("configured").value(!key.empty());
        // Only a hint goes back to the browser, never the key itself.
        if (key.size() >= 8) w.key("hint").value("..." + key.substr(key.size() - 4));
        w.endObject();
        json(res, StatusCode::Ok, w.str());
    });

    r.post("/api/holiday/key", [this, csrfOk](Request& req, Response& res) {
        const auto user = req.attribute("user");
        if (!user) {
            jsonError(res, StatusCode::Unauthorized, "not signed in");
            return;
        }
        if (!csrfOk(req)) {
            jsonError(res, StatusCode::Forbidden, "invalid CSRF token");
            return;
        }
        std::string key;
        if (const auto doc = hs::utils::parseJson(req.body)) {
            if (const auto* v = doc->find("api_key"); v != nullptr && v->string() != nullptr)
                key = *v->string();
        } else {
            jsonError(res, StatusCode::BadRequest, "expected a JSON body");
            return;
        }
        key = std::string(hs::utils::trimOws(key));
        const fs::path file = keyFile(std::string(*user));
        if (key.empty()) {
            std::error_code ec;
            fs::remove(file, ec);
        } else if (!isSafeToken(key, 128)) {
            jsonError(res, StatusCode::BadRequest, "the API key may only contain A-Z a-z 0-9 _ -");
            return;
        } else {
            writeSecretFile(file, key);
        }
        json(res, StatusCode::Ok, R"({"ok":true})");
    });

    r.get("/api/holiday/next", [this](Request& req, Response& res) {
        const auto user = req.attribute("user");
        if (!user) {
            jsonError(res, StatusCode::Unauthorized, "not signed in");
            return;
        }

        std::string country = "US";
        std::string asOf;
        int year = 0;
        if (const auto q = hs::http::parseQuery(req.query)) {
            for (const auto& [k, v] : *q) {
                if (k == "country" && !v.empty()) country = v;
                if (k == "as_of") asOf = v;
                if (k == "year" && !v.empty()) {
                    try {
                        year = std::stoi(v);
                    } catch (const std::exception&) {
                        year = -1;
                    }
                }
                // An api_key parameter is deliberately ignored: keys never travel in URLs.
            }
        }
        if (country.size() < 2 || country.size() > 3 || !std::ranges::all_of(country, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
            })) {
            jsonError(res, StatusCode::BadRequest, "invalid country code");
            return;
        }
        for (char& c : country) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        if (year != 0 && std::ranges::find(kArchivalYears, year) == kArchivalYears.end()) {
            jsonError(res, StatusCode::BadRequest, "only archival years 2021-2025 are available");
            return;
        }
        const bool asOfValid =
            asOf.size() == 10 && asOf[4] == '-' && asOf[7] == '-' &&
            std::ranges::all_of(asOf, [](char c) { return c == '-' || (c >= '0' && c <= '9'); });
        if (!asOf.empty() && !asOfValid) {
            jsonError(res, StatusCode::BadRequest, "as_of must be YYYY-MM-DD");
            return;
        }

        std::string key;
        {
            std::ifstream keyIn(keyFile(std::string(*user)));
            std::getline(keyIn, key);
        }
        if (key.empty()) {
            jsonError(res, StatusCode::BadRequest, "save your Festivo API key first");
            return;
        }

        std::vector<int> years;
        if (year != 0) {
            years.push_back(year);
        } else {
            years.assign(kArchivalYears.begin(), kArchivalYears.end());
        }
        bool anyAnswer = false;
        for (const int y : years) {
            UpstreamResult upstream;
            try {
                std::string path = "/public-holidays/v3/list?api_key=";
                path.append(key)
                    .append("&country=")
                    .append(country)
                    .append("&year=")
                    .append(std::to_string(y));
                upstream = config_.festivoFetch(path);
            } catch (const std::exception&) {
                upstream = {};
            }
            if (upstream.status == 400 || upstream.status == 401 || upstream.status == 403) {
                jsonError(res, StatusCode::BadRequest, "Festivo rejected the API key or request");
                return;
            }
            if (upstream.status != 200) continue;  // no answer or a server error: try the next year
            anyAnswer = true;
            const auto doc = hs::utils::parseJson(upstream.body);
            const auto* holidays = doc ? doc->find("holidays") : nullptr;
            if (holidays == nullptr || holidays->array() == nullptr) continue;

            std::vector<std::pair<std::string, std::string>> items;  // date, name
            for (const auto& h : *holidays->array()) {
                const auto* date = h.find("date");
                const auto* name = h.find("name");
                if (date != nullptr && name != nullptr && date->string() != nullptr &&
                    name->string() != nullptr) {
                    items.emplace_back(*date->string(), *name->string());
                }
            }
            std::ranges::sort(items);
            const auto pick = std::ranges::find_if(
                items, [&](const auto& it) { return asOf.empty() || it.first >= asOf; });
            if (pick == items.end()) continue;

            hs::utils::JsonWriter w;
            w.beginObject()
                .key("name")
                .value(pick->second)
                .key("date")
                .value(pick->first)
                .key("year")
                .value(y)
                .endObject();
            json(res, StatusCode::Ok, w.str());  // no raw upstream body (legacy S14)
            return;
        }
        if (!anyAnswer) {
            jsonError(res, StatusCode::BadGateway, "the holiday service is unavailable");
            return;
        }
        jsonError(res, StatusCode::NotFound, "no holidays found for that selection");
    });
}

}  // namespace fileshare
