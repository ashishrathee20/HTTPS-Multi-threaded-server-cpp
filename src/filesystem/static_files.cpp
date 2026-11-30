#include "hs/filesystem/static_files.hpp"

#include "hs/http/static_support.hpp"
#include "hs/security/path_guard.hpp"
#include "hs/utils/strings.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace hs::filesystem {

namespace fs = std::filesystem;
using http::Request;
using http::Response;
using http::StatusCode;

// ---- FileSource ------------------------------------------------------------------------

FileSource::FileSource(const fs::path& path, std::uint64_t offset, std::uint64_t length)
    : file_(path, std::ios::binary), length_(length), remaining_(length) {
    if (!file_) throw std::runtime_error("cannot open file");
    file_.seekg(static_cast<std::streamoff>(offset));
    if (!file_) throw std::runtime_error("cannot seek in file");
}

std::size_t FileSource::read(std::span<char> out) {
    if (remaining_ == 0) return 0;
    const auto want = static_cast<std::streamsize>(std::min<std::uint64_t>(out.size(), remaining_));
    file_.read(out.data(), want);
    const auto got = file_.gcount();
    if (got <= 0) {
        if (file_.bad()) throw std::runtime_error("file read failed");
        return 0;  // shorter than expected (the file shrank): the server cuts the connection
    }
    remaining_ -= static_cast<std::uint64_t>(got);
    if (file_.eof()) file_.clear();  // a short read at EOF is reported as 0 next time
    return static_cast<std::size_t>(got);
}

// ---- handler -------------------------------------------------------------------------------

namespace {

// Streams a slice of a shared in-memory buffer (a cached file); no copy per request.
class SharedStringSource : public http::BodySource {
public:
    SharedStringSource(std::shared_ptr<const std::string> data, std::uint64_t offset,
                       std::uint64_t length)
        : data_(std::move(data)), pos_(offset), end_(offset + length), length_(length) {}
    [[nodiscard]] std::optional<std::uint64_t> size() const override { return length_; }
    std::size_t read(std::span<char> out) override {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), end_ - pos_));
        std::copy_n(data_->data() + pos_, n, out.data());
        pos_ += n;
        return n;
    }

private:
    std::shared_ptr<const std::string> data_;
    std::uint64_t pos_;
    std::uint64_t end_;
    std::uint64_t length_;
};

// The file's bytes from the cache if they're still current, otherwise read now and
// cached. nullptr: don't serve from memory (file changed while reading, read error).
std::shared_ptr<const std::string> cachedContent(FileCache& cache, const fs::path& path,
                                                 std::uint64_t size, fs::file_time_type mtime) {
    const std::string key = security::utf8FromPath(path);
    if (const auto hit = cache.get(key);
        hit && hit->mtime == mtime && hit->content->size() == size) {
        return hit->content;
    }
    std::ifstream in(path, std::ios::binary);
    auto content = std::make_shared<std::string>(static_cast<std::size_t>(size), '\0');
    in.read(content->data(), static_cast<std::streamsize>(size));
    if (!in || in.gcount() != static_cast<std::streamsize>(size) ||
        in.peek() != std::ifstream::traits_type::eof()) {
        cache.erase(key);  // the file is changing under us: don't keep or serve a mix
        return nullptr;
    }
    std::shared_ptr<const std::string> frozen = std::move(content);
    cache.put(key, CachedFile{frozen, mtime});
    return frozen;
}

Response textResponse(StatusCode status, std::string_view text) {
    return Response(status, std::string(text) + "\n", "text/plain; charset=utf-8");
}

void serveFile(const Request& req, Response& res, const fs::path& path,
               const StaticFilesOptions& options) {
    std::error_code ec;
    const std::uint64_t size = fs::file_size(path, ec);
    const auto ftime = fs::last_write_time(path, ec);
    if (ec) {
        res = textResponse(StatusCode::NotFound, "not found");
        return;
    }
    // clock_cast, not file_clock::to_sys: C++20 lets a library provide either to_sys or
    // to_utc on file_clock, and MSVC's has only to_utc. clock_cast works with both.
    const auto mtime = std::chrono::time_point_cast<std::chrono::nanoseconds>(
        std::chrono::clock_cast<std::chrono::system_clock>(ftime));
    const auto mtimeSeconds = std::chrono::floor<std::chrono::seconds>(mtime);
    const std::string etag = http::makeEtag(mtime, size);
    const std::string lastModified = http::httpDate(mtimeSeconds);

    // Validators go on every outcome (200, 206, 304, 416).
    res.setHeader("ETag", etag);
    res.setHeader("Last-Modified", lastModified);
    if (!options.cacheControl.empty()) res.setHeader("Cache-Control", options.cacheControl);

    // Conditional GET (RFC 9110 §13.2.2): If-None-Match wins; If-Modified-Since only
    // when there's no If-None-Match, and a date in the future is ignored.
    bool notModified = false;
    if (const auto inm = req.headers.get("if-none-match")) {
        notModified = http::etagMatchesAny(*inm, etag);
    } else if (const auto ims = req.headers.get("if-modified-since")) {
        const auto since = http::parseHttpDate(*ims);
        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        notModified = since && *since <= now && mtimeSeconds <= *since;
    }
    if (notModified) {
        res.setStatus(StatusCode::NotModified);
        return;
    }

    res.setHeader("Content-Type", http::mimeTypeFor(security::utf8FromPath(path.filename())));
    res.setHeader("Accept-Ranges", "bytes");

    http::RangeRequest range;
    if (const auto header = req.headers.get("range"); header && req.methodId == http::Method::Get) {
        range = http::parseRange(*header, size);
        // If-Range: only honour the Range if the client's copy is still current
        // (strong ETag match, or exactly our Last-Modified date).
        if (const auto ifRange = req.headers.get("if-range");
            ifRange && range.kind != http::RangeRequest::Kind::None) {
            const std::string_view v = utils::trimOws(*ifRange);
            const bool current = v.starts_with('"') ? v == etag : v == lastModified;
            if (!current) range = {};
        }
    }

    if (range.kind == http::RangeRequest::Kind::Unsatisfiable) {
        res.setStatus(StatusCode::RangeNotSatisfiable);
        res.setHeader("Content-Range", "bytes */" + std::to_string(size));
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("range not satisfiable\n");
        return;
    }

    std::uint64_t offset = 0;
    std::uint64_t length = size;
    if (range.kind == http::RangeRequest::Kind::Satisfiable) {
        offset = range.range.first;
        length = range.range.length();
        res.setStatus(StatusCode::PartialContent);
        res.setHeader("Content-Range", "bytes " + std::to_string(range.range.first) + "-" +
                                           std::to_string(range.range.last) + "/" +
                                           std::to_string(size));
    }
    try {
        if (options.cache && size <= options.maxCachedFileBytes) {
            if (auto content = cachedContent(*options.cache, path, size, ftime)) {
                res.setBodySource(
                    std::make_shared<SharedStringSource>(std::move(content), offset, length));
                return;
            }
        }
        res.setBodySource(std::make_shared<FileSource>(path, offset, length));
    } catch (const std::runtime_error&) {
        res = textResponse(StatusCode::Forbidden, "cannot read file");
    }
}

