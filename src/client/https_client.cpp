#include "hs/client/https_client.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <wincrypt.h>
#include <windows.h>
#include <winsock2.h>
#else
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include "hs/security/path_guard.hpp"  // utf8FromPath
#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <ctime>
#include <memory>
#include <string_view>

namespace hs::client {

namespace {

std::string opensslErrors(std::string_view what) {
    std::string out(what);
    unsigned long code = 0;  // NOLINT(google-runtime-int): OpenSSL's type
    while ((code = ERR_get_error()) != 0) {
        std::array<char, 256> buf{};
        ERR_error_string_n(code, buf.data(), buf.size());
        out += ": ";
        out += buf.data();
    }
    return out;
}

struct CtxDeleter {
    void operator()(SSL_CTX* c) const { SSL_CTX_free(c); }
};
struct BioDeleter {
    void operator()(BIO* b) const { BIO_free_all(b); }
};
struct AddrDeleter {
    void operator()(BIO_ADDRINFO* a) const { BIO_ADDRINFO_free(a); }
};
struct SslDeleter {
    void operator()(SSL* s) const { SSL_free(s); }
};

#ifdef _WIN32
// OpenSSL doesn't read the Windows certificate store; copy its trusted roots in.
void loadSystemTrust(SSL_CTX* ctx) {
    HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
    if (store == nullptr) throw ClientError("cannot open the Windows ROOT certificate store");
    X509_STORE* x509Store = SSL_CTX_get_cert_store(ctx);
    int added = 0;
    for (PCCERT_CONTEXT cert = CertEnumCertificatesInStore(store, nullptr); cert != nullptr;
         cert = CertEnumCertificatesInStore(store, cert)) {
        const unsigned char* der = cert->pbCertEncoded;
        X509* x = d2i_X509(nullptr, &der,
                           static_cast<long>(cert->cbCertEncoded));  // NOLINT(google-runtime-int)
        if (x == nullptr) continue;
        if (X509_STORE_add_cert(x509Store, x) == 1) ++added;
        X509_free(x);
    }
    CertCloseStore(store, 0);
    ERR_clear_error();  // duplicates in the store raise harmless errors
    if (added == 0) throw ClientError("no trusted roots in the Windows certificate store");
}
#else
void loadSystemTrust(SSL_CTX* ctx) {
    if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
        throw ClientError(opensslErrors("cannot load the system trust store"));
    }
}
#endif

void setReadTimeout(int fd, std::chrono::milliseconds timeout) {
#ifdef _WIN32
    const auto ms = static_cast<DWORD>(timeout.count());
    setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms),
               sizeof ms);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms),
               sizeof ms);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
#else
    timeval tv{};
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    tv.tv_sec = secs.count();
    tv.tv_usec = std::chrono::duration_cast<std::chrono::microseconds>(timeout - secs).count();
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

// Strict chunked decoding of a complete body; throws on malformed framing.
std::string decodeChunked(std::string_view in, std::size_t maxBytes) {
    std::string out;
    for (;;) {
        const std::size_t eol = in.find("\r\n");
        if (eol == std::string_view::npos) throw ClientError("truncated chunked body");
        std::string_view sizeText = in.substr(0, eol);
        if (const auto semi = sizeText.find(';'); semi != std::string_view::npos) {
            sizeText = sizeText.substr(0, semi);  // ignore chunk extensions
        }
        sizeText = utils::trimOws(sizeText);
        std::size_t size = 0;
        const auto [end, ec] =
            std::from_chars(sizeText.data(), sizeText.data() + sizeText.size(), size, 16);
        if (sizeText.empty() || ec != std::errc{} || end != sizeText.data() + sizeText.size()) {
            throw ClientError("malformed chunk size");
        }
        in.remove_prefix(eol + 2);
        if (size == 0) return out;  // trailers, if any, are ignored
        if (size > maxBytes - out.size() || in.size() < size + 2)
            throw ClientError("truncated or oversized chunk");
        out.append(in.substr(0, size));
        if (in.substr(size, 2) != "\r\n") throw ClientError("malformed chunk terminator");
        in.remove_prefix(size + 2);
    }
}

// Waits for a non-blocking connect to finish. Not BIO_socket_wait: that only watches
// for writability, but Windows reports a *refused* connect through the error set, so
// a dead address would stall until the deadline. poll/WSAPoll report both.
bool waitForConnect(int sock, time_t deadline) {
    for (;;) {
        const auto left = deadline - time(nullptr);
        if (left <= 0) return false;
        const int ms = static_cast<int>(std::min<time_t>(left, 3600) * 1000);
#ifdef _WIN32
        WSAPOLLFD p{};
        p.fd = static_cast<SOCKET>(sock);
        p.events = POLLWRNORM;
        const int r = WSAPoll(&p, 1, ms);
#else
        pollfd p{};
        p.fd = sock;
        p.events = POLLOUT;
        const int r = poll(&p, 1, ms);
#endif
        if (r > 0) return (p.revents & (POLLERR | POLLHUP)) == 0;
        if (r == 0) return false;  // deadline reached
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return false;
    }
}

