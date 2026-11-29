#include "hs/security/path_guard.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace hs::security {

namespace fs = std::filesystem;

namespace {

bool isWindowsDeviceName(std::string_view segment) {
    // The device name is the part before the first '.', compared case-insensitively.
    const std::string base = utils::toLowerAscii(segment.substr(0, segment.find('.')));
    constexpr std::array<std::string_view, 4> kFixed = {"con", "prn", "aux", "nul"};
    if (std::ranges::find(kFixed, base) != kFixed.end()) return true;
    return base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) &&
           base[3] >= '1' && base[3] <= '9';
}

}  // namespace

fs::path pathFromUtf8(std::string_view utf8) {
    // Not fs::path(std::string): on Windows that uses the ANSI code page, not UTF-8.
    std::u8string u8;
    u8.reserve(utf8.size());
    for (const char c : utf8) u8.push_back(static_cast<char8_t>(c));
    return {u8};
}

std::string utf8FromPath(const fs::path& p) {
    const std::u8string u8 = p.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t c : u8) out.push_back(static_cast<char>(c));
    return out;
}

std::optional<std::string_view> segmentRejectReason(std::string_view segment, bool allowDotfiles) {
    if (segment.empty()) return "empty path segment";
    if (segment == "." || segment == "..") return "dot segment";
    constexpr std::string_view kForbidden = "\\:<>\"|?*";
    for (const char ch : segment) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) return "control character";
        if (kForbidden.find(ch) != std::string_view::npos) return "forbidden character";
    }
    if (segment.back() == '.' || segment.back() == ' ') return "trailing dot or space";
    if (isWindowsDeviceName(segment)) return "reserved device name";
    if (!allowDotfiles && segment.front() == '.') return "dotfile";
    return std::nullopt;
}

bool isWithin(const fs::path& root, const fs::path& path) {
    auto r = root.begin();
    auto p = path.begin();
    for (; r != root.end(); ++r, ++p) {
        // A trailing separator on root shows up as an empty final element.
        if (r->empty() && std::next(r) == root.end()) return true;
        if (p == path.end() || *r != *p) return false;
    }
    return true;
}

PathGuard::PathGuard(const fs::path& root, PathGuardOptions options) : options_(options) {
    std::error_code ec;
    root_ = fs::canonical(root, ec);
    if (ec || !fs::is_directory(root_, ec)) {
        throw std::invalid_argument("static root is not an existing directory: " + root.string());
    }
}

PathGuard::Result PathGuard::resolve(std::string_view relative) const {
    Result result;

    // Layer 1: syntax. A single trailing '/' names a directory and is allowed.
    std::vector<std::string_view> segments;
    if (!relative.empty() && relative.back() == '/') {
        result.trailingSlash = true;
        relative.remove_suffix(1);
    }
    while (!relative.empty()) {
        const std::size_t slash = relative.find('/');
        const std::string_view seg = relative.substr(0, slash);
        if (const auto why = segmentRejectReason(seg, options_.allowDotfiles)) {
            result.status = Status::Rejected;
            result.reason = *why;
            return result;
        }
        segments.push_back(seg);
        if (slash == std::string_view::npos) break;
        relative.remove_prefix(slash + 1);
        if (relative.empty()) {  // "a/" handled above, so this is "a//"
            result.status = Status::Rejected;
            result.reason = "empty path segment";
            return result;
        }
    }

    // Layer 2: walk the real filesystem one component at a time.
    std::error_code ec;
    fs::path current = root_;
    for (const std::string_view seg : segments) {
        current /= pathFromUtf8(seg);
        const fs::file_status st = fs::symlink_status(current, ec);
        if (ec || st.type() == fs::file_type::not_found) {
            result.status = Status::NotFound;
            return result;
        }
        if (st.type() == fs::file_type::symlink && !options_.followSymlinks) {
            result.status = Status::Rejected;
            result.reason = "symbolic link";
            return result;
        }
    }

    const fs::path canonical = fs::canonical(current, ec);
    if (ec) {
        result.status = Status::NotFound;  // e.g. a dangling symlink
        return result;
    }
    if (!isWithin(root_, canonical)) {
        result.status = Status::Rejected;
        result.reason = "resolves outside the root";
        return result;
    }
    // Layer 3: the same rules on the *real* names. Catches what the request didn't
    // spell out: Windows 8.3 short names (".htpasswd" reachable as "HTPASS~1") or a
    // followed symlink that points at a dotfile.
    for (const fs::path& component : canonical.lexically_relative(root_)) {
        if (component == ".") continue;  // canonical == root
        if (const auto why = segmentRejectReason(utf8FromPath(component), options_.allowDotfiles)) {
            result.status = Status::Rejected;
            result.reason = *why;
            return result;
        }
    }
    result.status = Status::Ok;
    result.path = canonical;
    return result;
}

}  // namespace hs::security
