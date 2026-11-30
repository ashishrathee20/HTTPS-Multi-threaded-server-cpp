// hs_server: serves a directory over HTTP or HTTPS.
//
//   hs_server --root ./public
//   hs_server --config /etc/hs-server/server.toml
//   hs_server --config server.toml --check-config
//
// See hs_server --help, config/server.example.toml and docs/CLI.md.

#include "config.hpp"
#include "server_app.hpp"

#ifdef HS_HAS_TLS
#include "hs/security/tls.hpp"
#endif

#include "example_support.hpp"
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef HS_VERSION
#define HS_VERSION "unknown"
#endif

namespace {

constexpr int kExitRuntimeError = 1;
constexpr int kExitBadConfig = 2;

}  // namespace

int main(int argc, char** argv) {
    // Before any thread exists, so every thread inherits the blocked SIGINT/SIGTERM.
    hs::examples::prepareShutdownSignal();

    const std::vector<std::string_view> args(argv + 1, argv + argc);
    hs::app::CommandLine cli;
    hs::app::ServerConfig config;
    try {
        cli = hs::app::parseCommandLine(args);
        if (cli.help) {
            std::cout << hs::app::usage();
            return EXIT_SUCCESS;
        }
        if (cli.version) {
            std::cout << "hs_server " << HS_VERSION << '\n';
            return EXIT_SUCCESS;
        }
        if (cli.configFile) config = hs::app::loadConfigFile(*cli.configFile);
        hs::app::applyOverrides(config, cli);
    } catch (const hs::app::ConfigError& e) {
        std::cerr << "hs_server: " << e.what() << '\n';
        return kExitBadConfig;
    }

    std::optional<hs::app::ServerApp> app;
    try {
        app.emplace(std::move(config));  // validates, loads the TLS certificate
    } catch (const hs::app::ConfigError& e) {
        std::cerr << "hs_server: " << e.what() << '\n';
        return kExitBadConfig;
#ifdef HS_HAS_TLS
    } catch (const hs::security::TlsError& e) {
        std::cerr << "hs_server: TLS: " << e.what() << '\n';
        return kExitBadConfig;
#endif
    }

    if (cli.checkOnly) {
        std::cout << hs::app::describe(app->config()) << "configuration OK\n";
        return EXIT_SUCCESS;
    }

    try {
        app->start();
    } catch (const std::system_error& e) {
        std::cerr << "hs_server: " << e.what() << '\n';  // e.what() names the address
        return kExitRuntimeError;
    }

    hs::examples::waitForShutdownSignal();
    app->stop();
    return EXIT_SUCCESS;
}
