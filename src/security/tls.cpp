#include "hs/security/tls.hpp"

#include "hs/security/path_guard.hpp"  // utf8FromPath

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <climits>
#include <string_view>
#include <utility>

namespace hs::security {

namespace {

// OpenSSL's byte-oriented APIs take unsigned char; this is the one place we convert.
const unsigned char* asBytes(std::string_view s) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): char -> unsigned char view
    return reinterpret_cast<const unsigned char*>(s.data());
}

// Drains OpenSSL's per-thread error queue into one readable line.
std::string opensslErrors(std::string_view what) {
    std::string out(what);
    unsigned long code = 0;  // NOLINT(google-runtime-int): OpenSSL's type
    while ((code = ERR_get_error()) != 0) {
        std::array<char, 256> buf{};
        ERR_error_string_n(code, buf.data(), buf.size());
        out += out.empty() ? "" : ": ";
        out += buf.data();
    }
    return out;
}

// One server-side TLS session. Ciphertext from the network goes into `in_`, OpenSSL
// writes ciphertext for the network into `out_`; the connection moves the bytes.
class TlsSession final : public net::StreamTransform {
public:
    explicit TlsSession(SSL_CTX* ctx) : ssl_(SSL_new(ctx)) {
        if (ssl_ == nullptr) throw TlsError(opensslErrors("SSL_new"));
        BIO* in = BIO_new(BIO_s_mem());
        BIO* out = BIO_new(BIO_s_mem());
        if (in == nullptr || out == nullptr) {
            BIO_free(in);
            BIO_free(out);
            SSL_free(ssl_);
            throw TlsError(opensslErrors("BIO_new"));
        }
        // An empty input BIO means "wait for more", not end of stream.
        BIO_set_mem_eof_return(in, -1);
        SSL_set_bio(ssl_, in, out);  // ssl_ now owns both BIOs
        in_ = in;
        out_ = out;
        SSL_set_accept_state(ssl_);
    }

    ~TlsSession() override { SSL_free(ssl_); }
    TlsSession(const TlsSession&) = delete;
    TlsSession& operator=(const TlsSession&) = delete;
    TlsSession(TlsSession&&) = delete;
    TlsSession& operator=(TlsSession&&) = delete;

    Status receive(std::string_view fromNetwork, std::string& plaintext,
                   std::string& wire) override {
        ERR_clear_error();
        while (!fromNetwork.empty()) {
            const int chunk = static_cast<int>(std::min<std::size_t>(fromNetwork.size(), INT_MAX));
            const int n = BIO_write(in_, fromNetwork.data(), chunk);
            if (n <= 0) return fail("BIO_write", wire);
            fromNetwork.remove_prefix(static_cast<std::size_t>(n));
        }

        if (!handshakeDone_) {
            const int r = SSL_do_handshake(ssl_);
            if (r != 1) {
                const int err = SSL_get_error(ssl_, r);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                    drain(wire);
                    return Status::Ok;  // need more bytes from the client
                }
                return fail("handshake", wire);
            }
            handshakeDone_ = true;
            if (!pending_.empty()) {  // data queued before the handshake finished
                const std::string queued = std::exchange(pending_, {});
                if (write(queued, wire) != Status::Ok) return Status::Failed;
            }
        }

        std::array<char, std::size_t{16} * 1024> buf{};
        for (;;) {
            std::size_t got = 0;
            if (SSL_read_ex(ssl_, buf.data(), buf.size(), &got) == 1) {
                plaintext.append(buf.data(), got);
                continue;
            }
            const int err = SSL_get_error(ssl_, 0);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) break;
            if (err == SSL_ERROR_ZERO_RETURN) {
                drain(wire);
                return Status::PeerClosed;  // close_notify
            }
            return fail("read", wire);
        }
        drain(wire);
        return Status::Ok;
    }

    Status send(std::string_view plaintext, std::string& wire) override {
        if (!handshakeDone_) {
            pending_.append(plaintext);
            return Status::Ok;
        }
        return write(plaintext, wire);
    }

    void shutdown(std::string& wire) override {
        if (!handshakeDone_) return;
        ERR_clear_error();
        SSL_shutdown(ssl_);  // queues close_notify; we don't wait for the peer's
        drain(wire);
    }

    [[nodiscard]] bool handshakeComplete() const override { return handshakeDone_; }
    [[nodiscard]] std::string lastError() const override { return lastError_; }