void serveListing(const Request& req, Response& res, const fs::path& dir,
                  const StaticFilesOptions& options) {
    struct Entry {
        std::string name;
        bool isDir;
    };
    std::vector<Entry> entries;
    std::error_code ec;
    for (const auto& item : fs::directory_iterator(dir, ec)) {
        const std::string name = security::utf8FromPath(item.path().filename());
        // List only what PathGuard would let a client fetch.
        if (security::segmentRejectReason(name, options.allowDotfiles)) continue;
        const fs::file_status st = item.symlink_status(ec);
        if (ec) continue;
        if (st.type() == fs::file_type::symlink && !options.followSymlinks) continue;
        const bool isDir = item.is_directory(ec);
        if (!isDir && !item.is_regular_file(ec)) continue;
        entries.push_back({name, isDir});
    }
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        return a.isDir != b.isDir ? a.isDir : a.name < b.name;
    });

    const std::string title = "Index of " + utils::htmlEscape(req.path);
    std::string html = "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><title>" + title +
                       "</title></head>\n<body><h1>" + title + "</h1>\n<ul>\n";
    if (req.path != "/") html += "<li><a href=\"../\">../</a></li>\n";
    for (const Entry& e : entries) {
        const std::string suffix = e.isDir ? "/" : "";
        html.append("<li><a href=\"")
            .append(utils::percentEncode(e.name))
            .append(suffix)
            .append("\">")
            .append(utils::htmlEscape(e.name))
            .append(suffix)
            .append("</a></li>\n");
    }
    html += "</ul>\n</body></html>\n";
    res.setHeader("Content-Type", "text/html; charset=utf-8");
    res.setHeader("Cache-Control", "no-cache");
    res.setBody(std::move(html));
}

}  // namespace

std::shared_ptr<FileCache> makeFileCache(cache::CacheOptions options) {
    return std::make_shared<FileCache>(options, [](const std::string& key, const CachedFile& f) {
        return key.size() + f.content->size() + 128;  // 128: rough per-entry bookkeeping
    });
}

routing::Handler staticFiles(StaticFilesOptions options) {
    auto guard = std::make_shared<const security::PathGuard>(
        options.root, security::PathGuardOptions{.allowDotfiles = options.allowDotfiles,
                                                 .followSymlinks = options.followSymlinks});
    auto opts = std::make_shared<const StaticFilesOptions>(std::move(options));

    return [guard, opts](Request& req, Response& res) {
        const std::string relative(req.param(opts->paramName).value_or(""));
        const auto resolved = guard->resolve(relative);
        if (resolved.status != security::PathGuard::Status::Ok) {
            res = textResponse(StatusCode::NotFound, "not found");
            return;
        }

        std::error_code ec;
        if (fs::is_directory(resolved.path, ec)) {
            if (req.rawPath.empty() || req.rawPath.back() != '/') {
                // "/docs" -> "/docs/" so relative links inside the index work.
                std::string location = req.rawPath + "/";
                if (!req.query.empty()) location += "?" + req.query;
                res = textResponse(StatusCode::MovedPermanently, "moved");
                res.setHeader("Location", location);
                return;
            }
            if (!opts->indexFile.empty()) {
                std::string base = relative;
                if (!base.empty() && base.back() == '/') base.pop_back();
                const auto index =
                    guard->resolve(base.empty() ? opts->indexFile : base + "/" + opts->indexFile);
                if (index.status == security::PathGuard::Status::Ok &&
                    fs::is_regular_file(index.path, ec)) {
                    serveFile(req, res, index.path, *opts);
                    return;
                }
            }
            if (opts->directoryListing) {
                serveListing(req, res, resolved.path, *opts);
                return;
            }
            res = textResponse(StatusCode::NotFound, "not found");
            return;
        }
        if (!fs::is_regular_file(resolved.path, ec)) {  // devices, sockets, FIFOs
            res = textResponse(StatusCode::NotFound, "not found");
            return;
        }
        serveFile(req, res, resolved.path, *opts);
    };
}

}  // namespace hs::filesystem