// Connects one socket to `addr` without blocking past `deadline`. Returns the socket,
// or -1 (with `why` set) if this address can't be reached.
int connectTo(const BIO_ADDRINFO* addr, time_t deadline, std::string& why) {
    const int sock = BIO_socket(BIO_ADDRINFO_family(addr), BIO_ADDRINFO_socktype(addr),
                                BIO_ADDRINFO_protocol(addr), 0);
    if (sock == -1) {  // OpenSSL reports INVALID_SOCKET as -1 on every platform
        why = opensslErrors("socket");
        return -1;
    }
    BIO_socket_nbio(sock, 1);
    // BIO_SOCK_NONBLOCK matters: without it BIO_connect switches the socket back to blocking.
    if (BIO_connect(sock, BIO_ADDRINFO_address(addr), BIO_SOCK_NONBLOCK | BIO_SOCK_NODELAY) != 1) {
        if (BIO_sock_should_retry(-1) == 0) {  // refused or unreachable right away
            why = opensslErrors("connect");
            BIO_closesocket(sock);
            return -1;
        }
        // In progress: wait for the outcome, then confirm it with SO_ERROR.
        if (!waitForConnect(sock, deadline) || BIO_sock_error(sock) != 0) {
            why = "connection failed or timed out";
            BIO_closesocket(sock);
            return -1;
        }
    }
    ERR_clear_error();
    return sock;
}

}  // namespace

