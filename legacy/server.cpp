#define NOMINMAX

#include "server.h"
#include <cctype>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "pages_login.h"
#include "pages_dashboard.h"
#include "pages_holiday.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "libssl.lib")
#pragma comment(lib, "libcrypto.lib")

namespace fs = std::filesystem;
static fs::path g_usersRoot;
static fs::path g_credentialsPath;

// username -> stored password hash. Written once at startup, read-only afterwards,
// so worker threads can read it without a lock.
static std::unordered_map<std::string, std::string> g_users;

// Sessions are shared by every connection thread, so all access goes through g_sessionsMutex.
struct Session {
    std::string username;
    std::chrono::steady_clock::time_point expires;
};
static const std::chrono::hours kSessionLifetime(8);
static std::unordered_map<std::string, Session> g_sessions;
static std::mutex g_sessionsMutex;
static std::atomic_bool g_running(false);
static SOCKET g_serverSocket = INVALID_SOCKET;

static BOOL WINAPI consoleHandler(DWORD ctrlType) {
    // handle console close/ctrl events to gracefully stop server and free port
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_running.store(false);
            if (g_serverSocket != INVALID_SOCKET) {
                // Try to shutdown and close the listening socket to unblock accept()
                shutdown(g_serverSocket, SD_BOTH);
                closesocket(g_serverSocket);
                g_serverSocket = INVALID_SOCKET;
            }
            return TRUE;
        default:
            return FALSE;
    }
}

// Trim whitespace from both ends of a string.
// Returns an empty string if the input contains only whitespace.
static std::string trim(const std::string& value) {
    size_t start = value.find_first_not_of(" \t\r\n");
    size_t end = value.find_last_not_of(" \t\r\n");
    if (start == std::string::npos || end == std::string::npos) {
        return "";
    }
    return value.substr(start, end - start + 1);
}

// Parse a single HTTP header value from the raw request text.
// headerName is case-sensitive here and should match the expected capitalization (e.g. "Cookie").
static std::string parseHeader(const std::string& request, const std::string& headerName) {
    std::istringstream stream(request);
    std::string line;
    std::string prefix = headerName + ":";
    std::getline(stream, line);
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            break;
        }
        if (line.rfind(prefix, 0) == 0) {
            return trim(line.substr(prefix.size()));
        }
    }
    return "";
}

// Extract a specific cookie value from the HTTP "Cookie" header.
static std::string getCookieValue(const std::string& request, const std::string& cookieName) {
    std::string cookieHeader = parseHeader(request, "Cookie");
    if (cookieHeader.empty()) {
        return "";
    }

    size_t position = 0;
    while (position < cookieHeader.size()) {
        size_t equalsPos = cookieHeader.find('=', position);
        if (equalsPos == std::string::npos) {
            break;
        }
        std::string name = trim(cookieHeader.substr(position, equalsPos - position));
        size_t semicolonPos = cookieHeader.find(';', equalsPos + 1);
        std::string value = trim(cookieHeader.substr(equalsPos + 1,
            semicolonPos == std::string::npos ? std::string::npos : semicolonPos - equalsPos - 1));
        if (name == cookieName) {
            return value;
        }
        if (semicolonPos == std::string::npos) {
            break;
        }
        position = semicolonPos + 1;
    }
    return "";
}

// Read Content-Length header (if present) and return body length.
static int getContentLength(const std::string& request) {
    std::string headerValue = trim(parseHeader(request, "Content-Length"));
    if (headerValue.empty()) {
        return 0;
    }
    try {
        return std::max(0, std::stoi(headerValue));
    } catch (...) {
        return 0;
    }
}

static std::string toHex(const unsigned char* data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0f]);
    }
    return out;
}

static bool fromHex(const std::string& hex, std::vector<unsigned char>& out) {
    if (hex.size() % 2 != 0) {
        return false;
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.clear();
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nibble(hex[i]);
        int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return true;
}

// Generate a 32-byte (64 hex char) session token from OpenSSL's CSPRNG.
// Returns an empty string if the RNG fails.
static std::string generateSessionToken() {
    unsigned char bytes[32];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) {
        return "";
    }
    return toHex(bytes, sizeof(bytes));
}

// True if `value` is 1..maxLen characters of [A-Za-z0-9_-] -- safe to place in a URL
// or file without any escaping.
static bool isSafeToken(const std::string& value, size_t maxLen) {
    if (value.empty() || value.size() > maxLen) {
        return false;
    }
    for (char c : value) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
            return false;
        }
    }
    return true;
}

// ---- Password hashing -------------------------------------------------------
// Stored format in users.txt:  username:pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>
static const char* kHashPrefix = "pbkdf2-sha256$";
static const int kPbkdf2Iterations = 210000;

static bool pbkdf2(const std::string& password, const std::vector<unsigned char>& salt,
    int iterations, unsigned char* out, size_t outLen) {
    return PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
        salt.data(), static_cast<int>(salt.size()), iterations, EVP_sha256(),
        static_cast<int>(outLen), out) == 1;
}

