// hs_server configuration: TOML parsing, validation, and command-line overrides.

#include "config.hpp"

#include <gtest/gtest.h>

#include "example_config.hpp"
#include "server_app.hpp"
#include "temp_dir.hpp"
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hs::app {
namespace {

// The error message, or "" if `fn` didn't throw ConfigError.
template <class Fn>
std::string errorOf(Fn&& fn) {
    try {
        std::forward<Fn>(fn)();
    } catch (const ConfigError& e) {
        return e.what();
    }
    return "";
}

bool contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

ServerConfig parse(std::string_view toml) {
    return parseConfig(toml, "test.toml");
}

// One named defaults object instead of temporary configs: GCC 15 at -O3
// reports a false "may be used uninitialized" inside std::string for the temporaries.
const ServerConfig& defaults() {
    static const ServerConfig d;
    return d;
}

// ---- the example file documents the real defaults ----------------------------------

TEST(Config, TheExampleFileParsesAndListsTheBuiltInDefaults) {
    ServerConfig example = parseConfig(test::kExampleConfig, "server.example.toml");
    EXPECT_EQ(example.root, "/srv/www");
    EXPECT_FALSE(example.tls) << "tls.enabled = false, so its paths are ignored";
    example.root.clear();  // the only value without a default
    EXPECT_TRUE(example == defaults())
        << "a value in config/server.example.toml differs from the default in config.hpp";
}

TEST(Config, LoadsAFileAndReportsAMissingOne) {
    test::TempDir dir;
    dir.write("server.toml", "[server]\nio_threads = 3\n");
    EXPECT_EQ(loadConfigFile(dir.path() / "server.toml").ioThreads, 3U);
    const std::string e = errorOf([&] { (void)loadConfigFile(dir.path() / "none.toml"); });
    EXPECT_TRUE(contains(e, "cannot open the configuration file")) << e;
}

TEST(Config, EmptyTextGivesTheDefaults) {
    EXPECT_TRUE(parse("") == defaults());
}

TEST(Config, ReadsEverySection) {
    const ServerConfig c = parse(R"(
        [server]
        listen = "127.0.0.1:9000"
        io_threads = 4
        worker_threads = 2
        max_connections_per_ip = 32
        idle_timeout_seconds = 0
        [tls]
        enabled = true
        certificate = "cert.pem"
        private_key = "key.pem"
        require_tls13 = true
        [static]
        root = "/var/www"
        mount = "/files/"
        directory_listing = true
        cache = true
        [rate_limit]
        enabled = true
        requests_per_second = 2.5
        burst = 10
        [metrics]
        enabled = true
        path = "/internal/metrics"
        [health]
        path = ""
        [log]
        access_log = false
        level = "warn"
        [headers]
        hsts_max_age_seconds = 31536000
    )");
    EXPECT_EQ(c.listen, (net::Endpoint{"127.0.0.1", 9000}));
    EXPECT_EQ(c.ioThreads, 4U);
    EXPECT_EQ(c.workerThreads, 2U);
    EXPECT_EQ(c.maxConnectionsPerIp, 32U);
    EXPECT_EQ(c.idleTimeout.count(), 0);
    ASSERT_TRUE(c.tls.has_value());
    const TlsConfig tls = c.tls.value_or(TlsConfig{});
    EXPECT_EQ(tls.certificate, "cert.pem");
    EXPECT_TRUE(tls.requireTls13);
    EXPECT_EQ(c.root, "/var/www");
    EXPECT_EQ(c.mount, "/files") << "a trailing slash is dropped";
    EXPECT_TRUE(c.directoryListing);
    EXPECT_TRUE(c.cache);
    EXPECT_TRUE(c.rateLimit);
    EXPECT_DOUBLE_EQ(c.rateLimitPerSecond, 2.5);
    EXPECT_DOUBLE_EQ(c.rateLimitBurst, 10);
    EXPECT_TRUE(c.metrics);
    EXPECT_EQ(c.metricsPath, "/internal/metrics");
    EXPECT_EQ(c.healthPath, "");
    EXPECT_FALSE(c.accessLog);
    EXPECT_EQ(c.logLevel, monitoring::LogLevel::Warn);
    EXPECT_EQ(c.hstsMaxAge.count(), 31536000);
}

// ---- mistakes are errors, with a position -----------------------------------------------

TEST(Config, UnknownKeysAndSectionsAreErrorsNotIgnored) {
    const std::string typo = errorOf([] { (void)parse("[server]\nmax_conections = 5\n"); });
    EXPECT_TRUE(contains(typo, "test.toml:2:")) << typo;
    EXPECT_TRUE(contains(typo, "unknown key server.max_conections")) << typo;

    const std::string section = errorOf([] { (void)parse("[sever]\nlisten = \"a:1\"\n"); });
    EXPECT_TRUE(contains(section, "unknown section [sever]")) << section;

    const std::string topLevel = errorOf([] { (void)parse("listen = \"0.0.0.0:80\"\n"); });
    EXPECT_TRUE(contains(topLevel, "unknown section [listen]")) << topLevel;
}

TEST(Config, WrongTypesAndRangesSayWhatWasExpected) {
    const std::string type = errorOf([] { (void)parse("[server]\nio_threads = \"4\"\n"); });
    EXPECT_TRUE(contains(type, "test.toml:2:")) << type;
    EXPECT_TRUE(contains(type, "server.io_threads: expected an integer")) << type;

    const std::string range = errorOf([] { (void)parse("[server]\nmax_connections = 0\n"); });
    EXPECT_TRUE(contains(range, "must be between 1 and")) << range;

    const std::string level = errorOf([] { (void)parse("[log]\nlevel = \"loud\"\n"); });
    EXPECT_TRUE(contains(level, "expected \"debug\"")) << level;

    const std::string boolean = errorOf([] { (void)parse("[metrics]\nenabled = 1\n"); });
    EXPECT_TRUE(contains(boolean, "expected true or false")) << boolean;

    const std::string nan = errorOf([] { (void)parse("[rate_limit]\nburst = nan\n"); });
    EXPECT_TRUE(contains(nan, "must be between")) << nan;
}

TEST(Config, SyntaxErrorsCarryTheirPosition) {
    const std::string e = errorOf([] { (void)parse("[server]\nlisten = \n"); });
    EXPECT_TRUE(contains(e, "test.toml:2:")) << e;
}

TEST(Config, UrlPathsMustBeLiteral) {
    for (const char* bad : {"files", "/a/../b", "/:id", "/*rest", "/a b", "/a//b", "/%2e"}) {
        const std::string e =
            errorOf([&] { (void)parse(std::string("[static]\nmount = \"") + bad + "\"\n"); });
        EXPECT_TRUE(contains(e, "static.mount")) << bad << " -> " << e;
    }
    EXPECT_EQ(parse("[static]\nmount = \"/\"\n").mount, "/");
    EXPECT_EQ(parse("[static]\nmount = \"/a/b-c_d.e~\"\n").mount, "/a/b-c_d.e~");
}

TEST(Config, TlsNeedsBothFilesAndCanBeTurnedOff) {
    const std::string e =
        errorOf([] { (void)parse("[tls]\nenabled = true\ncertificate = \"c.pem\"\n"); });
    EXPECT_TRUE(contains(e, "needs both certificate and private_key")) << e;

    ServerConfig base;
    base.tls = TlsConfig{"c.pem", "k.pem"};
    EXPECT_FALSE(parseConfig("[tls]\nenabled = false\n", "t", base).tls);
}

TEST(Config, ListenAddresses) {
    EXPECT_EQ(parseListenAddress("0.0.0.0:8080"), (net::Endpoint{"0.0.0.0", 8080}));
    EXPECT_EQ(parseListenAddress("[::]:8443"), (net::Endpoint{"::", 8443}));
    EXPECT_EQ(parseListenAddress("localhost:0"), (net::Endpoint{"localhost", 0}));
    for (const char* bad : {"8080", ":8080", "host:", "host:http", "host:65536", "::1:80",
                            "[::1]80", "[::1", "host:123456"}) {
        EXPECT_FALSE(errorOf([&] { (void)parseListenAddress(bad); }).empty()) << bad;
    }
}

// ---- command line -----------------------------------------------------------------------

std::vector<std::string_view> args(std::initializer_list<std::string_view> list) {
    return list;
}

TEST(CommandLine, FlagsOverrideTheFileInOrder) {
    ServerConfig c = parse("[server]\nlisten = \"0.0.0.0:80\"\nio_threads = 2\n");
    const CommandLine cli = parseCommandLine(
        args({"--config", "x.toml", "--listen=127.0.0.1:9000", "--io-threads", "8", "--metrics",
              "--no-access-log", "--log-level", "debug", "--io-threads=3"}));
    EXPECT_EQ(cli.configFile, std::filesystem::path("x.toml"));
    applyOverrides(c, cli);
    EXPECT_EQ(c.listen, (net::Endpoint{"127.0.0.1", 9000}));
    EXPECT_EQ(c.ioThreads, 3U) << "the last flag wins";
    EXPECT_TRUE(c.metrics);
    EXPECT_FALSE(c.accessLog);
    EXPECT_EQ(c.logLevel, monitoring::LogLevel::Debug);
}

TEST(CommandLine, MistakesAreReported) {
    EXPECT_TRUE(contains(errorOf([] { (void)parseCommandLine(args({"--port", "80"})); }),
                         "unknown option --port"));
    EXPECT_TRUE(contains(errorOf([] { (void)parseCommandLine(args({"--root"})); }),
                         "--root needs a value"));
    EXPECT_TRUE(contains(errorOf([] { (void)parseCommandLine(args({"--metrics=yes"})); }),
                         "takes no value"));

    ServerConfig c;
    const std::string threads =
        errorOf([&] { applyOverrides(c, parseCommandLine(args({"--workers", "-1"}))); });
    EXPECT_TRUE(contains(threads, "--workers: expected a number")) << threads;
    const std::string halfTls =
        errorOf([&] { applyOverrides(c, parseCommandLine(args({"--tls-cert", "c.pem"}))); });
    EXPECT_TRUE(contains(halfTls, "both a certificate and a private key")) << halfTls;
}

TEST(CommandLine, HelpVersionAndCheck) {
    const CommandLine cli = parseCommandLine(args({"-h", "--version", "--check-config"}));
    EXPECT_TRUE(cli.help);
    EXPECT_TRUE(cli.version);
    EXPECT_TRUE(cli.checkOnly);
    EXPECT_TRUE(contains(usage(), "--root DIR"));
}

// ---- validation -------------------------------------------------------------------------

TEST(Validate, RootMustBeAnExistingDirectory) {
    ServerConfig c;
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "static.root is required"));
    const test::TempDir dir;
    dir.write("file.txt", "x");
    c.root = dir.path() / "file.txt";
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "is not a directory"));
    c.root = dir.path();
    EXPECT_EQ(errorOf([&] { validate(c); }), "");
}

