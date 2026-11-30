// Serve a directory: index files, directory listings, ETag/304, byte ranges, and the
// in-memory cache, with path traversal and dotfiles refused.
//
//   static_site <directory> [port=8080]
//   curl -i http://127.0.0.1:8080/                       # index.html, or a listing
//   curl -i -H 'Range: bytes=0-99' http://127.0.0.1:8080/big.bin    # 206 Partial Content
//   curl -i http://127.0.0.1:8080/.env                   # 404: dotfiles are never served
//   curl -i --path-as-is 'http://127.0.0.1:8080/../etc/passwd'      # 404: traversal
//
// Every response says "Cache-Control: no-cache" with an ETag, so browsers revalidate
// with If-None-Match and get a cheap 304 when nothing changed.

#include "hs/filesystem/static_files.hpp"
#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"

#include "example_support.hpp"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc < 2 || (argc > 2 && !hs::examples::parseNumber(argv[2], port))) {
        std::cerr << "usage: static_site <directory> [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    hs::routing::Router router;
    router.use(hs::middleware::securityHeaders());
    try {
        // "*path" takes the rest of the URL (including "" for "/"), and staticFiles
        // resolves it under the root through three independent traversal checks.
        router.get("/*path",
                   hs::filesystem::staticFiles({
                       .root = argv[1],
                       .directoryListing = true,  // HTML-escaped listing when no index.html
                       .cache = hs::filesystem::makeFileCache(),  // small files from memory
                   }));
    } catch (const std::invalid_argument& e) {  // the root doesn't exist
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint()) << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();
    return EXIT_SUCCESS;
}