// Hash a plaintext password with a fresh random salt. Returns "" on failure.
static std::string hashPassword(const std::string& password) {
    std::vector<unsigned char> salt(16);
    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1) {
        return "";
    }
    unsigned char hash[32];
    if (!pbkdf2(password, salt, kPbkdf2Iterations, hash, sizeof(hash))) {
        return "";
    }
    return std::string(kHashPrefix) + std::to_string(kPbkdf2Iterations) + "$" +
        toHex(salt.data(), salt.size()) + "$" + toHex(hash, sizeof(hash));
}

static bool isHashedPassword(const std::string& stored) {
    return stored.rfind(kHashPrefix, 0) == 0;
}

// Check a login attempt against a stored hash.
static bool verifyPassword(const std::string& password, const std::string& stored) {
    if (!isHashedPassword(stored)) {
        return false;
    }
    std::string rest = stored.substr(strlen(kHashPrefix));
    size_t d1 = rest.find('$');
    size_t d2 = (d1 == std::string::npos) ? std::string::npos : rest.find('$', d1 + 1);
    if (d2 == std::string::npos) {
        return false;
    }
    int iterations = 0;
    try {
        iterations = std::stoi(rest.substr(0, d1));
    } catch (...) {
        return false;
    }
    std::vector<unsigned char> salt, expected;
    if (iterations <= 0 || !fromHex(rest.substr(d1 + 1, d2 - d1 - 1), salt) ||
        !fromHex(rest.substr(d2 + 1), expected) || expected.empty() || expected.size() > 64) {
        return false;
    }
    unsigned char actual[64];
    if (!pbkdf2(password, salt, iterations, actual, expected.size())) {
        return false;
    }
    return CRYPTO_memcmp(actual, expected.data(), expected.size()) == 0;
}

// ---- Outbound HTTPS ---------------------------------------------------------
// GET https://<host><pathAndQuery> via WinHTTP. Returns the body on HTTP 200, "" otherwise.
static std::string httpsGet(const std::wstring& host, const std::string& pathAndQuery) {
    std::string result;
    std::wstring wpath(pathAndQuery.begin(), pathAndQuery.end());  // caller passes ASCII only

    HINTERNET session = WinHttpOpen(L"HTTPS-Fileserver/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        return result;
    }
    WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000);
    HINTERNET connect = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", wpath.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;

    if (request &&
        WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0;
        DWORD size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            const size_t kMaxBody = 4 * 1024 * 1024;
            DWORD available = 0;
            while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
                std::vector<char> buf(available);
                DWORD read = 0;
                if (!WinHttpReadData(request, buf.data(), available, &read) || read == 0) {
                    break;
                }
                result.append(buf.data(), read);
                if (result.size() > kMaxBody) {
                    result.clear();
                    break;
                }
            }
        }
    }

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return result;
}