TEST(Validate, CrossChecks) {
    const test::TempDir dir;
    ServerConfig c;
    c.root = dir.path();

    c.hstsMaxAge = std::chrono::seconds(60);
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "needs TLS"));
    c.hstsMaxAge = {};

    c.tls = TlsConfig{dir.path() / "missing.pem", dir.path() / "missing.key"};
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "tls.certificate: cannot read"));
    c.tls.reset();

    c.metrics = true;
    c.metricsPath = "/healthz";
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "must differ"));
    c.metricsPath = "/metrics";

    c.cache = true;
    c.cacheMaxBytes = std::size_t{1024} * 1024;
    c.cacheMaxFileBytes = c.cacheMaxBytes + 1;
    EXPECT_TRUE(contains(errorOf([&] { validate(c); }), "cache_max_file_bytes"));
}

TEST(CommandLine, EveryFlagReachesTheConfig) {
    ServerConfig c;
    applyOverrides(
        c, parseCommandLine(args({"--root", "/srv/site", "--workers", "6", "--tls-cert", "c.pem",
                                  "--tls-key=k.pem", "--directory-listing", "--cache"})));
    EXPECT_EQ(c.root, "/srv/site");
    EXPECT_EQ(c.workerThreads, 6U);
    ASSERT_TRUE(c.tls.has_value());
    EXPECT_TRUE(c.tls == (TlsConfig{"c.pem", "k.pem"}));
    EXPECT_TRUE(c.directoryListing);
    EXPECT_TRUE(c.cache);
}

TEST(Describe, SummarisesTheEffectiveSettings) {
    ServerConfig c;
    c.listen = {"::", 8443};
    c.root = "/srv/www";
    c.mount = "/files";
    c.tls = TlsConfig{"/tls/chain.pem", "/tls/key.pem", true};
    c.rateLimit = true;
    c.rateLimitPerSecond = 2.5;
    c.rateLimitBurst = 10;
    c.metrics = true;
    c.healthPath = "";
    const std::string d = describe(c);
    for (const char* line :
         {"listen        https://[::]:8443\n", "root          /srv/www (mounted at /files)\n",
          "tls           /tls/chain.pem (TLS 1.3 only)\n",
          "rate limit    2.5/s per address, burst 10\n", "metrics       /metrics\n",
          "health        off\n"}) {
        EXPECT_TRUE(contains(d, line)) << "missing: " << line << "in:\n" << d;
    }
    EXPECT_TRUE(contains(describe(ServerConfig{}), "listen        http://0.0.0.0:8080\n"));
}

}  // namespace
}  // namespace hs::app
