// The legacy file-sharing app on the new engine, HTTPS only.
//
//   fileshare_app --data DIR --cert cert.pem --key key.pem [--port 8443] [--workers 4]
//
// DIR/users.txt holds `name:password` lines (hashed on first start, like the legacy
// server); each user's files live in DIR/user_data/<name>/. Ctrl+C stops gracefully.

#include "hs/http/server.hpp"
#include "hs/security/tls.hpp"

#include "app.hpp"
#include "example_support.hpp"
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>

namespace {

int usage() {
    std::cerr << "usage: fileshare_app --data DIR --cert cert.pem --key key.pem [--port 8443] "
                 "[--workers 4]\n";
    return EXIT_FAILURE;
}

}  // namespace

int main(int argc, char** argv) {
    std::string data;
    std::string cert;
    std::string key;
    std::uint16_t port = 8443;
    std::size_t workers = 4;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view flag = argv[i];
        const char* value = argv[i + 1];
        if (flag == "--data") {
            data = value;
        } else if (flag == "--cert") {
            cert = value;
        } else if (flag == "--key") {
            key = value;
        } else if (flag == "--port") {
            if (!hs::examples::parseNumber(value, port)) return usage();
        } else if (flag == "--workers") {
            if (!hs::examples::parseNumber(value, workers) || workers == 0) return usage();
        } else {
            return usage();
        }
    }
    // HTTPS is not optional: the session cookie is __Host-/Secure and passwords are posted.
    if (data.empty() || cert.empty() || key.empty() || argc % 2 == 0) return usage();
    hs::examples::prepareShutdownSignal();

    try {
        const fileshare::FileshareApp app({.dataDir = data, .logRequests = true});
        std::cout << "loaded " << app.userCount() << " user(s) from " << data << "/users.txt\n";

        hs::http::HttpServerOptions options;
        options.tcp.bind = {"127.0.0.1", port};
        options.tcp.ioThreads = 0;
        options.tcp.transform =
            hs::security::TlsContext::create({.certificateChain = cert, .privateKey = key})
                ->factory();
        // Workers: PBKDF2 checks and Festivo calls block, so they stay off the I/O threads.
        options.workerThreads = workers;

        hs::http::HttpServer server(options, app.router().handler());
        server.start();
        std::cout << "listening on https://" << hs::net::toString(server.localEndpoint())
                  << " (Ctrl+C to stop)\n"
                  << std::flush;
        hs::examples::waitForShutdownSignal();
        std::cout << "\nshutting down...\n" << std::flush;
        server.stop();
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