// Escape header values for safe inclusion in HTTP headers (simple escaping).
static std::string escapeHeaderValue(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size() * 2);
    for (char c : value) {
        if (c == '"' || c == '\\') {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    return escaped;
}

// Escape a string for inclusion as a JSON string value.
static std::string escapeJsonString(const std::string& input) {
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    sprintf_s(buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

// Return the HTTP request body (everything after the CRLFCRLF separator).
static std::string parseRequestBody(const std::string& request) {
    size_t boundary = request.find("\r\n\r\n");
    if (boundary == std::string::npos) {
        return "";
    }
    return request.substr(boundary + 4);
}

// Parse application/x-www-form-urlencoded body into a key/value map.
static std::unordered_map<std::string, std::string> parseFormData(const std::string& body) {
    std::unordered_map<std::string, std::string> data;
    size_t position = 0;

    auto decode = [](const std::string& value) {
        std::string decoded;
        decoded.reserve(value.size());
        auto fromHex = [](char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return 0;
        };

        for (size_t i = 0; i < value.size(); ++i) {
            char c = value[i];
            if (c == '%' && i + 2 < value.size()) {
                char high = value[i + 1];
                char low = value[i + 2];
                decoded.push_back(static_cast<char>((fromHex(high) << 4) | fromHex(low)));
                i += 2;
            } else if (c == '+') {
                decoded.push_back(' ');
            } else {
                decoded.push_back(c);
            }
        }
        return decoded;
    };

    while (position < body.size()) {
        size_t amp = body.find('&', position);
        std::string pair = body.substr(position, amp == std::string::npos ? std::string::npos : amp - position);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            std::string key = decode(pair.substr(0, eq));
            std::string value = decode(pair.substr(eq + 1));
            data[key] = value;
        }
        if (amp == std::string::npos) {
            break;
        }
        position = amp + 1;
    }

    return data;
}

// Simple username validation: allow alnum plus '_', '-', '.' and length <= 32.
static bool isValidUsername(const std::string& username) {
    // Usernames double as folder names under user_data/, so "." / ".." must never be valid.
    if (username.empty() || username.size() > 32 || username[0] == '.') {
        return false;
    }
    for (char c : username) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

// Load users from the credentials file into g_users.
// Entries may be written as plain `username:password`; on startup any plaintext
// password is replaced with a PBKDF2 hash and the file is rewritten, so plaintext
// never stays on disk after the first run.
static void loadUserCredentials() {
    g_users.clear();
    std::ifstream file(g_credentialsPath);
    if (!file) {
        std::ofstream example(g_credentialsPath);
        example << "# Add username:password entries below (one per line).\n";
        example << "# Plaintext passwords are hashed automatically the next time the server starts.\n";
        example << "# Example:\n";
        example << "# admin:change-me\n";
        return;
    }

    std::vector<std::string> outLines;
    bool migrated = false;
    std::string line;
    while (std::getline(file, line)) {
        std::string trimmed = trim(line);
        size_t colon = trimmed.find(':');
        if (trimmed.empty() || trimmed[0] == '#' || colon == std::string::npos) {
            outLines.push_back(trimmed);
            continue;
        }
        std::string username = trim(trimmed.substr(0, colon));
        std::string password = trim(trimmed.substr(colon + 1));
        if (!isValidUsername(username) || password.empty()) {
            std::cout << "Skipping invalid entry in users.txt for '" << username << "'" << std::endl;
            outLines.push_back(trimmed);
            continue;
        }
        if (!isHashedPassword(password)) {
            std::string hashed = hashPassword(password);
            if (hashed.empty()) {
                std::cout << "Failed to hash password for '" << username << "'; user disabled" << std::endl;
                outLines.push_back(trimmed);
                continue;
            }
            password = hashed;
            migrated = true;
        }
        g_users[username] = password;
        outLines.push_back(username + ":" + password);
    }
    file.close();

    if (migrated) {
        fs::path tmpPath = g_credentialsPath;
        tmpPath += ".tmp";
        {
            std::ofstream out(tmpPath, std::ios::trunc);
            for (const auto& l : outLines) {
                out << l << "\n";
            }
        }
        std::error_code ec;
        fs::rename(tmpPath, g_credentialsPath, ec);
        if (ec) {
            std::cout << "Warning: could not rewrite users.txt with hashed passwords: " << ec.message() << std::endl;
        } else {
            std::cout << "Hashed plaintext passwords in users.txt" << std::endl;
        }
    }
}

// Return the authenticated username for this request (via session cookie), or empty string.
static std::string getAuthenticatedUser(const std::string& request) {
    std::string token = getCookieValue(request, "session_token");
    if (token.empty()) {
        return "";
    }
    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_sessionsMutex);

    // Drop expired sessions so the table doesn't grow forever.
    for (auto it = g_sessions.begin(); it != g_sessions.end();) {
        if (it->second.expires <= now) {
            it = g_sessions.erase(it);
        } else {
            ++it;
        }
    }

    auto it = g_sessions.find(token);
    if (it == g_sessions.end()) {
        return "";
    }
    return it->second.username;
}

// Decode percent-encoded URL components.
static std::string decodeUrl(const std::string& value) {
    std::string decoded;
    decoded.reserve(value.size());
    auto fromHex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };

    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '%' && i + 2 < value.size()) {
            char high = value[i + 1];
            char low = value[i + 2];
            decoded.push_back(static_cast<char>((fromHex(high) << 4) | fromHex(low)));
            i += 2;
        } else if (c == '+') {
            decoded.push_back(' ');
        } else {
            decoded.push_back(c);
        }
    }
    return decoded;
}

static std::string getContentType(const fs::path& filePath) {
    std::string extension = filePath.extension().string();
    for (auto& c : extension) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    if (extension == ".html" || extension == ".htm") {
        return "text/html";
    }
    if (extension == ".css") {
        return "text/css";
    }
    if (extension == ".js") {
        return "application/javascript";
    }
    if (extension == ".json") {
        return "application/json";
    }
    if (extension == ".png") {
        return "image/png";
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return "image/jpeg";
    }
    if (extension == ".gif") {
        return "image/gif";
    }
    if (extension == ".svg") {
        return "image/svg+xml";
    }
    if (extension == ".txt") {
        return "text/plain";
    }
    return "application/octet-stream";
}

static fs::path safeCanonical(const fs::path& p) {
    try {
        return fs::weakly_canonical(p);
    } catch (...) {
        return fs::path();
    }
}

static bool pathInsideUserFolder(const fs::path& path, const fs::path& userFolder) {
    fs::path normalizedRoot = safeCanonical(userFolder);
    fs::path normalizedPath = safeCanonical(path);
    if (normalizedRoot.empty() || normalizedPath.empty()) {
        return false;
    }

    auto rootIt = normalizedRoot.begin();
    auto pathIt = normalizedPath.begin();
    for (; rootIt != normalizedRoot.end(); ++rootIt, ++pathIt) {
        if (pathIt == normalizedPath.end() || *rootIt != *pathIt) {
            return false;
        }
    }
    return true;
}