private:
    Status write(std::string_view plaintext, std::string& wire) {
        ERR_clear_error();
        while (!plaintext.empty()) {
            std::size_t written = 0;
            // Memory BIOs grow as needed, so a write never blocks half-way.
            if (SSL_write_ex(ssl_, plaintext.data(), plaintext.size(), &written) != 1) {
                return fail("write", wire);
            }
            plaintext.remove_prefix(written);
        }
        drain(wire);
        return Status::Ok;
    }

    void drain(std::string& wire) {
        std::array<char, std::size_t{16} * 1024> buf{};
        while (BIO_ctrl_pending(out_) > 0) {
            const int n = BIO_read(out_, buf.data(), static_cast<int>(buf.size()));
            if (n <= 0) break;
            wire.append(buf.data(), static_cast<std::size_t>(n));
        }
    }

    Status fail(std::string_view what, std::string& wire) {
        lastError_ = opensslErrors(what);
        drain(wire);  // e.g. an alert telling the client why
        return Status::Failed;
    }

    SSL* ssl_;
    BIO* in_ = nullptr;   // owned by ssl_
    BIO* out_ = nullptr;  // owned by ssl_
    bool handshakeDone_ = false;
    std::string pending_;
    std::string lastError_;
};

}  // namespace

// ALPN: pick the first of our protocols the client offers. With no overlap, carry on
// without ALPN rather than failing, so older clients still connect.
int selectAlpn(void* /*ssl*/, const unsigned char** out, unsigned char* outLen,
               const unsigned char* in, unsigned inLen, void* arg) {
    const auto* self = static_cast<const TlsContext*>(arg);
    // Non-const only because SSL_select_next_proto's signature requires it.
    unsigned char* selected = nullptr;  // NOLINT(misc-const-correctness)
    if (SSL_select_next_proto(&selected, outLen, asBytes(self->alpnWire_),
                              static_cast<unsigned>(self->alpnWire_.size()), in,
                              inLen) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_NOACK;
    }
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}

std::shared_ptr<TlsContext> TlsContext::create(const TlsOptions& options) {
    auto self = std::make_shared<TlsContext>(Token{});
    ERR_clear_error();
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == nullptr) throw TlsError(opensslErrors("SSL_CTX_new"));
    self->ctx_ = ctx;  // freed by ~TlsContext even if we throw below

    SSL_CTX_set_min_proto_version(ctx, options.requireTls13 ? TLS1_3_VERSION : TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE |
                                 SSL_OP_NO_RENEGOTIATION);  // both directions (TLS 1.2)
    SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS);  // idle connections hold no record buffers
    if (SSL_CTX_set_cipher_list(ctx, options.tls12Ciphers.c_str()) != 1) {
        throw TlsError(opensslErrors("TLS 1.2 cipher list"));
    }

    const std::string cert = utf8FromPath(options.certificateChain);  // OpenSSL expects UTF-8
    const std::string key = utf8FromPath(options.privateKey);
    if (SSL_CTX_use_certificate_chain_file(ctx, cert.c_str()) != 1) {
        throw TlsError(opensslErrors("cannot load certificate chain '" + cert + "'"));
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key.c_str(), SSL_FILETYPE_PEM) != 1) {
        throw TlsError(opensslErrors("cannot load private key '" + key + "'"));
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        throw TlsError(opensslErrors("private key does not match the certificate"));
    }

    for (const std::string& proto : options.alpn) {
        if (proto.empty() || proto.size() > 255) throw TlsError("invalid ALPN protocol name");
        self->alpnWire_ += static_cast<char>(proto.size());
        self->alpnWire_ += proto;
    }
    if (!self->alpnWire_.empty()) {
        SSL_CTX_set_alpn_select_cb(
            ctx,
            [](SSL* ssl, const unsigned char** out, unsigned char* outLen, const unsigned char* in,
               unsigned inLen, void* arg) { return selectAlpn(ssl, out, outLen, in, inLen, arg); },
            self.get());
    }
    return self;
}

TlsContext::~TlsContext() {
    SSL_CTX_free(ctx_);
}

std::unique_ptr<net::StreamTransform> TlsContext::newSession() const {
    return std::make_unique<TlsSession>(ctx_);
}

net::TransformFactory TlsContext::factory() const {
    return [self = shared_from_this()] { return self->newSession(); };
}

}  // namespace hs::security
