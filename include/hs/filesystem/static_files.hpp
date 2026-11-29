#pragma once

#include "hs/cache/lru_cache.hpp"
#include "hs/http/response.hpp"
#include "hs/routing/router.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace hs::filesystem {

// Streams [offset, offset + length) of a file. Opened in the constructor, so a file
// that can't be read is reported before any response bytes are sent.
class FileSource : public http::BodySource {
public:
    /// Throws std::runtime_error if the file can't be opened or positioned.
    FileSource(const std::filesystem::path& path, std::uint64_t offset, std::uint64_t length);

    [[nodiscard]] std::optional<std::uint64_t> size() const override { return length_; }
    std::size_t read(std::span<char> out) override;

private:
    std::ifstream file_;
    std::uint64_t length_;
    std::uint64_t remaining_;
};

// A cached small file: its bytes and the modification time they were read at.
struct CachedFile {
    std::shared_ptr<const std::string> content;
    std::filesystem::file_time_type mtime{};
};
using FileCache = cache::LruCache<std::string, CachedFile>;  // key: canonical path (UTF-8)

/// A FileCache whose budget counts file bytes (plus a small per-entry overhead).
[[nodiscard]] std::shared_ptr<FileCache> makeFileCache(cache::CacheOptions options = {});

struct StaticFilesOptions {
    std::filesystem::path root{};
    std::string paramName = "path";        // router wildcard holding the relative path
    std::string indexFile = "index.html";  // served for directory requests; empty: none
    bool directoryListing = false;         // HTML listing when there's no index file
    bool allowDotfiles = false;
    bool followSymlinks = false;            // if true, targets must still be inside root
    std::string cacheControl = "no-cache";  // "revalidate every time" (cheap with ETags)
    /// Optional in-memory cache for small files; off (null) by default. Every hit is
    /// checked against the file's current size and modification time, so an edited
    /// file is never served stale. Measured: +18-20% for small files, little for large
    /// ones, because path checks and revalidation still run (docs/BENCHMARKS.md).
    std::shared_ptr<FileCache> cache{};
    std::size_t maxCachedFileBytes = std::size_t{64} * 1024;
};

/// A handler serving files under `options.root`, for a route like
///     router.get("/static/*path", filesystem::staticFiles({.root = "public"}));
///
/// - Paths go through security::PathGuard; anything refused or missing is a 404, so
///   probing can't tell "forbidden" from "absent".
/// - Bodies are streamed (FileSource), never loaded whole.
/// - ETag + Last-Modified; If-None-Match / If-Modified-Since -> 304.
/// - Range -> 206 / 416 (one range; If-Range respected). Accept-Ranges: bytes.
/// - A directory URL without a trailing slash is redirected (301) to add one, so
///   relative links in its index page resolve correctly.
///
/// Note: files are opened and read on the thread running the handler and on the
/// connection's event loop respectively; reads are 64 KiB at a time.
/// Throws std::invalid_argument if the root isn't a directory.
[[nodiscard]] routing::Handler staticFiles(StaticFilesOptions options);

}  // namespace hs::filesystem