// Build and send a full HTTP response over the given SSL connection.
// `status` should include reason (e.g. "200 OK").
static void sendResponse(SSL* ssl, const std::string& status, const std::string& contentType,
    const std::string& body, const std::vector<std::string>& extraHeaders = {}, const std::string& setCookie = "") {
    std::ostringstream response;
    response << "HTTP/1.1 " << status << "\r\n"
             << "Content-Type: " << contentType << "\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n"
             << "X-Content-Type-Options: nosniff\r\n";
    if (!setCookie.empty()) {
        response << "Set-Cookie: " << setCookie << "\r\n";
    }
    for (const auto& header : extraHeaders) {
        response << header << "\r\n";
    }
    response << "\r\n" << body;

    std::string responseStr = response.str();
    SSL_write(ssl, responseStr.c_str(), static_cast<int>(responseStr.length()));
}

// Read a file from disk and send it as an HTTP response body.
// Returns true on success, false if the file could not be opened.
static bool sendFile(SSL* ssl, const fs::path& filePath, const std::string& contentType,
    const std::vector<std::string>& extraHeaders, const std::string& setCookie = "") {
    std::ifstream file(filePath, std::ios::binary);
    if (!file) {
        return false;
    }
    std::ostringstream body;
    body << file.rdbuf();
    sendResponse(ssl, "200 OK", contentType, body.str(), extraHeaders, setCookie);
    return true;
}

