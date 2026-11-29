// libFuzzer target for hs::http::Parser (Clang only: configure with -DHS_BUILD_FUZZERS=ON).
//
// Besides "doesn't crash" under ASan/UBSan, it is differential: every input is parsed
// three ways (in one feed, one byte at a time, and split at a point chosen by the
// input) and all three must agree on the outcome, the bytes consumed and the body.
// A parser whose result depends on how TCP happened to segment the bytes is exactly
// the kind that disagrees with a proxy about where a request ends.

#include "hs/http/parser.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

struct Outcome {
    bool complete = false;
    bool failed = false;
    int status = 0;
    std::size_t consumed = 0;
    std::string body;
    std::string path;
    std::size_t headerCount = 0;

    bool operator==(const Outcome&) const = default;
};

// Drives the parser the way the server does: append chunk, feed, keep the unconsumed rest.
template <typename NextChunk>
Outcome run(std::string_view input, const hs::http::ParserLimits& limits, NextChunk nextChunk) {
    hs::http::Parser parser(limits);
    std::string buffer;
    std::size_t offered = 0;
    std::size_t consumed = 0;
    while (!parser.complete() && !parser.failed() && offered < input.size()) {
        const std::size_t n = nextChunk(offered, input.size() - offered);
        buffer.append(input.substr(offered, n));
        offered += n;
        const std::size_t used = parser.feed(buffer);
        if (used > buffer.size()) std::abort();  // consumed bytes it was never given
        buffer.erase(0, used);
        consumed += used;
    }
    Outcome o;
    o.complete = parser.complete();
    o.failed = parser.failed();
    if (o.failed) o.status = hs::http::toInt(parser.error().status);
    if (o.complete) {
        o.consumed = consumed;
        o.body = parser.request().body;
        o.path = parser.request().path;
        o.headerCount = parser.request().headers.size();
    }
    return o;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 1) return 0;
    // First byte picks the split point; small limits make the limit paths reachable.
    const std::size_t split = data[0];
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer hands us bytes
    const std::string_view input(reinterpret_cast<const char*>(data + 1), size - 1);

    hs::http::ParserLimits limits;
    limits.maxRequestLine = 256;
    limits.maxHeaderBytes = 1024;
    limits.maxHeaderCount = 16;
    limits.maxBodySize = 4096;
    limits.maxChunkLine = 64;

    const Outcome whole = run(input, limits, [](std::size_t, std::size_t left) { return left; });
    const Outcome bytewise =
        run(input, limits, [](std::size_t, std::size_t) { return std::size_t{1}; });
    const Outcome twoParts = run(input, limits, [split](std::size_t offered, std::size_t left) {
        return offered == 0 && split > 0 && split < left ? split : left;
    });

    if (!(whole == bytewise) || !(whole == twoParts)) std::abort();
    if (whole.complete && whole.body.size() > limits.maxBodySize) std::abort();
    if (whole.failed && (whole.status < 400 || whole.status > 599)) std::abort();
    return 0;
}
