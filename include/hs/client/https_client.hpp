#pragma once

// A small blocking HTTPS client for server-side calls to upstream APIs (built with
// HS_HAS_TLS). Deliberately minimal: GET only, one request per connection.
//
// Security properties:
//   - certificate chain and hostname are always verified (there is no switch to turn
//     that off); TLS 1.2 minimum; SNI sent;
//   - trust anchors: the system store (OpenSSL's default paths on Unix, the Windows
//     "ROOT" certificate store on Windows), or a specific CA file;
//   - every phase is bounded: connect + handshake timeout, per-read timeout, and a cap
//     on the response size, so a slow or hostile upstream can't hang or exhaust us;
//   - the response is framed strictly (Content-Length or chunked); a body cut short
//     is an error, never silently returned.

#include "hs/http/headers.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace hs::client {

class ClientError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct HttpsRequest {
    std::string host;  // DNS name or IP literal; verified against the certificate
    std::uint16_t port = 443;
    std::string pathAndQuery = "/";  // must start with '/'; caller encodes it
    std::vector<std::pair<std::string, std::string>> headers{};
    std::chrono::milliseconds timeout{10'000};  // connect + handshake, and each read
    std::size_t maxResponseBytes = std::size_t{4} * 1024 * 1024;
    std::filesystem::path caFile{};  // empty: system trust store
};

struct HttpsResponse {
    int status = 0;
    http::Headers headers;
    std::string body;
};

/// Performs the GET. Any non-HTTP outcome (DNS, connect, TLS, verification, timeout,
/// oversize or malformed response) throws ClientError. HTTP error statuses (404, 500)
/// are returned normally.
[[nodiscard]] HttpsResponse httpsGet(const HttpsRequest& request);

}  // namespace hs::client