// Reads the request, routes it, and responds. Never frees `ssl` or closes the
// socket -- handleClient() owns cleanup so every code path releases them exactly once.
static void handleRequest(SSL* ssl) {
    char buffer[8192];
    std::string request;
    size_t headerEnd = std::string::npos;
    int expectedBodyLength = 0;

    while (true) {
        int bytesReceived = SSL_read(ssl, buffer, sizeof(buffer));
        if (bytesReceived <= 0) {
            break;
        }
        request.append(buffer, bytesReceived);
        headerEnd = request.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
            expectedBodyLength = getContentLength(request);
            size_t totalNeeded = headerEnd + 4 + static_cast<size_t>(expectedBodyLength);
            if (request.size() >= totalNeeded) {
                break;
            }
        }
        if (request.size() > 65536) {
            break;
        }
    }

    if (request.empty()) {
        return;
    }

    headerEnd = request.find("\r\n\r\n");
    if (headerEnd == std::string::npos) {
        sendResponse(ssl, "400 Bad Request", "text/html",
            "<html><body><h1>400 Bad Request</h1></body></html>");
        return;
    }

    std::istringstream requestStream(request);
    std::string method;
    std::string path;
    requestStream >> method >> path;

    if (path.find('?') != std::string::npos) {
        path = path.substr(0, path.find('?'));
    }

    if (method != "GET" && method != "HEAD" && method != "POST") {
        sendResponse(ssl, "405 Method Not Allowed", "text/html",
            "<html><body><h1>405 Method Not Allowed</h1></body></html>", {"Allow: GET, HEAD, POST"});
        return;
    }

    std::string authUser = getAuthenticatedUser(request);
    std::string setCookie;
    std::string userFolderName;
    if (!authUser.empty()) {
        userFolderName = authUser;
    }

    auto redirectTo = [&](const std::string& location, const std::string& cookie = "") {
        sendResponse(ssl, "302 Found", "text/html", "<html><body>Redirecting...</body></html>",
            {"Location: " + location}, cookie);
    };

    auto sendStaticFile = [&](const std::string& fileName, const std::string& cookie = "") {
        fs::path filePath = fs::current_path() / fileName;
        if (!fs::exists(filePath)) {
            sendResponse(ssl, "500 Internal Server Error", "text/html",
                "<html><body><h1>500 Internal Server Error</h1></body></html>", {}, cookie);
            return;
        }
        sendFile(ssl, filePath, "text/html", {}, cookie);
    };

    if ((path == "/" || path == "/login") && method == "GET") {
        if (!authUser.empty()) {
            redirectTo("/dashboard");
            return;
        }
        // Serve login HTML from pages_login module
        sendResponse(ssl, "200 OK", "text/html", getLoginPage(), {}, setCookie);
        return;
    }

    if (path == "/logout" && method == "GET") {
        if (!authUser.empty()) {
            std::string token = getCookieValue(request, "session_token");
            std::lock_guard<std::mutex> lock(g_sessionsMutex);
            g_sessions.erase(token);
        }
        setCookie = "session_token=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT; SameSite=Lax; HttpOnly; Secure";
        redirectTo("/", setCookie);
        return;
    }

    if (path == "/login" && method == "POST") {
        std::string body = parseRequestBody(request);
        auto formData = parseFormData(body);
        std::string username = trim(formData["username"]);
        std::string password = formData["password"];

        if (isValidUsername(username) && !password.empty()) {
            auto it = g_users.find(username);  // g_users is read-only after startup
            if (it != g_users.end() && verifyPassword(password, it->second)) {
                std::string sessionToken = generateSessionToken();
                if (sessionToken.empty()) {
                    sendResponse(ssl, "500 Internal Server Error", "text/html",
                        "<html><body><h1>500 Internal Server Error</h1></body></html>");
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(g_sessionsMutex);
                    g_sessions[sessionToken] = Session{username, std::chrono::steady_clock::now() + kSessionLifetime};
                }
                setCookie = "session_token=" + sessionToken + "; Path=/; SameSite=Lax; HttpOnly; Secure";
                redirectTo("/dashboard", setCookie);
                return;
            }
        }
        redirectTo("/?error=invalid");
        return;
    }

    if (path == "/dashboard" && method == "GET") {
        if (authUser.empty()) {
            redirectTo("/");
            return;
        }
        // Serve dashboard HTML from pages_dashboard module
        sendResponse(ssl, "200 OK", "text/html", getDashboardPage(), {}, setCookie);
        return;
    }

    if (path == "/holiday" && method == "GET") {
        if (authUser.empty()) {
            redirectTo("/");
            return;
        }
        // Serve holiday HTML from pages_holiday module
        sendResponse(ssl, "200 OK", "text/html", getHolidayPage(), {}, setCookie);
        return;
    }

    if (path == "/holiday/key" && method == "GET") {
        if (authUser.empty()) {
            sendResponse(ssl, "401 Unauthorized", "application/json", "{\"error\":\"Unauthorized\"}", {}, setCookie);
            return;
        }
        fs::path keyFile = g_usersRoot / authUser / ".festivo_key";
        std::string key;
        if (fs::exists(keyFile)) {
            std::ifstream kf(keyFile);
            std::getline(kf, key);
            kf.close();
        }
        std::ostringstream json;
        json << "{\"api_key\":\"" << escapeJsonString(key) << "\"}";
        sendResponse(ssl, "200 OK", "application/json", json.str(), {}, setCookie);
        return;
    }

    if (path == "/holiday/key" && method == "POST") {
        if (authUser.empty()) {
            sendResponse(ssl, "401 Unauthorized", "application/json", "{\"error\":\"Unauthorized\"}", {}, setCookie);
            return;
        }
        std::string body = parseRequestBody(request);
        auto formData = parseFormData(body);
        std::string api_key = trim(formData["api_key"]);
        if (!api_key.empty() && !isSafeToken(api_key, 128)) {
            sendResponse(ssl, "400 Bad Request", "application/json", "{\"error\":\"Invalid api_key\"}", {}, setCookie);
            return;
        }
        fs::path userFolder = g_usersRoot / authUser;
        fs::create_directories(userFolder);
        fs::path keyFile = userFolder / ".festivo_key";
        std::ofstream out(keyFile);
        out << api_key;
        out.close();
        sendResponse(ssl, "200 OK", "application/json", "{\"ok\":true}", {}, setCookie);
        return;
    }

    if (path == "/holiday/next" && method == "GET") {
        if (authUser.empty()) {
            sendResponse(ssl, "401 Unauthorized", "application/json", "{\"error\":\"Unauthorized\"}", {}, setCookie);
            return;
        }

        // parse query string manually from the request start line
        std::string requestLine;
        std::istringstream rs(request);
        std::getline(rs, requestLine);
        std::istringstream r2(requestLine);
        std::string method2, fullpath;
        r2 >> method2 >> fullpath;
        std::string query;
        size_t qpos = fullpath.find('?');
        if (qpos != std::string::npos) query = fullpath.substr(qpos+1);

        auto parseQS = [&](const std::string& qs){
            std::unordered_map<std::string,std::string> m;
            size_t pos = 0;
            while (pos < qs.size()) {
                size_t amp = qs.find('&', pos);
                std::string pair = qs.substr(pos, amp==std::string::npos? std::string::npos : amp-pos);
                size_t eq = pair.find('=');
                if (eq!=std::string::npos) {
                    std::string k = decodeUrl(pair.substr(0,eq));
                    std::string v = decodeUrl(pair.substr(eq+1));
                    m[k]=v;
                }
                if (amp==std::string::npos) break;
                pos = amp+1;
            }
            return m;
        };

        auto qs = parseQS(query);
        std::string api_key = qs.count("api_key") ? qs["api_key"] : "";
        std::string country = qs.count("country") ? qs["country"] : "US";
        int year = 0;
        if (qs.count("year") && !qs["year"].empty()) {
            try {
                year = std::stoi(qs["year"]);
            } catch (...) {
                year = -1;  // rejected by the archival-year check below
            }
        }
        std::string as_of = qs.count("as_of") ? qs["as_of"] : "";

        // If user didn't provide an api_key param, try per-account saved key
        if (api_key.empty()) {
            fs::path kf = g_usersRoot / authUser / ".festivo_key";
            if (fs::exists(kf)) {
                std::ifstream kif(kf);
                std::getline(kif, api_key);
                api_key = trim(api_key);
            }
        }

        if (api_key.empty()) {
            sendResponse(ssl, "400 Bad Request", "application/json", "{\"error\":\"Missing api_key\"}", {}, setCookie);
            return;
        }

        // These values are placed into the outbound Festivo URL, so only allow plain tokens.
        if (!isSafeToken(api_key, 128)) {
            sendResponse(ssl, "400 Bad Request", "application/json", "{\"error\":\"Invalid api_key\"}", {}, setCookie);
            return;
        }
        if (country.size() < 2 || country.size() > 3 ||
            !std::all_of(country.begin(), country.end(), [](unsigned char c) { return std::isalpha(c) != 0; })) {
            sendResponse(ssl, "400 Bad Request", "application/json", "{\"error\":\"Invalid country code\"}", {}, setCookie);
            return;
        }

        // Enforce archival-only years
        std::vector<int> archivalYears = {2025, 2024, 2023, 2022, 2021};
        auto isArchival = [&](int y){ for (int v : archivalYears) if (v==y) return true; return false; };

        if (year != 0 && !isArchival(year)) {
            std::ostringstream err;
            err << "{\"error\":\"This server only provides archival holiday data for years: ";
            for (size_t i=0;i<archivalYears.size();++i){ if(i) err<<","; err<<archivalYears[i]; }
            err << "\"}";
            sendResponse(ssl, "400 Bad Request", "application/json", err.str(), {}, setCookie);
            return;
        }

        // Helper to run a Festivo query for a specific year and return response body
        // Uses WinHTTP directly instead of shelling out to curl, so no request value ever
        // reaches a command interpreter.
        auto fetch_for_year = [&](int y)->std::string{
            std::ostringstream festPath;
            festPath << "/public-holidays/v3/list?api_key=" << api_key << "&country=" << country << "&year=" << y;
            return httpsGet(L"api.getfestivo.com", festPath.str());
        };

        // Determine which years to try: either the provided archival year, or the full archival list
        std::vector<int> tryYears;
        if (year != 0) tryYears.push_back(year);
        else tryYears = archivalYears;

        std::vector<std::pair<std::string,std::string>> foundItems;
        int foundYear = 0;
        std::string foundBody;
        for (int y : tryYears) {
            std::string body = fetch_for_year(y);
            if (body.empty()) continue;
            size_t hpos = body.find("\"holidays\"");
            if (hpos==std::string::npos) continue;

            // extract date/name pairs by parsing each holiday object and
            // only considering top-level keys (avoid nested "weekday"->"date"->"name")
            std::vector<std::pair<std::string,std::string>> items;
            size_t arrStart = body.find('[', hpos);
            if (arrStart != std::string::npos) {
                size_t p = arrStart + 1;
                while (p < body.size()) {
                    // find next object start
                    size_t objStart = body.find('{', p);
                    if (objStart == std::string::npos) break;
                    // make sure we didn't pass the end of the array
                    size_t arrEnd = body.find(']', p);
                    if (arrEnd != std::string::npos && objStart > arrEnd) break;

                    // find matching closing brace for this object
                    int depth = 0;
                    size_t i = objStart;
                    bool started = false;
                    for (; i < body.size(); ++i) {
                        char ch = body[i];
                        if (ch == '{') { ++depth; started = true; }
                        else if (ch == '}') { --depth; if (started && depth == 0) { ++i; break; } }
                    }
                    if (i > body.size()) break;
                    size_t objEnd = i; // one past the closing '}'
                    std::string obj = body.substr(objStart, objEnd - objStart);

                    // scan top-level keys within obj (top-level = nesting depth == 1)
                    std::string dateVal, nameVal;
                    int nest = 0;
                    for (size_t j = 0; j < obj.size(); ++j) {
                        char ch = obj[j];
                        if (ch == '{') { ++nest; continue; }
                        if (ch == '}') { --nest; continue; }
                        if (ch == '"' && nest == 1) {
                            size_t k = obj.find('"', j+1);
                            if (k == std::string::npos) break;
                            std::string key = obj.substr(j+1, k-j-1);
                            size_t colon = obj.find(':', k+1);
                            if (colon == std::string::npos) break;
                            size_t valStart = colon + 1;
                            while (valStart < obj.size() && std::isspace(static_cast<unsigned char>(obj[valStart]))) ++valStart;
                            if (valStart >= obj.size()) break;
                            if (obj[valStart] == '"') {
                                // extract string value, handling escaped quotes
                                size_t vq1 = valStart;
                                size_t scan = vq1 + 1;
                                size_t vq2 = std::string::npos;
                                while (scan < obj.size()) {
                                    size_t posq = obj.find('"', scan);
                                    if (posq == std::string::npos) break;
                                    // count backslashes before posq
                                    size_t back = posq;
                                    int backslashes = 0;
                                    while (back > vq1 && obj[back-1] == '\\') { ++backslashes; --back; }
                                    if ((backslashes % 2) == 0) { vq2 = posq; break; }
                                    scan = posq + 1;
                                }
                                if (vq2 == std::string::npos) break;
                                std::string val = obj.substr(vq1+1, vq2 - vq1 - 1);
                                if (key == "date") dateVal = val;
                                else if (key == "name") nameVal = val;
                                j = vq2;
                            } else {
                                // non-string value - skip
                                j = colon;
                            }
                        }
                    }

                    if (!dateVal.empty() && !nameVal.empty()) {
                        items.emplace_back(dateVal, nameVal);
                    }

                    p = objEnd;
                }
            }

            if (items.empty()) continue;

            // choose based on as_of if provided, else return earliest in that year
            std::string pickDate = items[0].first;
            std::string pickName = items[0].second;
            if (!as_of.empty()) {
                // normalize as_of to YYYY-MM-DD if possible (assume user passed correctly)
                for (auto &it : items) {
                    if (it.first >= as_of) { pickDate = it.first; pickName = it.second; break; }
                }
            }

            foundItems.emplace_back(pickDate, pickName);
            foundYear = y;
            foundBody = body;
            break;
        }

        if (foundItems.empty()) {
            sendResponse(ssl, "200 OK", "application/json", "{\"error\":\"No holidays found (archival only)\"}", {}, setCookie);
            return;
        }

        auto best = foundItems[0];
        std::ostringstream outjson;
        outjson << "{\"name\":\"" << escapeJsonString(best.second) << "\",\"date\":\"" << escapeJsonString(best.first) << "\",\"year\":" << foundYear;
        if (!foundBody.empty()) {
            outjson << ",\"festivo_raw\":\"" << escapeJsonString(foundBody) << "\"";
        }
        outjson << "}";
        sendResponse(ssl, "200 OK", "application/json", outjson.str(), {}, setCookie);
        return;
    }

    if (path == "/session" && method == "GET") {
        if (authUser.empty()) {
            sendResponse(ssl, "401 Unauthorized", "application/json",
                "{\"error\":\"Unauthorized\"}", {}, setCookie);
            return;
        }

        fs::path userFolder = g_usersRoot / authUser;
        fs::create_directories(userFolder);

        std::vector<std::string> entries;
        for (auto& entry : fs::directory_iterator(userFolder)) {
            std::string entryName = entry.path().filename().string();
            if (entry.is_directory()) {
                entryName += "/";
            }
            entries.push_back(entryName);
        }
        std::ostringstream json;
        json << "{\"folderName\":\"" << authUser << "\",\"entries\":[";
        for (size_t i = 0; i < entries.size(); ++i) {
            json << "\"" << escapeJsonString(entries[i]) << "\"";
            if (i + 1 < entries.size()) {
                json << ",";
            }
        }
        json << "]}";
        sendResponse(ssl, "200 OK", "application/json", json.str(), {}, setCookie);
        return;
    }

    bool isDownload = false;
    std::string relativePath;
    if (path.rfind("/files/", 0) == 0) {
        relativePath = path.substr(strlen("/files/"));
    } else if (path.rfind("/download/", 0) == 0) {
        relativePath = path.substr(strlen("/download/"));
        isDownload = true;
    }

    if (!relativePath.empty()) {
        if (authUser.empty()) {
            sendResponse(ssl, "401 Unauthorized", "text/html",
                "<html><body><h1>401 Unauthorized</h1></body></html>", {}, setCookie);
            return;
        }

        relativePath = decodeUrl(relativePath);
        if (relativePath.empty() || relativePath.find("..") != std::string::npos || relativePath.front() == '/') {
            sendResponse(ssl, "400 Bad Request", "text/html",
                "<html><body><h1>400 Bad Request</h1></body></html>", {}, setCookie);
            return;
        }

        fs::path userFolder = g_usersRoot / authUser;
        fs::create_directories(userFolder);
        fs::path requestedPath = userFolder / fs::path(relativePath);
        if (!pathInsideUserFolder(requestedPath, userFolder) || !fs::exists(requestedPath) || fs::is_directory(requestedPath)) {
            sendResponse(ssl, "404 Not Found", "text/html",
                "<html><body><h1>404 Not Found</h1></body></html>", {}, setCookie);
            return;
        }

        std::string contentType = getContentType(requestedPath);
        std::vector<std::string> extraHeaders;
        if (isDownload) {
            std::string filename = requestedPath.filename().string();
            extraHeaders.push_back("Content-Disposition: attachment; filename=\"" + escapeHeaderValue(filename) + "\"");
        }
        if (!sendFile(ssl, requestedPath, contentType, extraHeaders, setCookie)) {
            sendResponse(ssl, "500 Internal Server Error", "text/html",
                "<html><body><h1>500 Internal Server Error</h1></body></html>", {}, setCookie);
            return;
        }
        return;
    }

    sendResponse(ssl, "404 Not Found", "text/html",
        "<html><body><h1>404 Not Found</h1></body></html>", {}, setCookie);
}