HttpsResponse httpsGet(const HttpsRequest& request) {
    if (request.host.empty() || request.pathAndQuery.empty() ||
        request.pathAndQuery.front() != '/') {
        throw ClientError("invalid request");
    }
    for (const char c : request.host + request.pathAndQuery) {
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7F)
            throw ClientError("invalid character in request");
    }
    std::string req = "GET " + request.pathAndQuery + " HTTP/1.1\r\nHost: " + request.host +
                      "\r\nUser-Agent: hs-client/1.0\r\nConnection: close\r\n";
    for (const auto& [name, value] : request.headers) {
        if (!utils::isToken(name) || value.find_first_of("\r\n") != std::string::npos) {
            throw ClientError("invalid request header");
        }
        req.append(name).append(": ").append(value).append("\r\n");
    }
    req += "\r\n";

    ERR_clear_error();
    const std::unique_ptr<SSL_CTX, CtxDeleter> ctx(SSL_CTX_new(TLS_client_method()));
    if (!ctx) throw ClientError(opensslErrors("SSL_CTX_new"));
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_options(ctx.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);  // framing is checked below
    if (request.caFile.empty()) {
        loadSystemTrust(ctx.get());
    } else if (SSL_CTX_load_verify_file(ctx.get(),
                                        security::utf8FromPath(request.caFile).c_str()) != 1) {
        throw ClientError(opensslErrors("cannot load CA file"));
    }

    // Resolve once, then try every address in order (e.g. "localhost" -> ::1, then
    // 127.0.0.1), moving on as soon as one is refused, all within one deadline.
    BIO_ADDRINFO* addrs = nullptr;
    const std::string portText = std::to_string(request.port);
    if (BIO_lookup_ex(request.host.c_str(), portText.c_str(), BIO_LOOKUP_CLIENT, AF_UNSPEC,
                      SOCK_STREAM, 0, &addrs) != 1) {
        throw ClientError(opensslErrors("cannot resolve " + request.host));
    }
    const std::unique_ptr<BIO_ADDRINFO, AddrDeleter> addrList(addrs);
    const auto seconds = std::max<long long>(1, (request.timeout.count() + 999) / 1000);
    const time_t deadline = time(nullptr) + static_cast<time_t>(seconds);

    int sock = -1;
    std::string why = "no addresses for " + request.host;
    for (const BIO_ADDRINFO* ai = addrList.get(); ai != nullptr && sock < 0;
         ai = BIO_ADDRINFO_next(ai)) {
        sock = connectTo(ai, deadline, why);
        if (sock < 0 && time(nullptr) >= deadline) break;
    }
    if (sock < 0) throw ClientError("cannot connect to " + request.host + ": " + why);

    // TLS over the connected socket. SSL_free closes the socket (BIO_CLOSE).
    const std::unique_ptr<SSL, SslDeleter> ssl(SSL_new(ctx.get()));
    BIO* sockBio = BIO_new_socket(sock, BIO_CLOSE);
    if (!ssl || sockBio == nullptr) {
        BIO_free(sockBio);
        BIO_closesocket(sock);
        throw ClientError(opensslErrors("SSL_new"));
    }
    SSL_set_bio(ssl.get(), sockBio, sockBio);
    if (SSL_set1_host(ssl.get(), request.host.c_str()) != 1)
        throw ClientError(opensslErrors("SSL_set1_host"));
    std::string sni = request.host;
    SSL_ctrl(ssl.get(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, sni.data());
    SSL_set_connect_state(ssl.get());
    for (;;) {
        const int r = SSL_do_handshake(ssl.get());
        if (r == 1) break;
        const int err = SSL_get_error(ssl.get(), r);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            const long verify = SSL_get_verify_result(ssl.get());  // NOLINT(google-runtime-int)
            std::string msg = opensslErrors("TLS handshake with " + request.host + " failed");
            if (verify != X509_V_OK)
                msg += std::string(" [verify: ") + X509_verify_cert_error_string(verify) + "]";
            throw ClientError(msg);
        }
        if (BIO_socket_wait(sock, err == SSL_ERROR_WANT_READ ? 1 : 0, deadline) <= 0) {
            throw ClientError("TLS handshake with " + request.host + " timed out");
        }
    }

    // Connected and verified. Blocking I/O from here, each read/write bounded by the timeout.
    BIO_socket_nbio(sock, 0);
    setReadTimeout(sock, request.timeout);

    std::size_t written = 0;
    if (SSL_write_ex(ssl.get(), req.data(), req.size(), &written) != 1 || written != req.size()) {
        throw ClientError(opensslErrors("write failed"));
    }

    std::string raw;
    const std::size_t cap =
        request.maxResponseBytes + (std::size_t{64} * 1024);  // body + head allowance
    std::array<char, std::size_t{16} * 1024> buf{};
    for (;;) {
        std::size_t got = 0;
        if (SSL_read_ex(ssl.get(), buf.data(), buf.size(), &got) == 1) {
            raw.append(buf.data(), got);
            if (raw.size() > cap) throw ClientError("response too large");
            continue;
        }
        const int err = SSL_get_error(ssl.get(), 0);
        // With SSL_OP_IGNORE_UNEXPECTED_EOF a missing close_notify also reads as EOF, so
        // the framing checks below must be satisfied for the response to count.
        if (err == SSL_ERROR_ZERO_RETURN) break;
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
            throw ClientError("read timed out");
        throw ClientError(opensslErrors("read failed"));
    }

    const std::size_t headEnd = raw.find("\r\n\r\n");
    if (headEnd == std::string::npos) throw ClientError("no complete response head");
    const std::string_view head(raw.data(), headEnd);
    const std::string_view bodyRaw = std::string_view(raw).substr(headEnd + 4);

    HttpsResponse response;
    std::size_t lineEnd = head.find("\r\n");
    const std::string_view statusLine = head.substr(0, lineEnd);
    if (statusLine.size() < 12 || !statusLine.starts_with("HTTP/1.") || statusLine[8] != ' ') {
        throw ClientError("malformed status line");
    }
    const auto [sEnd, sEc] =
        std::from_chars(statusLine.data() + 9, statusLine.data() + 12, response.status);
    if (sEc != std::errc{} || response.status < 100 || response.status > 599)
        throw ClientError("malformed status");
    while (lineEnd != std::string_view::npos) {
        const std::size_t next = head.find("\r\n", lineEnd + 2);
        const std::string_view line =
            head.substr(lineEnd + 2, next == std::string_view::npos ? std::string_view::npos
                                                                    : next - lineEnd - 2);
        lineEnd = next;
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
            throw ClientError("malformed header line");
        response.headers.add(std::string(line.substr(0, colon)),
                             std::string(utils::trimOws(line.substr(colon + 1))));
    }

    if (response.headers.hasToken("transfer-encoding", "chunked")) {
        response.body = decodeChunked(bodyRaw, request.maxResponseBytes);
    } else if (const auto cl = response.headers.get("content-length")) {
        std::size_t len = 0;
        const auto [e, ec] = std::from_chars(cl->data(), cl->data() + cl->size(), len);
        if (ec != std::errc{} || e != cl->data() + cl->size())
            throw ClientError("malformed Content-Length");
        if (len > request.maxResponseBytes) throw ClientError("response too large");
        if (bodyRaw.size() < len) throw ClientError("truncated body");
        response.body = std::string(bodyRaw.substr(0, len));
    } else {
        if (bodyRaw.size() > request.maxResponseBytes) throw ClientError("response too large");
        response.body = std::string(bodyRaw);  // delimited by close
    }
    return response;
}

}  // namespace hs::client
