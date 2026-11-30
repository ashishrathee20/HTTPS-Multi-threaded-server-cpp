#include "tls_test_support.hpp"

#include "hs/security/path_guard.hpp"  // utf8FromPath

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <array>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace hs::test {

namespace {

using namespace std::chrono_literals;

std::string drainErrors() {
    std::string out;
    unsigned long code = 0;  // NOLINT(google-runtime-int): OpenSSL's type
    while ((code = ERR_get_error()) != 0) {
        std::array<char, 256> buf{};
        ERR_error_string_n(code, buf.data(), buf.size());
        if (!out.empty()) out += "; ";
        out += buf.data();
    }
    return out;
}

const unsigned char* asBytes(std::string_view s) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): OpenSSL takes unsigned char
    return reinterpret_cast<const unsigned char*>(s.data());
}

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(std::string("TestPki: ") + what + ": " + drainErrors());
}

struct KeyDeleter {
    void operator()(EVP_PKEY* k) const { EVP_PKEY_free(k); }
};
struct CertDeleter {
    void operator()(X509* c) const { X509_free(c); }
};
using Key = std::unique_ptr<EVP_PKEY, KeyDeleter>;
using Cert = std::unique_ptr<X509, CertDeleter>;

Key newKey() {
    // EVP_EC_gen() is a macro with a C-style cast; call the function directly.
    Key key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"));
    check(key != nullptr, "keygen");
    return key;
}

void addExtension(X509* cert, X509V3_CTX* ctx, int nid, const char* value) {
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, ctx, nid, value);
    check(ext != nullptr, "extension");
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
}

// issuer == nullptr: self-signed CA.
Cert newCert(EVP_PKEY* key, const char* commonName, X509* issuer, EVP_PKEY* issuerKey,
             long serial) {
    Cert cert(X509_new());
    check(cert != nullptr, "X509_new");
    X509_set_version(cert.get(), 2);  // v3
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 24L * 3600);
    X509_set_pubkey(cert.get(), key);
    // A separate name, then set: OpenSSL 4 returns the certificate's own subject name as
    // const, so it can no longer be edited in place. This works on 3.x and 4.x alike.
    const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(),
                                                                     X509_NAME_free);
    check(name != nullptr, "X509_NAME_new");
    X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, asBytes(commonName), -1, -1, 0);
    X509_set_subject_name(cert.get(), name.get());  // copies
    X509_set_issuer_name(cert.get(),
                         issuer != nullptr ? X509_get_subject_name(issuer) : name.get());

    X509V3_CTX ctx{};
    X509V3_set_ctx(&ctx, issuer != nullptr ? issuer : cert.get(), cert.get(), nullptr, nullptr, 0);
    const bool isCa = issuer == nullptr;
    addExtension(cert.get(), &ctx, NID_basic_constraints,
                 isCa ? "critical,CA:TRUE" : "critical,CA:FALSE");
    addExtension(cert.get(), &ctx, NID_key_usage,
                 isCa ? "critical,keyCertSign,cRLSign" : "critical,digitalSignature");
    addExtension(cert.get(), &ctx, NID_subject_key_identifier, "hash");
    if (!isCa) {
        addExtension(cert.get(), &ctx, NID_ext_key_usage, "serverAuth");
        addExtension(cert.get(), &ctx, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1,IP:::1");
        addExtension(cert.get(), &ctx, NID_authority_key_identifier, "keyid:always");
    }
    check(X509_sign(cert.get(), issuerKey != nullptr ? issuerKey : key, EVP_sha256()) > 0, "sign");
    return cert;
}

void writeCert(const std::filesystem::path& path, X509* cert) {
    BIO* bio = BIO_new_file(security::utf8FromPath(path).c_str(), "w");
    check(bio != nullptr, "open cert file");
    const bool ok = PEM_write_bio_X509(bio, cert) == 1;
    BIO_free(bio);
    check(ok, "write cert");
}

void writeKey(const std::filesystem::path& path, EVP_PKEY* key) {
    BIO* bio = BIO_new_file(security::utf8FromPath(path).c_str(), "w");
    check(bio != nullptr, "open key file");
    const bool ok = PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
    BIO_free(bio);
    check(ok, "write key");
}

}  // namespace

TestPki::TestPki() {
    const Key caKey = newKey();
    const Cert ca = newCert(caKey.get(), "hs test CA", nullptr, nullptr, 1);
    const Key serverKey = newKey();
    const Cert server = newCert(serverKey.get(), "localhost", ca.get(), caKey.get(), 2);
    const Key other = newKey();
    writeCert(caCert(), ca.get());
    writeCert(serverCert(), server.get());
    writeKey(this->serverKey(), serverKey.get());
    writeKey(otherKey(), other.get());
    dir_.write("garbage.pem", "this is not a certificate\n");
}

// ---- TlsTestClient ---------------------------------------------------------------------