// Thread entry point for each accepted connection. Owns the SSL object and socket:
// the socket handle is read *before* SSL_free, and an exception in a handler
// (e.g. a filesystem error) cannot kill the process or leak the connection.
static void handleClient(SSL* ssl) {
    SOCKET clientSocket = static_cast<SOCKET>(SSL_get_fd(ssl));
    try {
        handleRequest(ssl);
    } catch (const std::exception& e) {
        std::cout << "[ERROR] request handler threw: " << e.what() << std::endl;
        sendResponse(ssl, "500 Internal Server Error", "text/html",
            "<html><body><h1>500 Internal Server Error</h1></body></html>");
    } catch (...) {
        std::cout << "[ERROR] request handler threw an unknown exception" << std::endl;
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
    closesocket(clientSocket);
}

static std::string getClientIP(SOCKET clientSocket) {
    sockaddr_in clientAddr;
    int addrLen = sizeof(clientAddr);
    if (getpeername(clientSocket, (sockaddr*)&clientAddr, &addrLen) == 0) {
        char ipStr[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));
        return std::string(ipStr);
    }
    return "unknown";
}

void runServer(unsigned short port) {
    g_usersRoot = fs::current_path() / "user_data";
    fs::create_directories(g_usersRoot);

    g_credentialsPath = fs::current_path() / "users.txt";
    loadUserCredentials();

    SSL_load_error_strings();
    OpenSSL_add_ssl_algorithms();

    const SSL_METHOD* method = TLS_server_method();
    SSL_CTX* ctx = SSL_CTX_new(method);
    if (!ctx) {
        std::cout << "Unable to create SSL context" << std::endl;
        ERR_print_errors_fp(stderr);
        return;
    }

    SSL_CTX_set_ecdh_auto(ctx, 1);

    if (SSL_CTX_use_certificate_file(ctx, "cert.pem", SSL_FILETYPE_PEM) <= 0) {
        std::cout << "Unable to load certificate" << std::endl;
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return;
    }

    if (SSL_CTX_use_PrivateKey_file(ctx, "key.pem", SSL_FILETYPE_PEM) <= 0) {
        std::cout << "Unable to load private key" << std::endl;
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return;
    }

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) {
        std::cout << "WSAStartup failed" << std::endl;
        SSL_CTX_free(ctx);
        return;
    }

    SOCKET serverSocket = socket(AF_INET, SOCK_STREAM, 0);
    if (serverSocket == INVALID_SOCKET) {
        std::cout << "Socket creation failed: " << WSAGetLastError() << std::endl;
        WSACleanup();
        SSL_CTX_free(ctx);
        return;
    }

    // allow quick reuse of the port after close
    {
        int opt = 1;
        setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
    }

    sockaddr_in serverAddr;
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);
    serverAddr.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (::bind(serverSocket, (sockaddr*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        std::cout << "Bind failed: " << WSAGetLastError() << std::endl;
        closesocket(serverSocket);
        WSACleanup();
        SSL_CTX_free(ctx);
        return;
    }

    if (::listen(serverSocket, SOMAXCONN) == SOCKET_ERROR) {
        std::cout << "Listen failed: " << WSAGetLastError() << std::endl;
        closesocket(serverSocket);
        WSACleanup();
        SSL_CTX_free(ctx);
        return;
    }

    std::cout << "Server listening on port " << port << " (HTTPS)" << std::endl;

    // set running flag and register console handler so closing the console frees the port
    g_running.store(true);
    g_serverSocket = serverSocket;
    SetConsoleCtrlHandler(consoleHandler, TRUE);

    while (g_running.load()) {
        SOCKET clientSocket = ::accept(serverSocket, nullptr, nullptr);
        if (clientSocket == INVALID_SOCKET) {
            int err = WSAGetLastError();
            if (!g_running.load()) break; // exiting due to shutdown
            std::cout << "Accept failed: " << err << std::endl;
            continue;
        }

    SSL* ssl = SSL_new(ctx);
    SSL_set_fd(ssl, clientSocket);

    if (SSL_accept(ssl) <= 0) {
    int err = SSL_get_error(ssl, -1);

    unsigned long opensslErr = ERR_get_error();
    if (opensslErr != 0) {
        char buf[256];
        ERR_error_string_n(opensslErr, buf, sizeof(buf));

        std::string msg(buf);

        // Ignore harmless client-side TLS shutdown/alert noise
        if (msg.find("alert certificate unknown") == std::string::npos &&
            msg.find("tls alert") == std::string::npos) {
            std::cout << "[SSL ERROR] " << msg << std::endl;
        }
    }

    SSL_free(ssl);
    closesocket(clientSocket);
    continue;
    }

    std::thread t(handleClient, ssl);
    t.detach();
}

    // cleanup listening socket (might have been closed by console handler already)
    if (serverSocket != INVALID_SOCKET) {
        shutdown(serverSocket, SD_BOTH);
        closesocket(serverSocket);
        serverSocket = INVALID_SOCKET;
    }
    g_serverSocket = INVALID_SOCKET;
    SetConsoleCtrlHandler(consoleHandler, FALSE);
    WSACleanup();
    SSL_CTX_free(ctx);
    EVP_cleanup();
}
