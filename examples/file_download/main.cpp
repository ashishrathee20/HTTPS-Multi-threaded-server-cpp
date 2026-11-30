// Streaming downloads with a custom BodySource: the body is produced as the client
// reads it, so a 1 GiB download never sits in memory.
//
//   file_download [port=8080]
//   curl -o data.bin http://127.0.0.1:8080/download/64     # 64 MiB, Content-Length known
//   curl -N http://127.0.0.1:8080/countdown/5              # length unknown: chunked
//
// The server pulls from the source on the connection's event-loop thread, and only
// while the client keeps up (at most 256 KiB ahead): a slow client slows the source
// instead of growing a buffer.

#include "hs/http/server.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"

#include "example_support.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <system_error>

namespace {

// `size` bytes of a repeating, recognizable pattern ("0123456789abcdef...").
class PatternSource final : public hs::http::BodySource {
public:
    explicit PatternSource(std::uint64_t size) : size_(size) {}

    [[nodiscard]] std::optional<std::uint64_t> size() const override { return size_; }

    std::size_t read(std::span<char> out) override {
        static constexpr std::string_view kPattern = "0123456789abcdefghijklmnopqrstuvwxyz\n";
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), size_ - pos_));
        for (std::size_t i = 0; i < n; ++i) out[i] = kPattern[(pos_ + i) % kPattern.size()];
        pos_ += n;
        return n;  // 0 at the end
    }

private:
    std::uint64_t size_;
    std::uint64_t pos_ = 0;
};

// A body whose length isn't known up front (size() == nullopt): HTTP/1.1 clients get
// it with Transfer-Encoding: chunked, one chunk per read().
class CountdownSource final : public hs::http::BodySource {
public:
    explicit CountdownSource(int from) : next_(from) {}

    [[nodiscard]] std::optional<std::uint64_t> size() const override { return std::nullopt; }

    std::size_t read(std::span<char> out) override {
        if (next_ < 0) return 0;
        const std::string line = next_ == 0 ? "liftoff\n" : std::to_string(next_) + "\n";
        --next_;
        const std::size_t n = std::min(out.size(), line.size());
        std::copy_n(line.data(), n, out.data());
        return n;
    }

private:
    int next_;
};

// Digits only, 1..max.
std::optional<std::uint64_t> parseCount(std::string_view s, std::uint64_t max) {
    if (s.empty() || s.size() > 6) return std::nullopt;
    std::uint64_t n = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        n = (n * 10) + static_cast<std::uint64_t>(c - '0');
    }
    if (n == 0 || n > max) return std::nullopt;
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc > 1 && !hs::examples::parseNumber(argv[1], port)) {
        std::cerr << "usage: file_download [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    hs::routing::Router router;
    router.get("/download/:mib", [](hs::http::Request& req, hs::http::Response& res) {
        const auto mib = parseCount(req.param("mib").value_or(""), 1024);
        if (!mib) {
            res = hs::http::Response(hs::http::StatusCode::BadRequest,
                                     "size must be 1-1024 (MiB)\n", "text/plain; charset=utf-8");
            return;
        }
        const std::uint64_t bytes = *mib * 1024 * 1024;
        res.setHeader("Content-Type", "application/octet-stream");
        res.setHeader("Content-Disposition",
                      "attachment; filename=\"data-" + std::to_string(*mib) + "MiB.bin\"");
        res.setBodySource(std::make_shared<PatternSource>(bytes));  // Content-Length: bytes
    });
    router.get("/countdown/:from", [](hs::http::Request& req, hs::http::Response& res) {
        const auto from = parseCount(req.param("from").value_or(""), 100);
        if (!from) {
            res = hs::http::Response(hs::http::StatusCode::BadRequest, "from must be 1-100\n",
                                     "text/plain; charset=utf-8");
            return;
        }
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBodySource(std::make_shared<CountdownSource>(static_cast<int>(*from)));
    });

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
