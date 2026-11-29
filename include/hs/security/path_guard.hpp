#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace hs::security {

struct PathGuardOptions {
    bool allowDotfiles = false;   // ".git", ".env", ".htpasswd" ... are invisible by default
    bool followSymlinks = false;  // if true, links are followed but must still land inside root
};

// Maps an untrusted, already percent-decoded relative path (e.g. a router wildcard
// value) to a file inside a root directory, or refuses.
//
// Two independent layers, so a mistake in one doesn't open the filesystem:
//   1. Syntax (no filesystem access). Rejected:
//      - "." and ".." segments, empty segments ("a//b", a leading '/')
//      - NUL and other control characters, '\' (a separator on Windows), ':' (drive
//        letters, NTFS alternate data streams), and < > " | ? * (invalid on Windows)
//      - segments ending in '.' or ' ' (Windows silently strips them: "a.txt." == "a.txt")
//      - Windows device names in any case and with any extension (CON, NUL, COM1, lpt9.txt)
//      - dotfiles, unless allowed
//      Rejected on every platform, so a site behaves the same wherever it's deployed.
//   2. Resolution. Without followSymlinks, any symlink on the way is refused. In all
//      cases the canonical result must lie inside the canonical root, compared
//      component by component (so "/srv/www-evil" is not inside "/srv/www").
//
// Limitation: checking and then opening is not atomic. If untrusted users can write
// inside the served tree, they could swap a directory for a symlink in between.
// Serve trees that only trusted users can modify.
class PathGuard {
public:
    enum class Status { Ok, NotFound, Rejected };

    struct Result {
        Status status = Status::NotFound;
        std::filesystem::path path;  // canonical, when Ok
        std::string_view reason;     // when Rejected (for logs; don't show clients)
        bool trailingSlash = false;  // the request named a directory ("docs/")
    };

    /// Throws std::invalid_argument if `root` is not an existing directory.
    explicit PathGuard(const std::filesystem::path& root, PathGuardOptions options = {});

    [[nodiscard]] Result resolve(std::string_view relative) const;
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    [[nodiscard]] const PathGuardOptions& options() const noexcept { return options_; }

private:
    std::filesystem::path root_;
    PathGuardOptions options_;
};

/// Layer 1 alone for one path segment: why it's rejected, or nullopt if acceptable.
[[nodiscard]] std::optional<std::string_view> segmentRejectReason(std::string_view segment,
                                                                  bool allowDotfiles);

/// UTF-8 <-> filesystem path conversions that are correct on Windows too.
[[nodiscard]] std::filesystem::path pathFromUtf8(std::string_view utf8);
[[nodiscard]] std::string utf8FromPath(const std::filesystem::path& p);

/// True if `path` equals `root` or lies beneath it, comparing whole components.
[[nodiscard]] bool isWithin(const std::filesystem::path& root, const std::filesystem::path& path);

}  // namespace hs::security