TlsTestClient::TlsTestClient(const net::Endpoint& server, const std::filesystem::path& caFile,
                             const TlsClientOptions& options)
    : tcp_(server), ctx_(SSL_CTX_new(TLS_client_method())) {
    if (ctx_ == nullptr) throw std::runtime_error("SSL_CTX_new: " + drainErrors());
    SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
    if (options.trustCa &&
        SSL_CTX_load_verify_file(ctx_, security::utf8FromPath(caFile).c_str()) != 1) {
        throw std::runtime_error("load CA: " + drainErrors());
    }
    if (options.securityLevel >= 0) SSL_CTX_set_security_level(ctx_, options.securityLevel);
    if (options.minVersion != 0) SSL_CTX_set_min_proto_version(ctx_, options.minVersion);
    if (options.maxVersion != 0) SSL_CTX_set_max_proto_version(ctx_, options.maxVersion);

    ssl_ = SSL_new(ctx_);
    if (ssl_ == nullptr) throw std::runtime_error("SSL_new: " + drainErrors());
    SSL_set1_host(ssl_, options.serverName.c_str());  // the certificate must match this name
    // SNI. (SSL_set_tlsext_host_name is a macro with a C-style cast.)
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): OpenSSL only reads the name
    char* sni = const_cast<char*>(options.serverName.c_str());
    SSL_ctrl(ssl_, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, sni);
    if (!options.alpn.empty()) {
        std::string wire;
        for (const auto& p : options.alpn) {
            wire += static_cast<char>(p.size());
            wire += p;
        }
        SSL_set_alpn_protos(ssl_, asBytes(wire), static_cast<unsigned>(wire.size()));
    }
    in_ = BIO_new(BIO_s_mem());
    out_ = BIO_new(BIO_s_mem());
    BIO_set_mem_eof_return(in_, -1);
    SSL_set_bio(ssl_, in_, out_);
    SSL_set_connect_state(ssl_);
}

TlsTestClient::~TlsTestClient() {
    SSL_free(ssl_);
    SSL_CTX_free(ctx_);
}

void TlsTestClient::pumpOut() {
    std::array<char, 16384> buf{};
    while (BIO_ctrl_pending(out_) > 0) {
        const int n = BIO_read(out_, buf.data(), static_cast<int>(buf.size()));
        if (n <= 0) break;
        tcp_.sendAll({buf.data(), static_cast<std::size_t>(n)});
    }
}

bool TlsTestClient::pumpIn(std::chrono::milliseconds timeout) {
    const std::string data = tcp_.recvSome(65536, timeout, &closed_);
    if (data.empty()) return false;
    BIO_write(in_, data.data(), static_cast<int>(data.size()));
    return true;
}

bool TlsTestClient::handshake(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    ERR_clear_error();
    for (;;) {
        const int r = SSL_do_handshake(ssl_);
        pumpOut();
        if (r == 1) return true;
        const int err = SSL_get_error(ssl_, r);
        if (err != SSL_ERROR_WANT_READ) {
            lastError_ = drainErrors();
            const long verify = SSL_get_verify_result(ssl_);  // NOLINT(google-runtime-int)
            if (verify != X509_V_OK) {
                lastError_ +=
                    std::string(" [verify: ") + X509_verify_cert_error_string(verify) + "]";
            }
            return false;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0 || !pumpIn(left)) {
            lastError_ = closed_ ? "server closed during handshake" : "handshake timed out";
            return false;
        }
    }
}

void TlsTestClient::sendAll(std::string_view plaintext) {
    while (!plaintext.empty()) {
        std::size_t written = 0;
        if (SSL_write_ex(ssl_, plaintext.data(), plaintext.size(), &written) != 1) {
            throw std::runtime_error("SSL_write: " + drainErrors());
        }
        plaintext.remove_prefix(written);
        pumpOut();
    }
}

std::string TlsTestClient::recvExactly(std::size_t n, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string out;
    std::array<char, 16384> buf{};
    while (out.size() < n) {
        std::size_t got = 0;
        if (SSL_read_ex(ssl_, buf.data(), std::min(buf.size(), n - out.size()), &got) == 1) {
            out.append(buf.data(), got);
            continue;
        }
        if (SSL_get_error(ssl_, 0) != SSL_ERROR_WANT_READ) break;
        pumpOut();
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0 || !pumpIn(left)) break;
    }
    return out;
}

std::string TlsTestClient::recvHttpResponse(std::chrono::milliseconds timeout) {
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        const std::string b = recvExactly(1, timeout);
        if (b.empty()) return head;  // closed or timed out
        head += b;
    }
    const auto cl = head.find("Content-Length: ");
    if (cl == std::string::npos) return head;
    return head + recvExactly(std::stoul(head.substr(cl + 16)), timeout);
}

TlsTestClient::Close TlsTestClient::waitForClose(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::array<char, 16384> buf{};
    for (;;) {
        std::size_t got = 0;
        if (SSL_read_ex(ssl_, buf.data(), buf.size(), &got) == 1) continue;  // discard
        const int err = SSL_get_error(ssl_, 0);
        if (err == SSL_ERROR_ZERO_RETURN) return Close::CloseNotify;
        if (err != SSL_ERROR_WANT_READ) return Close::TcpOnly;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return Close::Timeout;
        if (!pumpIn(left)) return closed_ ? Close::TcpOnly : Close::Timeout;
    }
}

std::string TlsTestClient::alpn() const {
    const unsigned char* data = nullptr;
    unsigned len = 0;
    SSL_get0_alpn_selected(ssl_, &data, &len);
    if (data == nullptr || len == 0) return {};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): unsigned char -> char view
    return {reinterpret_cast<const char*>(data), len};
}

std::string TlsTestClient::version() const {
    return SSL_get_version(ssl_);
}

}  // namespace hs::test
