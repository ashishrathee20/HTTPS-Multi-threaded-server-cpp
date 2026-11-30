// HTTPS: the same server with a TLS certificate, plus browser-hardening headers.
//
//   scripts/gen-dev-cert.sh                # writes a self-signed cert.pem + key.pem
//   https cert.pem key.pem [port=8443]
//   curl --cacert cert.pem https://localhost:8443/
//
// TLS runs inside the event loop (OpenSSL with memory BIOs): no thread per
// connection, and a handshake that stalls is dropped after a timeout. TLS 1.2 and 1.3
// with AEAD ciphers only.

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"
#include "hs/security/tls.hpp"

#include "example_support.hpp"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 8443;
    if (argc < 3 || (argc > 3 && !hs::examples::parseNumber(argv[3], port))) {
        std::cerr << "usage: https <cert.pem> <key.pem> [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    // Loads and checks the certificate chain and key up front: a missing file or a
    // key that doesn't match the certificate fails here, not on the first client.
    std::shared_ptr<hs::security::TlsContext> tls;
    try {
        tls =
            hs::security::TlsContext::create({.certificateChain = argv[1], .privateKey = argv[2]});
    } catch (const hs::security::TlsError& e) {
        std::cerr << "TLS: " << e.what() << '\n';
        return EXIT_FAILURE;
    }

    hs::routing::Router router;
    // HSTS tells browsers to use HTTPS for this host from now on. Only ever send it
    // over HTTPS (browsers ignore it on plain HTTP, and it can lock users out).
    router.use(hs::middleware::securityHeaders({.hstsMaxAge = std::chrono::days(365)}));
    router.get("/", [](hs::http::Request&, hs::http::Response& res) {
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("Hello over TLS!\n");
    });

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.tcp.transform = tls->factory();  // one TLS session per connection
    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on https://" << hs::net::toString(server.localEndpoint()) << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();  // sends TLS close_notify to connected clients
    return EXIT_SUCCESS;
}
